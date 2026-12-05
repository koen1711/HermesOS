#ifndef HARDWARE_CPU_MSR_H
#define HARDWARE_CPU_MSR_H

#include <os/types.h>

static inline uint64_t rdmsr(const uint32_t msr)
{
    uint32_t lo, hi;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (uint64_t)hi << 32 | lo;
}

static inline void wrmsr(const uint32_t msr, const uint64_t value)
{
    asm volatile("wrmsr" : : "c"(msr), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)) : "memory");
}

struct cpuid_regs {
    uint32_t eax, ebx, ecx, edx;
};

static inline struct cpuid_regs cpuid(const uint32_t leaf, const uint32_t subleaf)
{
    struct cpuid_regs r;
    asm volatile("cpuid" : "=a"(r.eax), "=b"(r.ebx), "=c"(r.ecx), "=d"(r.edx) : "a"(leaf), "c"(subleaf));
    return r;
}

static inline bool cpu_is_amd()
{
    const struct cpuid_regs r = cpuid(0, 0);
    return r.ebx == 0x68747541 && r.edx == 0x69746E65 && r.ecx == 0x444D4163;
}

static inline bool cpu_is_intel()
{
    const struct cpuid_regs r = cpuid(0, 0);
    return r.ebx == 0x756E6547 && r.edx == 0x49656E69 && r.ecx == 0x6C65746E;
}

#endif //HARDWARE_CPU_MSR_H
