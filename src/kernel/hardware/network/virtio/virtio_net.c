#include "virtio_net.h"
#include <drivers/net/core/net_config.h>

#include <drivers/net/core/netbuf.h>
#include <drivers/net/core/netif.h>
#include <drivers/net/core/netisr.h>
#include <drivers/net/core/netqueue.h>
#include <drivers/net/ethernet/ethernet.h>
#include <drivers/terminal/terminal.h>
#include <drivers/timer/callout.h>
#include <hardware/interrupts/interrupts.h>
#include <hardware/interrupts/irq.h>
#include <hardware/memory/alloc.h>
#include <hardware/memory/mmu.h>
#include <hardware/memory/pmm.h>
#include <hardware/smp/smp.h>
#include <hardware/virtio/virtio.h>
#include <os/errno.h>
#include <utils/str/str.h>
#include <utils/sync/spinlock.h>

#define VIRTIO_NET_LEGACY_ID 0x1000

#define VNET_F_CSUM          (1u << 0)
#define VNET_F_GUEST_CSUM    (1u << 1)
#define VNET_F_MAC           (1u << 5)
#define VNET_F_GUEST_TSO4    (1u << 7)
#define VNET_F_GUEST_TSO6    (1u << 8)
#define VNET_F_HOST_TSO4     (1u << 11)
#define VNET_F_MRG_RXBUF     (1u << 15)
#define VNET_F_STATUS        (1u << 16)

#define VNET_S_LINK_UP       1
#define VNET_HDR_F_NEEDS_CSUM 1
#define VNET_HDR_F_DATA_VALID 2
#define VNET_HDR_GSO_TCPV4   1

#define VNET_RXQ             0
#define VNET_TXQ             1
#define VNET_RX_MAX_BUFS     64
#define VNET_TX_SEGS         64
#define VNET_TSO_MAX_LEN     (ETH_HEADER_LEN + 65535u)
#define VNET_MAX_DEVS        4
#define VNET_TX_BATCH        32
#define VNET_TX_OWNER_ROUNDS 4
#define VNET_VECTORS         3

struct vnet_hdr {
    uint8_t flags;
    uint8_t gso_type;
    uint16_t hdr_len;
    uint16_t gso_size;
    uint16_t csum_start;
    uint16_t csum_offset;
    uint16_t num_buffers;
} __attribute__((packed));

struct vnet_device {
    struct virtio_device vdev;
    struct netif* nif;
    uint8_t mac[ETH_ADDR_LEN];

    struct virtqueue rxq;
    struct virtqueue txq;
    struct netbuf** rx_nb;
    struct netbuf** tx_nb;
    struct vnet_hdr* tx_hdrs;
    struct vring_desc* tx_ind;
    uint16_t hdr_len;
    uint16_t tx_max_frags;
    bool mrg;

    spinlock_t rx_lock;
    bool rx_sched;
    bool rx_polling;

    struct netbuf* tx_pending;
    uint32_t tx_pending_count;
    struct netbuf* tx_backlog;
    struct netbuf* tx_backlog_tail;
    uint32_t tx_backlog_len;
    bool tx_sched;
    bool tx_intr;
    bool tx_busy;
    struct callout tx_kick;
};

static struct vnet_device* vnet_devs[VNET_MAX_DEVS];
static uint32_t vnet_pollers;

static void vnet_rx_post(struct vnet_device* dev, struct netbuf* nb)
{
    nb->next = nb->next_pkt = nullptr;
    nb->data = nb->buf + NETBUF_HEADROOM;
    nb->len = nb->pkt_len = 0;
    nb->flags = NETBUF_PKTHDR;
    nb->rcvif = nullptr;
    nb->csum_flags = 0;
    nb->gso_size = 0;
    const struct virtio_buf buf = {virt_to_phys(nb->data), (uint32_t)(nb->buf_size - NETBUF_HEADROOM), true};
#ifdef HERMES_VIRTIO_RX_BATCH
    dev->rx_nb[virtqueue_add_deferred(&dev->rxq, &buf, 1)] = nb;
#else
    dev->rx_nb[virtqueue_add(&dev->rxq, &buf, 1)] = nb;
#endif
}

