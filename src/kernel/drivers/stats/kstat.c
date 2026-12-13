#ifdef HERMES_KSTAT

#include "kstat.h"

#include <drivers/fs/vfs/driver.h>
#include <drivers/net/core/netif.h>
#include <drivers/net/tcp/tcp_var.h>
#include <hardware/cpu/pmu.h>
#include <hardware/interrupts/irq.h>
#include <utils/str/str.h>
#include <utils/str/vsnprintf.h>
#include <utils/sync/spinlock.h>
#include <hardware/memory/alloc.h>
#include <os/errno.h>

#define SNAPSHOT_TIMEOUT_US 50000
#define REPORT_SIZE 32768

#define TCP_FIELDS(X) X(sndbyte) X(rcvbyte) X(sndpack) X(rcvpack) X(sndrexmitpack) \
                      X(rcvduppack) X(rcvoopack) X(drops) X(accepts) X(connects)

struct kstat_cpu kstat_cpus[MAX_CPUS];

struct pmu_snapshot {
    uint64_t generation;
    uint64_t programmed;
    uint64_t events[PMU_EVENT_COUNT];
} __attribute__((aligned(64)));

static struct pmu_snapshot pmu_cpus[MAX_CPUS];

static uint64_t request_generation;
static uint64_t rings_generation = 1;
static enum pmu_rings rings;

static struct kstat_cpu base_counters[MAX_CPUS];
static uint64_t base_events[MAX_CPUS][PMU_EVENT_COUNT];

static spinlock_t report_lock;
static char report[REPORT_SIZE];
static size_t report_len;

static const char* const counter_names[KSTAT_COUNTER_COUNT] = {
#define KSTAT_NAME(name) #name,
    KSTAT_COUNTERS(KSTAT_NAME)
#undef KSTAT_NAME
};

static const char* const ring_names[] = { "all", "kernel", "user" };

static void snapshot_local()
{
    struct pmu_snapshot* self = &pmu_cpus[cpu_this()->index];
    const uint64_t wanted = __atomic_load_n(&request_generation, __ATOMIC_ACQUIRE);
    if (self->generation == wanted)
        return;
    const uint64_t rings_wanted = __atomic_load_n(&rings_generation, __ATOMIC_ACQUIRE);
#ifdef HERMES_KSTAT_PMU
    if (self->programmed != rings_wanted) {
        pmu_program(rings);
        self->programmed = rings_wanted;
    }
    pmu_read(self->events);
#else
    (void)rings_wanted;
#endif
    __atomic_store_n(&self->generation, wanted, __ATOMIC_RELEASE);
}

static void snapshot_all()
{
    const uint64_t wanted = __atomic_add_fetch(&request_generation, 1, __ATOMIC_ACQ_REL);
    const int self = cpu_this()->index;
    for (int i = 0; i < cpu_count(); i++)
        if (i != self)
            smp_kick(i);

    const uint64_t flags = irq_save();
    snapshot_local();
    irq_restore(flags);

    const uint64_t start = tsc_micros();
    for (int i = 0; i < cpu_count(); i++)
        while (cpu_get(i)->online && __atomic_load_n(&pmu_cpus[i].generation, __ATOMIC_ACQUIRE) != wanted
               && tsc_micros() - start < SNAPSHOT_TIMEOUT_US)
            asm volatile("pause");
}

static void reset_bases()
{
    for (int i = 0; i < cpu_count(); i++) {
        for (int c = 0; c < KSTAT_COUNTER_COUNT; c++)
            base_counters[i].counters[c] = __atomic_load_n(&kstat_cpus[i].counters[c], __ATOMIC_RELAXED);
        memcpy(base_events[i], pmu_cpus[i].events, sizeof(base_events[i]));
    }
}

static __attribute__((format(printf, 1, 2))) void emit(const char* format, ...)
{
    va_list args;
    va_start(args, format);
    const int n = vsnprintf(report + report_len, REPORT_SIZE - report_len, format, args);
    va_end(args);
    if (n > 0)
        report_len = report_len + n < REPORT_SIZE ? report_len + n : REPORT_SIZE - 1;
}

