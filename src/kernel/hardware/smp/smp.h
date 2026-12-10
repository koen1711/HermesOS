#ifndef SMP_SMP_H
#define SMP_SMP_H

#include <os/stdint.h>
#include <os/stdbool.h>
#include <hardware/gdt/tss.h>

#define MAX_CPUS 16

struct cpu {
    struct cpu* self;
    uint64_t kernel_rsp;
    uint64_t user_rsp;
    int index;
    uint32_t apic_id;
    volatile bool online;
    volatile bool tlb_flush;
    tss_t* tss;
    uint32_t irq_depth;

    volatile bool halted;
    volatile bool fd_lookup;
    volatile uint32_t pv_eoi;
    uint64_t fpu_owner;
    uint64_t fs_base;
    uint64_t lazy_cr3;
    uint64_t drop_cr3;
} __attribute__((aligned(64)));

struct cpu* cpu_this();
struct cpu* cpu_get(int index);
int cpu_count();

bool kernel_lock_enter();
void kernel_lock_exit();
bool kernel_lock_drop();
bool net_lock_enter();
bool net_lock_try_enter();
bool net_lock_held();
void net_lock_exit();
bool net_lock_drop();

void smp_early_initialize();
void smp_initialize();
void smp_spin_poll();
void smp_kick(int index);
void smp_tlb_shootdown();
void smp_tlb_interrupt();
void smp_drop_lazy_cr3(uint64_t page_map);

#endif //SMP_SMP_H