static struct netbuf* vnet_rx_alloc()
{
#if defined(HERMES_VIRTIO_RX_BUF_16K)
    return netbuf_alloc_jumbo(true);
#elif defined(HERMES_VIRTIO_RX_BUF_4K)
    return netbuf_alloc_big(true);
#else
    return netbuf_alloc_cluster(true);
#endif
}

static void vnet_rx_repost(struct vnet_device* dev, struct netbuf* chain)
{
    while (chain) {
        struct netbuf* next = chain->next;
        vnet_rx_post(dev, chain);
        chain = next;
    }
}

static bool vnet_rx_refill(struct vnet_device* dev, struct netbuf* chain, const uint32_t count)
{
    struct netbuf* fresh = nullptr;
    for (uint32_t got = 0; got < count; got++) {
        struct netbuf* nb = vnet_rx_alloc();
        if (!nb) {
            netbuf_free_chain(fresh);
            vnet_rx_repost(dev, chain);
            return false;
        }
        nb->next = fresh;
        fresh = nb;
    }
    vnet_rx_repost(dev, fresh);
    return true;
}

static struct netbuf* vnet_rx_take(struct vnet_device* dev, uint32_t* len)
{
    uint16_t head;
    if (!virtqueue_get(&dev->rxq, &head, len))
        return nullptr;
    struct netbuf* nb = dev->rx_nb[head];
    dev->rx_nb[head] = nullptr;
    if (nb && *len > nb->buf_size - NETBUF_HEADROOM)
        *len = 0;
    return nb;
}

static unsigned vnet_rx(struct vnet_device* dev, const unsigned budget)
{
    struct netif* nif = dev->nif;
    unsigned done = 0;
    uint32_t len;
    struct netbuf* nb;

    uint64_t flags;
    spinlock_acquire_irqsave(&dev->rx_lock, &flags);
    while (done < budget && (nb = vnet_rx_take(dev, &len))) {
        done++;
        const struct vnet_hdr hdr = *(const struct vnet_hdr*)nb->data;
        const uint32_t nbufs = dev->mrg ? hdr.num_buffers : 1;
        bool bad = len < dev->hdr_len + ETH_HEADER_LEN || nbufs == 0 || nbufs > VNET_RX_MAX_BUFS;
        nb->data += dev->hdr_len;
        nb->len = bad ? 0 : len - dev->hdr_len;
        size_t total = nb->len;
        uint32_t count = 1;
        for (struct netbuf* last = nb; !bad && count < nbufs; count++) {
            struct netbuf* b = vnet_rx_take(dev, &len);
            if (!b)
                break;
            b->flags &= ~NETBUF_PKTHDR;
            b->len = len;
            total += len;
            last->next = b;
            last = b;
        }
        if (bad || count < nbufs) {
            nif->stats.rx_errors++;
            vnet_rx_repost(dev, nb);
            continue;
        }

        const uint8_t* frame = nb->data;
        nb->pkt_len = total;
        nb->rcvif = nif;
        if (frame[0] & 1)
            nb->flags |= frame[0] == 0xFF && frame[1] == 0xFF && frame[2] == 0xFF ? NETBUF_BCAST : NETBUF_MCAST;
        if (hdr.flags & (VNET_HDR_F_NEEDS_CSUM | VNET_HDR_F_DATA_VALID))
            nb->csum_flags |= NETBUF_CSUM_L4_VALID;
        if (!vnet_rx_refill(dev, nb, count)) {
            nif->stats.rx_dropped++;
            continue;
        }
        nif->stats.rx_packets++;
        nif->stats.rx_bytes += total;
        netif_input(nif, nb);
    }
    virtqueue_publish_deferred(&dev->rxq);
    if (done)
        virtqueue_kick(&dev->rxq);
    spinlock_release_irqrestore(&dev->rx_lock, flags);
    return done;
}

static void vnet_tx_flush(struct netif* nif);