static void build_report()
{
    report_len = 0;
    emit("config %s\n", HERMES_CONFIG_STRING);
#ifdef HERMES_KSTAT_PMU
    emit("pmu %s\nrings %s\n", pmu_vendor(), ring_names[rings]);
#else
    emit("pmu off\n");
#endif
    emit("tsc_hz %lu\ncpus %d\n", tsc_ticks_from_micros(1000000), cpu_count());

    uint64_t counter_totals[KSTAT_COUNTER_COUNT] = { 0 };
    uint64_t event_totals[PMU_EVENT_COUNT] = { 0 };
    for (int i = 0; i < cpu_count(); i++) {
        for (int c = 0; c < KSTAT_COUNTER_COUNT; c++) {
            const uint64_t v = __atomic_load_n(&kstat_cpus[i].counters[c], __ATOMIC_RELAXED) - base_counters[i].counters[c];
            counter_totals[c] += v;
            emit("cpu.%d.%s %lu\n", i, counter_names[c], v);
        }
#ifdef HERMES_KSTAT_PMU
        for (int e = 0; e < PMU_EVENT_COUNT; e++) {
            const uint64_t v = pmu_cpus[i].events[e] - base_events[i][e];
            event_totals[e] += v;
            emit("cpu.%d.pmu.%s %lu\n", i, pmu_event_names[e], v);
        }
#endif
    }
    for (int c = 0; c < KSTAT_COUNTER_COUNT; c++)
        emit("%s %lu\n", counter_names[c], counter_totals[c]);
#ifdef HERMES_KSTAT_PMU
    for (int e = 0; e < PMU_EVENT_COUNT; e++)
        emit("pmu.%s %lu\n", pmu_event_names[e], event_totals[e]);
#else
    (void)event_totals;
#endif

#define TCP_EMIT(field) emit("tcp.%s %lu\n", #field, __atomic_load_n(&tcpstat.field, __ATOMIC_RELAXED));
    TCP_FIELDS(TCP_EMIT)
#undef TCP_EMIT

    for (struct netif* nif = netif_first(); nif; nif = netif_next(nif)) {
        const struct netif_stats* s = &nif->stats;
        emit("netif.%s.rx_packets %lu\nnetif.%s.rx_bytes %lu\nnetif.%s.rx_dropped %lu\n",
             nif->name, s->rx_packets, nif->name, s->rx_bytes, nif->name, s->rx_dropped);
        emit("netif.%s.tx_packets %lu\nnetif.%s.tx_bytes %lu\nnetif.%s.tx_dropped %lu\n",
             nif->name, s->tx_packets, nif->name, s->tx_bytes, nif->name, s->tx_dropped);
    }
}

static int kstat_open(struct inode_s* node, struct file_s* f)
{
    (void)node;
    (void)f;
    return 0;
}

static ssize_t kstat_read(struct file_s* f, void* buf, const size_t len)
{
    spinlock_acquire(&report_lock);
    if (f->file_position == 0) {
        snapshot_all();
        build_report();
    }
    const size_t available = f->file_position < report_len ? report_len - f->file_position : 0;
    const size_t n = len < available ? len : available;
    memcpy(buf, report + f->file_position, n);
    spinlock_release(&report_lock);
    f->file_position += n;
    return (ssize_t)n;
}

static bool command_is(const char* buf, const size_t len, const char* command)
{
    const size_t n = strlen(command);
    return len >= n && memcmp(buf, command, n) == 0;
}

static ssize_t kstat_write(struct file_s* f, const void* buf, const size_t len)
{
    (void)f;
    spinlock_acquire(&report_lock);
    if (command_is(buf, len, "rings kernel"))
        rings = PMU_RINGS_KERNEL;
    else if (command_is(buf, len, "rings user"))
        rings = PMU_RINGS_USER;
    else if (command_is(buf, len, "rings all"))
        rings = PMU_RINGS_ALL;
    else if (!command_is(buf, len, "reset")) {
        spinlock_release(&report_lock);
        return -EINVAL;
    }
    if (!command_is(buf, len, "reset"))
        __atomic_add_fetch(&rings_generation, 1, __ATOMIC_ACQ_REL);
    snapshot_all();
    reset_bases();
    spinlock_release(&report_lock);
    return (ssize_t)len;
}

static file_operations_t kstat_fops = { .open = kstat_open, .read = kstat_read, .write = kstat_write };
inode_t kstat_inode = { .id = 0x4B53, .type = INODE_CHAR, .fops = &kstat_fops };

void kstat_initialize()
{
    spinlock_init(&report_lock, "kstat");
    irq_register_softintr(snapshot_local);
}

#endif
