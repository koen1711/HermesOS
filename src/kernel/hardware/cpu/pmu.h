#ifndef HARDWARE_CPU_PMU_H
#define HARDWARE_CPU_PMU_H

#include <os/types.h>

#define PMU_EVENTS(X)  \
    X(cycles)          \
    X(instructions)    \
    X(dtlb_l1_miss)    \
    X(dtlb_walk)       \
    X(itlb_walk)

#define PMU_ENUM(name) PMU_##name,
enum pmu_event { PMU_EVENTS(PMU_ENUM) PMU_EVENT_COUNT };
#undef PMU_ENUM

enum pmu_rings {
    PMU_RINGS_ALL,
    PMU_RINGS_KERNEL,
    PMU_RINGS_USER,
};

extern const char* const pmu_event_names[PMU_EVENT_COUNT];

const char* pmu_vendor();
void pmu_program(enum pmu_rings rings);
void pmu_read(uint64_t out[PMU_EVENT_COUNT]);

#endif //HARDWARE_CPU_PMU_H
