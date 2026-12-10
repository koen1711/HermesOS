#ifndef NET_CORE_NET_CONFIG_H
#define NET_CORE_NET_CONFIG_H

#include <os/stdbool.h>

static inline bool net_offload()
{
#ifdef HERMES_NET_NO_OFFLOAD
    return false;
#else
    return true;
#endif
}

static inline bool net_tx_batching()
{
#ifdef HERMES_NET_NO_TX_BATCH
    return false;
#else
    return true;
#endif
}

static inline bool net_giant_lock()
{
#ifdef HERMES_NET_GIANT
    return true;
#else
    return false;
#endif
}

// Build-time ablation switches for the network stack (CMake HERMES_TCP_*, HERMES_NETBUF_CACHE,
// HERMES_NETISR_IDLE_KICK, HERMES_VIRTIO_*). Every default keeps the stack as it was.

static inline bool tcp_sack_enabled()
{
#ifdef HERMES_TCP_NO_SACK
    return false;
#else
    return true;
#endif
}

static inline bool tcp_timestamps_enabled()
{
#ifdef HERMES_TCP_NO_TIMESTAMPS
    return false;
#else
    return true;
#endif
}

static inline bool tcp_wscale_enabled()
{
#ifdef HERMES_TCP_NO_WSCALE
    return false;
#else
    return true;
#endif
}

static inline bool tcp_delack_enabled()
{
#ifdef HERMES_TCP_NO_DELACK
    return false;
#else
    return true;
#endif
}

static inline bool tcp_idle_restart_enabled()
{
#ifdef HERMES_TCP_NO_IDLE_RESTART
    return false;
#else
    return true;
#endif
}

static inline bool netbuf_cache_enabled()
{
#ifdef HERMES_NETBUF_NO_CACHE
    return false;
#else
    return true;
#endif
}

static inline bool netisr_idle_kick_enabled()
{
#ifdef HERMES_NETISR_NO_IDLE_KICK
    return false;
#else
    return true;
#endif
}

static inline bool virtio_net_event_idx_enabled()
{
#ifdef HERMES_VIRTIO_NO_EVENT_IDX
    return false;
#else
    return true;
#endif
}

static inline bool virtio_net_mrg_rxbuf_enabled()
{
#ifdef HERMES_VIRTIO_NO_MRG_RXBUF
    return false;
#else
    return true;
#endif
}

static inline bool virtio_net_indirect_enabled()
{
#ifdef HERMES_VIRTIO_NO_INDIRECT
    return false;
#else
    return true;
#endif
}

static inline bool tcp_autotune_enabled()
{
#ifdef HERMES_TCP_AUTOTUNE
    return true;
#else
    return false;
#endif
}

static inline bool net_rx_poll_enabled()
{
#ifdef HERMES_NET_RX_POLL
    return true;
#else
    return false;
#endif
}

#endif //NET_CORE_NET_CONFIG_H