static unsigned vnet_rx_softintr(const unsigned budget, const bool arm)
{
    __atomic_add_fetch(&vnet_pollers, 1, __ATOMIC_SEQ_CST);
    unsigned total = 0;
    for (int i = 0; i < VNET_MAX_DEVS; i++) {
        struct vnet_device* dev = __atomic_load_n(&vnet_devs[i], __ATOMIC_SEQ_CST);
        if (!dev)
            continue;
        if (__atomic_load_n(&dev->tx_sched, __ATOMIC_ACQUIRE))
            vnet_tx_flush(dev->nif);
        bool stop = total >= budget;
        while (!stop && __atomic_load_n(&dev->rx_sched, __ATOMIC_SEQ_CST)
               && !__atomic_exchange_n(&dev->rx_polling, true, __ATOMIC_ACQUIRE)) {
            if (__atomic_exchange_n(&dev->rx_sched, false, __ATOMIC_ACQUIRE)) {
                total += vnet_rx(dev, budget - total);
                if (total >= budget || !arm) {
                    __atomic_store_n(&dev->rx_sched, true, __ATOMIC_RELEASE);
                    stop = true;
                } else if (virtqueue_intr_enable(&dev->rxq)) {
                    virtqueue_intr_disable(&dev->rxq);
                    __atomic_store_n(&dev->rx_sched, true, __ATOMIC_RELEASE);
                }
            }
            __atomic_store_n(&dev->rx_polling, false, __ATOMIC_SEQ_CST);
        }
    }
    __atomic_sub_fetch(&vnet_pollers, 1, __ATOMIC_SEQ_CST);
    return total;
}

static bool vnet_link_up(const struct vnet_device* dev)
{
    if (!(dev->vdev.features & VNET_F_STATUS))
        return true;
    return virtio_config_u16(&dev->vdev, ETH_ADDR_LEN) & VNET_S_LINK_UP;
}

static void vnet_config_changed(struct vnet_device* dev)
{
    const bool locked = net_lock_enter();
    netif_link_state_change(dev->nif, vnet_link_up(dev) ? NETIF_LINK_UP : NETIF_LINK_DOWN);
    if (locked)
        net_lock_exit();
}

static void vnet_rx_wake(struct vnet_device* dev)
{
    virtqueue_intr_disable(&dev->rxq);
    __atomic_store_n(&dev->rx_sched, true, __ATOMIC_RELEASE);
    netisr_rx_schedule();
}

static bool vnet_rx_poke()
{
    bool found = false;
    for (int i = 0; i < VNET_MAX_DEVS; i++) {
        struct vnet_device* dev = __atomic_load_n(&vnet_devs[i], __ATOMIC_ACQUIRE);
        if (dev && !__atomic_load_n(&dev->rx_sched, __ATOMIC_ACQUIRE)
            && __atomic_load_n(&dev->rxq.used->idx, __ATOMIC_ACQUIRE) != dev->rxq.last_used) {
            vnet_rx_wake(dev);
            found = true;
        }
    }
    return found;
}

static void vnet_tx_wake(struct vnet_device* dev)
{
    if (__atomic_exchange_n(&dev->tx_intr, false, __ATOMIC_ACQ_REL)) {
        virtqueue_intr_disable(&dev->txq);
        __atomic_store_n(&dev->tx_sched, true, __ATOMIC_RELEASE);
        netisr_rx_schedule();
    }
}

static void vnet_interrupt(const uint8_t irq, void* ctx)
{
    struct vnet_device* dev = ctx;
    if (irq != dev->vdev.irq)
        return;
    const uint8_t isr = virtio_isr(&dev->vdev);
    if (isr & VIRTIO_ISR_CONFIG)
        vnet_config_changed(dev);
    if (isr & VIRTIO_ISR_QUEUE) {
        vnet_tx_wake(dev);
        vnet_rx_wake(dev);
    }
}

static void vnet_msix_config(const uint8_t irq, void* ctx)
{
    (void)irq;
    vnet_config_changed(ctx);
}

static void vnet_msix_rx(const uint8_t irq, void* ctx)
{
    (void)irq;
    vnet_rx_wake(ctx);
}

static void vnet_msix_tx(const uint8_t irq, void* ctx)
{
    (void)irq;
    vnet_tx_wake(ctx);
}

