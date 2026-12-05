#ifndef NET_CORE_NETISR_MODE_H
#define NET_CORE_NETISR_MODE_H

// softintr: RX and protocol queues run in softints on whichever CPU takes the interrupt or idles. thread: one kernel
// thread, woken by the softint, does that work as a schedulable process. poll: the last CPU runs no processes and
// busy-polls the NIC with its interrupts left off.
enum netisr_mode {
    NETISR_MODE_SOFTINTR,
    NETISR_MODE_THREAD,
    NETISR_MODE_POLL,
};

static inline enum netisr_mode netisr_mode()
{
#if defined(HERMES_NETISR_THREAD)
    return NETISR_MODE_THREAD;
#elif defined(HERMES_NETISR_POLL)
    return NETISR_MODE_POLL;
#else
    return NETISR_MODE_SOFTINTR;
#endif
}

#endif //NET_CORE_NETISR_MODE_H
