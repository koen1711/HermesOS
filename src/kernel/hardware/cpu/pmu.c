#include "pmu.h"

#include <hardware/cpu/msr.h>

#define EVTSEL_USR (1ULL << 16)
#define EVTSEL_OS (1ULL << 17)
#define EVTSEL_EN (1ULL << 22)
#define EVTSEL(event, umask) (((event) & 0xFFULL) | ((uint64_t)(umask) << 8) | (((event) & 0xF00ULL) << 24))

#define AMD_PERF_CTL(n) (0xC0010200 + 2 * (n))
#define AMD_PERF_CTR(n) (0xC0010201 + 2 * (n))
#define AMD_CPUID_EXT_FEATURES 0x80000001
#define AMD_ECX_PERFCTR_CORE (1u << 23)
#define AMD_FIRST_COUNTER 1 // counter 0 belongs to the sampling profiler

#define INTEL_PERFEVTSEL(n) (0x186 + (n))
#define INTEL_PMC(n) (0xC1 + (n))
#define INTEL_FIXED_CTR_INSTRUCTIONS 0x309
#define INTEL_FIXED_CTR_CYCLES 0x30A
#define INTEL_FIXED_CTR_CTRL 0x38D
#define INTEL_PERF_GLOBAL_CTRL 0x38F
#define INTEL_FIXED_OS 0x1
#define INTEL_FIXED_USR 0x2

#define PMU_NAME(name) #name,
const char* const pmu_event_names[PMU_EVENT_COUNT] = { PMU_EVENTS(PMU_NAME) };
#undef PMU_NAME

static const uint64_t amd_events[PMU_EVENT_COUNT] = {
    [PMU_cycles] = EVTSEL(0x76, 0x00),
    [PMU_instructions] = EVTSEL(0xC0, 0x00),
    [PMU_dtlb_l1_miss] = EVTSEL(0x45, 0xFF),
    [PMU_dtlb_walk] = EVTSEL(0x45, 0xF0),
    [PMU_itlb_walk] = EVTSEL(0x85, 0x0F),
};

static const uint64_t intel_gp_events[] = {
    [0] = EVTSEL(0x08, 0x0E), // DTLB_LOAD_MISSES.WALK_COMPLETED
    [1] = EVTSEL(0x85, 0x0E), // ITLB_MISSES.WALK_COMPLETED
};

enum pmu_kind { PMU_UNKNOWN, PMU_NONE, PMU_AMD, PMU_INTEL };

static enum pmu_kind kind;

static enum pmu_kind probe()
{
    if (cpu_is_amd()) {
        if (cpuid(0x80000000, 0).eax < AMD_CPUID_EXT_FEATURES)
            return PMU_NONE;
        return cpuid(AMD_CPUID_EXT_FEATURES, 0).ecx & AMD_ECX_PERFCTR_CORE ? PMU_AMD : PMU_NONE;
    }
    if (cpu_is_intel() && cpuid(0, 0).eax >= 0xA) {
        const struct cpuid_regs r = cpuid(0xA, 0);
        const uint32_t version = r.eax & 0xFF;
        const uint32_t gp_counters = r.eax >> 8 & 0xFF;
        const uint32_t fixed_counters = r.edx & 0x1F;
        return version >= 2 && gp_counters >= 2 && fixed_counters >= 2 ? PMU_INTEL : PMU_NONE;
    }
    return PMU_NONE;
}

static enum pmu_kind detect()
{
    if (kind == PMU_UNKNOWN)
        kind = probe();
    return kind;
}

const char* pmu_vendor()
{
    switch (detect()) {
    case PMU_AMD: return "amd";
    case PMU_INTEL: return "intel";
    default: return "none";
    }
}

static uint64_t ring_bits(const enum pmu_rings rings)
{
    switch (rings) {
    case PMU_RINGS_KERNEL: return EVTSEL_OS;
    case PMU_RINGS_USER: return EVTSEL_USR;
    default: return EVTSEL_OS | EVTSEL_USR;
    }
}

static void amd_program(const enum pmu_rings rings)
{
    for (int e = 0; e < PMU_EVENT_COUNT; e++) {
        wrmsr(AMD_PERF_CTL(AMD_FIRST_COUNTER + e), 0);
        wrmsr(AMD_PERF_CTR(AMD_FIRST_COUNTER + e), 0);
        wrmsr(AMD_PERF_CTL(AMD_FIRST_COUNTER + e), amd_events[e] | ring_bits(rings) | EVTSEL_EN);
    }
}

static void intel_program(const enum pmu_rings rings)
{
    wrmsr(INTEL_PERF_GLOBAL_CTRL, 0);
    const uint64_t fixed = (rings == PMU_RINGS_KERNEL ? INTEL_FIXED_OS
                            : rings == PMU_RINGS_USER ? INTEL_FIXED_USR
                                                      : INTEL_FIXED_OS | INTEL_FIXED_USR);
    wrmsr(INTEL_FIXED_CTR_CTRL, fixed | fixed << 4);
    wrmsr(INTEL_FIXED_CTR_INSTRUCTIONS, 0);
    wrmsr(INTEL_FIXED_CTR_CYCLES, 0);
    for (int i = 0; i < 2; i++) {
        wrmsr(INTEL_PMC(i), 0);
        wrmsr(INTEL_PERFEVTSEL(i), intel_gp_events[i] | ring_bits(rings) | EVTSEL_EN);
    }
    wrmsr(INTEL_PERF_GLOBAL_CTRL, 0x3ULL | 0x3ULL << 32);
}

void pmu_program(const enum pmu_rings rings)
{
    switch (detect()) {
    case PMU_AMD: amd_program(rings); break;
    case PMU_INTEL: intel_program(rings); break;
    default: break;
    }
}

void pmu_read(uint64_t out[PMU_EVENT_COUNT])
{
    for (int e = 0; e < PMU_EVENT_COUNT; e++)
        out[e] = 0;
    switch (detect()) {
    case PMU_AMD:
        for (int e = 0; e < PMU_EVENT_COUNT; e++)
            out[e] = rdmsr(AMD_PERF_CTR(AMD_FIRST_COUNTER + e));
        break;
    case PMU_INTEL:
        out[PMU_cycles] = rdmsr(INTEL_FIXED_CTR_CYCLES);
        out[PMU_instructions] = rdmsr(INTEL_FIXED_CTR_INSTRUCTIONS);
        out[PMU_dtlb_walk] = rdmsr(INTEL_PMC(0));
        out[PMU_itlb_walk] = rdmsr(INTEL_PMC(1));
        break;
    default: break;
    }
}