static bool vnet_upgrade_msix(struct vnet_device* dev)
{
    struct virtio_device* v = &dev->vdev;
    static const irq_handler_t handlers[VNET_VECTORS] = {vnet_msix_config, vnet_msix_rx, vnet_msix_tx};
    if (virtio_msix_prepare(v, VNET_VECTORS) != 0)
        return false;
    int registered = 0;
    while (registered < VNET_VECTORS
           && irq_register_handler_mpsafe(v->msix_irq[registered], handlers[registered], dev) == 0)
        registered++;
    bool ok = registered == VNET_VECTORS;
    if (ok) {
        virtio_msix_activate(v);
        ok = virtio_msix_config_vector(v, 0) && virtio_msix_queue_vector(v, VNET_RXQ, 1)
            && virtio_msix_queue_vector(v, VNET_TXQ, 2);
        if (!ok) {
            virtio_msix_config_vector(v, VIRTIO_MSI_NO_VECTOR);
            virtio_msix_queue_vector(v, VNET_RXQ, VIRTIO_MSI_NO_VECTOR);
            virtio_msix_queue_vector(v, VNET_TXQ, VIRTIO_MSI_NO_VECTOR);
        }
    }
    if (ok) {
        irq_unregister_handler(v->irq, vnet_interrupt, dev);
    } else {
        while (registered--)
            irq_unregister_handler(v->msix_irq[registered], handlers[registered], dev);
        virtio_msix_disable(v);
    }
    vnet_rx_wake(dev);
    vnet_tx_wake(dev);
    return ok;
}

static void vnet_upgrade_all()
{
    for (int i = 0; i < VNET_MAX_DEVS; i++) {
        struct vnet_device* dev = __atomic_load_n(&vnet_devs[i], __ATOMIC_SEQ_CST);
        if (dev && vnet_upgrade_msix(dev))
            terminal_printf("virtio-net%d: msi-x vectors %u/%u/%u\n", i, IRQ_OFFSET + dev->vdev.msix_irq[0],
                            IRQ_OFFSET + dev->vdev.msix_irq[1], IRQ_OFFSET + dev->vdev.msix_irq[2]);
    }
}

static void vnet_tx_reclaim(struct vnet_device* dev)
{
    uint16_t head;
    while (virtqueue_get(&dev->txq, &head, nullptr)) {
        netbuf_free_chain(dev->tx_nb[head]);
        dev->tx_nb[head] = nullptr;
    }
}

static uint32_t vnet_tx_frags(const struct netbuf* nb)
{
    uint32_t n = 0;
    for (const struct netbuf* b = nb; b; b = b->next)
        n += b->len != 0;
    return n;
}

#ifdef HERMES_VIRTIO_TX_DIRECT
static bool vnet_tx_hdr_inline(const struct vnet_device* dev, const struct netbuf* nb)
{
    return !(nb->flags & NETBUF_REF) && nb->len && (size_t)(nb->data - nb->buf) >= dev->hdr_len;
}

static uint32_t vnet_tx_descs(const struct vnet_device* dev, const struct netbuf* nb)
{
    const uint32_t n = vnet_tx_frags(nb) + (vnet_tx_hdr_inline(dev, nb) ? 0 : 1);
    return !dev->tx_ind || n <= 2 ? n : 1;
}
#endif

static bool vnet_tx_fits(const struct vnet_device* dev, const struct netbuf* nb)
{
#ifdef HERMES_VIRTIO_TX_DIRECT
    return dev->txq.num_free >= vnet_tx_descs(dev, nb);
#else
    return dev->txq.num_free >= (dev->tx_ind ? 1 : 1 + vnet_tx_frags(nb));
#endif
}

static void vnet_tx_fill_hdr(const struct netbuf* nb, struct vnet_hdr* hdr)
{
    memset(hdr, 0, sizeof(*hdr));
    if (!(nb->csum_flags & NETBUF_CSUM_L4_TX))
        return;
    hdr->flags = VNET_HDR_F_NEEDS_CSUM;
    hdr->csum_start = ETH_HEADER_LEN + nb->l4_offset;
    hdr->csum_offset = nb->csum_off;
    if (nb->gso_size) {
        uint8_t data_off;
        netbuf_copydata(nb, hdr->csum_start + 12u, 1, &data_off);
        hdr->gso_type = VNET_HDR_GSO_TCPV4;
        hdr->gso_size = nb->gso_size;
        hdr->hdr_len = (uint16_t)(hdr->csum_start + (data_off >> 4) * 4u);
    }
}

