#ifndef DRIVERS_STATS_KSTAT_H
#define DRIVERS_STATS_KSTAT_H

#include <os/types.h>
#include <hardware/smp/smp.h>
#include <hardware/timer/tsc.h>

#define KSTAT_COUNTERS(X) \
    X(context_switches)   \
    X(runq_wait_tsc)      \
    X(runq_steals)        \
    X(netisr_runs)        \
    X(netisr_tsc)         \
    X(syscalls)           \
    X(page_faults)        \
    X(huge_pages_mapped)  \
    X(huge_pages_split)   \
    X(halts)              \
    X(irqs)               \
    X(virtio_kicks)

#define KSTAT_ENUM(name) KSTAT_##name,
enum kstat_counter { KSTAT_COUNTERS(KSTAT_ENUM) KSTAT_COUNTER_COUNT };
#undef KSTAT_ENUM

#ifdef HERMES_KSTAT

struct kstat_cpu {
    uint64_t counters[KSTAT_COUNTER_COUNT];
} __attribute__((aligned(64)));

extern struct kstat_cpu kstat_cpus[MAX_CPUS];
extern struct inode_s kstat_inode;

static inline void kstat_add(const enum kstat_counter counter, const uint64_t n)
{
    __atomic_add_fetch(&kstat_cpus[cpu_this()->index].counters[counter], n, __ATOMIC_RELAXED);
}

static inline uint64_t kstat_clock()
{
    return tsc_read();
}

void kstat_initialize();

#else

static inline void kstat_add(const enum kstat_counter counter, const uint64_t n)
{
    (void)counter;
    (void)n;
}

static inline uint64_t kstat_clock()
{
    return 0;
}

static inline void kstat_initialize() {}

#endif

static inline void kstat_inc(const enum kstat_counter counter)
{
    kstat_add(counter, 1);
}

static inline void kstat_add_since(const enum kstat_counter counter, const uint64_t start)
{
    kstat_add(counter, kstat_clock() - start);
}

#endif //DRIVERS_STATS_KSTAT_H
