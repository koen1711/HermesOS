#ifndef DRIVERS_SCHEDULER_SCHED_POLICY_H
#define DRIVERS_SCHEDULER_SCHED_POLICY_H

#include <os/stdbool.h>

// global: one FIFO run queue that every CPU takes from. percpu: a FIFO run queue per CPU; a process returns to the CPU
// it last ran on (or its affinity), and only CPUs that would otherwise idle take work from another CPU's queue.
static inline bool sched_percpu()
{
#ifdef HERMES_SCHED_PERCPU
    return true;
#else
    return false;
#endif
}

#endif //DRIVERS_SCHEDULER_SCHED_POLICY_H