static void vnet_tx_enqueue(struct vnet_device* dev, struct netbuf* nb)
{
#ifdef HERMES_VIRTIO_TX_DIRECT
    struct netif* nif = dev->nif;
    const uint16_t slot = dev->txq.free_head;
    const bool inl = vnet_tx_hdr_inline(dev, nb);
    struct vnet_hdr local;
    vnet_tx_fill_hdr(nb, &local);
    struct virtio_buf bufs[VNET_TX_SEGS];
    uint16_t n = 0;
    size_t length = 0;
    if (inl) {
        memcpy(nb->data - dev->hdr_len, &local, dev->hdr_len);
    } else {
        dev->tx_hdrs[slot] = local;
        bufs[n++] = (struct virtio_buf){virt_to_phys(&dev->tx_hdrs[slot]), dev->hdr_len, false};
    }
    for (const struct netbuf* b = nb; b; b = b->next) {
        if (!b->len)
            continue;
        if (inl && b == nb)
            bufs[n++] = (struct virtio_buf){virt_to_phys(b->data - dev->hdr_len), (uint32_t)(b->len + dev->hdr_len), false};
        else
            bufs[n++] = (struct virtio_buf){virt_to_phys(b->data), (uint32_t)b->len, false};
        length += b->len;
    }
    const int head = dev->tx_ind && n > 2 ? virtqueue_add_indirect(&dev->txq, &dev->tx_ind[slot * VNET_TX_SEGS], bufs, n)
                                          : virtqueue_add(&dev->txq, bufs, n);
    dev->tx_nb[head] = nb;
    nif->stats.tx_packets++;
    nif->stats.tx_bytes += length;
#else
    struct netif* nif = dev->nif;
    const uint16_t slot = dev->txq.free_head;
    struct vnet_hdr* hdr = &dev->tx_hdrs[slot];
    vnet_tx_fill_hdr(nb, hdr);

    struct virtio_buf bufs[VNET_TX_SEGS];
    bufs[0] = (struct virtio_buf){virt_to_phys(hdr), dev->hdr_len, false};
    uint16_t n = 1;
    size_t length = 0;
    for (const struct netbuf* b = nb; b; b = b->next) {
        if (!b->len)
            continue;
        bufs[n++] = (struct virtio_buf){virt_to_phys(b->data), (uint32_t)b->len, false};
        length += b->len;
    }

    const int head = dev->tx_ind ? virtqueue_add_indirect(&dev->txq, &dev->tx_ind[slot * VNET_TX_SEGS], bufs, n)
                                 : virtqueue_add(&dev->txq, bufs, n);
    dev->tx_nb[head] = nb;
    nif->stats.tx_packets++;
    nif->stats.tx_bytes += length;
#endif
}

static void vnet_tx_intr(struct vnet_device* dev, const bool on)
{
    if (__atomic_exchange_n(&dev->tx_intr, on, __ATOMIC_ACQ_REL) != on && !on)
        virtqueue_intr_disable(&dev->txq);
}

static void vnet_tx_drain_backlog(struct vnet_device* dev)
{
    for (;;) {
        while (dev->tx_backlog && vnet_tx_fits(dev, dev->tx_backlog)) {
            struct netbuf* nb = dev->tx_backlog;
            dev->tx_backlog = nb->next_pkt;
            nb->next_pkt = nullptr;
            dev->tx_backlog_len--;
            vnet_tx_enqueue(dev, nb);
        }
        if (!dev->tx_backlog) {
            dev->tx_backlog_tail = nullptr;
            vnet_tx_intr(dev, false);
            return;
        }
        virtqueue_kick(&dev->txq);
        vnet_tx_intr(dev, true);
        if (!virtqueue_intr_enable_delayed(&dev->txq))
            return;
        vnet_tx_reclaim(dev);
    }
}

static void vnet_tx_kick(void* arg)
{
    vnet_tx_flush(arg);
}

static void vnet_tx_flush(struct netif* nif)
{
    struct vnet_device* dev = nif->softc;
    for (int round = 0;; round++) {
        if (!__atomic_load_n(&dev->tx_pending, __ATOMIC_SEQ_CST) && !__atomic_load_n(&dev->tx_sched, __ATOMIC_SEQ_CST))
            return;
        if (round == VNET_TX_OWNER_ROUNDS) {
            callout_reset(&dev->tx_kick, 1, vnet_tx_kick, nif);
            return;
        }
        const uint64_t flags = irq_save();
        if (__atomic_exchange_n(&dev->tx_busy, true, __ATOMIC_ACQUIRE)) {
            irq_restore(flags);
            return;
        }

        __atomic_store_n(&dev->tx_sched, false, __ATOMIC_SEQ_CST);
        struct netbuf* nb = __atomic_exchange_n(&dev->tx_pending, nullptr, __ATOMIC_ACQUIRE);
        struct netbuf* ordered = nullptr;
        uint32_t count = 0;
        while (nb) {
            struct netbuf* next = nb->next_pkt;
            nb->next_pkt = ordered;
            ordered = nb;
            nb = next;
            count++;
        }
        __atomic_sub_fetch(&dev->tx_pending_count, count, __ATOMIC_RELAXED);

        netif_tx_backlog_append(nif, &dev->tx_backlog, &dev->tx_backlog_tail, &dev->tx_backlog_len, ordered);

        vnet_tx_reclaim(dev);
        vnet_tx_drain_backlog(dev);
        virtqueue_kick(&dev->txq);
        netif_tx_room(nif, __atomic_load_n(&dev->tx_pending_count, __ATOMIC_RELAXED) + dev->tx_backlog_len);

        __atomic_store_n(&dev->tx_busy, false, __ATOMIC_SEQ_CST);
        irq_restore(flags);
    }
}

static int vnet_transmit(struct netif* nif, struct netbuf* nb)
{
    struct vnet_device* dev = nif->softc;

    size_t length = 0;
    for (const struct netbuf* b = nb; b; b = b->next)
        length += b->len;
    if (length == 0 || length > (nb->gso_size ? VNET_TSO_MAX_LEN : ETH_MAX_LEN)) {
        netbuf_free_chain(nb);
        nif->stats.tx_errors++;
        return -EMSGSIZE;
    }
    if (vnet_tx_frags(nb) > dev->tx_max_frags) {
        struct netbuf* flat = netbuf_dup(nb);
        netbuf_free_chain(nb);
        if (!flat) {
            nif->stats.tx_dropped++;
            return -ENOBUFS;
        }
        nb = flat;
    }

    if (!netif_tx_admit(nif, __atomic_load_n(&dev->tx_pending_count, __ATOMIC_RELAXED)
                                 + __atomic_load_n(&dev->tx_backlog_len, __ATOMIC_RELAXED))) {
        netbuf_free_chain(nb);
        __atomic_store_n(&dev->tx_sched, true, __ATOMIC_RELEASE);
        vnet_tx_flush(nif);
        return -ENOBUFS;
    }
    const uint32_t pending = __atomic_add_fetch(&dev->tx_pending_count, 1, __ATOMIC_RELAXED);
    nb->next_pkt = __atomic_load_n(&dev->tx_pending, __ATOMIC_RELAXED);
    while (!__atomic_compare_exchange_n(&dev->tx_pending, &nb->next_pkt, nb, true, __ATOMIC_SEQ_CST,
                                        __ATOMIC_RELAXED))
        ;
    if (pending >= VNET_TX_BATCH || !netif_tx_defer(nif))
        vnet_tx_flush(nif);
    return 0;
}

static void vnet_tx_try_reclaim(struct netif* nif)
{
    struct vnet_device* dev = nif->softc;
    const uint64_t flags = irq_save();
    if (!__atomic_exchange_n(&dev->tx_busy, true, __ATOMIC_ACQUIRE)) {
        vnet_tx_reclaim(dev);
        __atomic_store_n(&dev->tx_busy, false, __ATOMIC_SEQ_CST);
    }
    irq_restore(flags);
    vnet_tx_flush(nif);
}

static int vnet_netif_init(struct netif* nif)
{
    return nif->softc ? 0 : -EIO;
}

static int vnet_ioctl(struct netif* nif, const uint32_t cmd, void* arg)
{
    const struct vnet_device* dev = nif->softc;
    switch (cmd) {
    case NETIF_IOCTL_SET_FLAGS:
        nif->flags = *(const uint32_t*)arg;
        return 0;
    case NETIF_IOCTL_SET_MTU:
        return *(const uint32_t*)arg <= ETH_MTU ? 0 : -EINVAL;
    case NETIF_IOCTL_ADD_MULTI:
    case NETIF_IOCTL_DEL_MULTI:
        return 0;
    case NETIF_IOCTL_GET_MEDIA:
        *(uint32_t*)arg = vnet_link_up(dev) ? NETIF_LINK_UP : NETIF_LINK_DOWN;
        return 0;
    default:
        return -EINVAL;
    }
}

static void vnet_qflush(struct netif* nif)
{
    netqueue_drain(&nif->send_queue);
    vnet_tx_try_reclaim(nif);
}

static void vnet_poll(struct netif* nif)
{
    vnet_rx(nif->softc, ~0u);
    vnet_tx_try_reclaim(nif);
}

static const struct netif_ops vnet_netif_ops = {
    .init = vnet_netif_init,
    .transmit = vnet_transmit,
    .tx_flush = vnet_tx_flush,
    .ioctl = vnet_ioctl,
    .qflush = vnet_qflush,
    .poll = vnet_poll,
};

static void* vnet_alloc_pool(const uint64_t size)
{
    const uint64_t bytes = PAGE_ALIGN_UP(size);
    void* pool = alloc_kernel_pages(bytes / PAGE_SIZE);
    if (pool)
        memset(pool, 0, bytes);
    return pool;
}

static uint32_t vnet_wanted_features(const struct virtio_device* vdev)
{
    const uint32_t host = virtio_host_features(vdev);
    uint32_t wanted = VNET_F_MAC | VNET_F_STATUS | VIRTIO_F_ANY_LAYOUT;
    if (virtio_net_mrg_rxbuf_enabled())
        wanted |= VNET_F_MRG_RXBUF;
    if (virtio_net_event_idx_enabled())
        wanted |= VIRTIO_RING_F_EVENT_IDX;
    if (virtio_net_indirect_enabled())
        wanted |= VIRTIO_RING_F_INDIRECT_DESC;
    if (!net_offload())
        return wanted;
    wanted |= VNET_F_GUEST_CSUM;
    if (host & VNET_F_CSUM)
        wanted |= VNET_F_CSUM | VNET_F_HOST_TSO4;
    // Without mergeable buffers a 64 KiB GSO frame would not fit one 2 KiB RX cluster.
    if (virtio_net_mrg_rxbuf_enabled()
        && (host & (VNET_F_GUEST_CSUM | VNET_F_MRG_RXBUF)) == (VNET_F_GUEST_CSUM | VNET_F_MRG_RXBUF))
        wanted |= VNET_F_GUEST_TSO4 | VNET_F_GUEST_TSO6;
    return wanted;
}

static bool vnet_alloc_queues(struct vnet_device* dev)
{
    const uint16_t rx = dev->rxq.size, tx = dev->txq.size;
    dev->rx_nb = malloc_safe(rx * sizeof(struct netbuf*));
    dev->tx_nb = malloc_safe(tx * sizeof(struct netbuf*));
    dev->tx_hdrs = vnet_alloc_pool(tx * sizeof(struct vnet_hdr));
    if (!dev->rx_nb || !dev->tx_nb || !dev->tx_hdrs)
        return false;
    if (dev->vdev.features & VIRTIO_RING_F_INDIRECT_DESC) {
        dev->tx_ind = vnet_alloc_pool((uint64_t)tx * VNET_TX_SEGS * sizeof(struct vring_desc));
        if (!dev->tx_ind)
            return false;
    }
    dev->tx_max_frags = dev->tx_ind || tx >= VNET_TX_SEGS ? VNET_TX_SEGS - 1 : tx - 1;

    for (uint16_t i = 0; i < rx; i++) {
        struct netbuf* nb = vnet_rx_alloc();
        if (!nb) {
            virtqueue_publish_deferred(&dev->rxq);
            return i != 0;
        }
        vnet_rx_post(dev, nb);
    }
    virtqueue_publish_deferred(&dev->rxq);
    return true;
}

static void vnet_probe(const pci_address addr)
{
    int index = -1;
    for (int i = 0; i < VNET_MAX_DEVS && index < 0; i++)
        if (!vnet_devs[i])
            index = i;
    if (index < 0)
        return;

    struct vnet_device* dev = malloc_safe(sizeof(struct vnet_device));
    if (!dev)
        return;
    if (!virtio_attach(&dev->vdev, addr)) {
        free(dev);
        return;
    }
    spinlock_init(&dev->rx_lock, "virtio-net-rx");
    callout_init(&dev->tx_kick);
    dev->tx_kick.mpsafe = true;

    const uint32_t features = virtio_negotiate(&dev->vdev, vnet_wanted_features(&dev->vdev));
    dev->mrg = features & VNET_F_MRG_RXBUF;
    dev->hdr_len = dev->mrg ? sizeof(struct vnet_hdr) : sizeof(struct vnet_hdr) - sizeof(uint16_t);
    if (!(features & VIRTIO_F_ANY_LAYOUT) || !virtqueue_setup(&dev->vdev, &dev->rxq, VNET_RXQ)
        || !virtqueue_setup(&dev->vdev, &dev->txq, VNET_TXQ) || !vnet_alloc_queues(dev)) {
        virtio_fail(&dev->vdev);
        terminal_printf("virtio-net: setup failed\n");
        return;
    }

    for (int i = 0; i < ETH_ADDR_LEN; i++)
        dev->mac[i] = features & VNET_F_MAC ? virtio_config_u8(&dev->vdev, (uint16_t)i) : (uint8_t)(i ? 0x00 : 0x02);

    virtqueue_intr_disable(&dev->txq);

    struct netif* nif = netif_alloc(NETIF_TYPE_ETHERNET, "vtnet");
    if (!nif) {
        virtio_fail(&dev->vdev);
        return;
    }
    nif->softc = dev;
    nif->ops = &vnet_netif_ops;
    if (features & VNET_F_CSUM)
        nif->hwassist |= NETIF_CAP_TXCSUM;
    if ((features & VNET_F_HOST_TSO4) && dev->tx_max_frags == VNET_TX_SEGS - 1)
        nif->hwassist |= NETIF_CAP_TSO4;
    dev->nif = nif;

    if (dev->vdev.irq >= IRQ_ISA_LINES || irq_register_handler_mpsafe(dev->vdev.irq, vnet_interrupt, dev) != 0) {
        virtio_fail(&dev->vdev);
        netif_free(nif);
        terminal_printf("virtio-net: no usable irq\n");
        return;
    }
#ifndef HERMES_VIRTIO_IRQFD
    virtio_driver_ok(&dev->vdev);
    virtqueue_kick(&dev->rxq);
#endif

    eth_ifattach(nif, dev->mac);
    netif_link_state_change(nif, vnet_link_up(dev) ? NETIF_LINK_UP : NETIF_LINK_DOWN);
    __atomic_store_n(&vnet_devs[index], dev, __ATOMIC_SEQ_CST);
    __atomic_store_n(&dev->rx_sched, true, __ATOMIC_SEQ_CST);
    terminal_printf("virtio-net%d: %02x:%02x:%02x:%02x:%02x:%02x, queues %u/%u, irq %u, features %08x\n", index,
                    dev->mac[0], dev->mac[1], dev->mac[2], dev->mac[3], dev->mac[4], dev->mac[5], dev->rxq.size,
                    dev->txq.size, dev->vdev.irq, features);
}

void virtio_net_start()
{
#ifdef HERMES_VIRTIO_IRQFD
    for (int i = 0; i < VNET_MAX_DEVS; i++) {
        struct vnet_device* dev = __atomic_load_n(&vnet_devs[i], __ATOMIC_SEQ_CST);
        if (!dev)
            continue;
        virtio_driver_ok(&dev->vdev);
        virtqueue_kick(&dev->rxq);
    }
#endif
}

void virtio_net_initialize()
{
    netisr_register_poller(vnet_rx_softintr);
    netisr_register_poke(vnet_rx_poke);
    irq_on_msi_ready(vnet_upgrade_all);
    virtio_pci_foreach(VIRTIO_NET_LEGACY_ID, vnet_probe);
}
