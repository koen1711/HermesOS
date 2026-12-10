#include "smp.h"

#include "acpi.h"
#include "lapic.h"
#include <hardware/cpu/msr.h>
#include <hardware/gdt/tss.h>
#include <hardware/interrupts/interrupts.h>
#include <hardware/interrupts/irq.h>
#include <hardware/memory/alloc.h>
#include <hardware/memory/mmu.h>
#include <hardware/memory/pmm.h>
#include <drivers/scheduler/process.h>
#include <drivers/syscalls/syscalls.h>
#include <drivers/terminal/terminal.h>
#include <hardware/timer/tsc.h>
#include <drivers/net/core/netif.h>
#include <drivers/net/socket/socket.h>

#define AP_TRAMPOLINE_BASE 0x8000
#define AP_STARTUP_TIMEOUT_US 200000
#ifndef HERMES_SCHED_HZ
#define HERMES_SCHED_HZ 1000
#endif

#define MSR_GS_BASE 0xC0000101
#define MSR_KERNEL_GS_BASE 0xC0000102

extern uint8_t ap_trampoline_start[], ap_trampoline_end[];
extern uint64_t ap_trampoline_cr3[], ap_trampoline_stack[], ap_trampoline_entry[];
extern uint64_t gdt_start[];
extern void irq_lapic_timer(), irq_tlb_shootdown(), irq_resched(), irq_lapic_spurious();

static struct cpu cpus[MAX_CPUS] = { [0] = { .self = &cpus[0], .index = 0, .online = true, .tss = &task_state_segment } };
static int ncpus = 1;

struct owner_lock {
    volatile uint32_t locked;
    volatile int owner;
} __attribute__((aligned(64)));

static struct owner_lock kernel_lock = { .owner = -1 };
static struct owner_lock net_lock = { .owner = -1 };

static struct {
    uint16_t size;
    uint64_t address;
} __attribute__((packed)) kernel_gdtr, kernel_idtr;

static void cpu_install(struct cpu* cpu)
{
    cpu->self = cpu;
    wrmsr(MSR_GS_BASE, (uint64_t)cpu);
#ifdef HERMES_UNIKERNEL
    wrmsr(MSR_KERNEL_GS_BASE, (uint64_t)cpu);
#else
    wrmsr(MSR_KERNEL_GS_BASE, 0);
#endif
}

struct cpu* cpu_this()
{
    struct cpu* cpu;
    asm volatile("mov %%gs:0, %0" : "=r"(cpu));
    return cpu;
}

struct cpu* cpu_get(const int index)
{
    return index >= 0 && index < ncpus ? &cpus[index] : nullptr;
}

int cpu_count()
{
    return ncpus;
}

static void tlb_flush_local()
{
    uint64_t cr3;
    asm volatile("mov %%cr3, %0; mov %0, %%cr3" : "=r"(cr3) : : "memory");
}

static void tlb_poll(struct cpu* cpu)
{
#ifdef HERMES_LAZY_TLB
    const uint64_t drop = __atomic_load_n(&cpu->drop_cr3, __ATOMIC_ACQUIRE);
    if (drop) {
        if (read_cr3() == drop)
            switch_vm(mmu_kernel_page_map());
        uint64_t expected = drop;
        __atomic_compare_exchange_n(&cpu->lazy_cr3, &expected, 0, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->drop_cr3, 0, __ATOMIC_RELEASE);
    }
#endif
    if (cpu->tlb_flush) {
        tlb_flush_local();
        __atomic_store_n(&cpu->tlb_flush, false, __ATOMIC_RELEASE);
    }
}

static void owner_lock_acquire(struct owner_lock* lock, struct cpu* cpu)
{
    while (__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&lock->locked, __ATOMIC_RELAXED)) {
            tlb_poll(cpu);
            asm volatile("pause");
        }
    }
    lock->owner = cpu->index;
}

static void owner_lock_release(struct owner_lock* lock)
{
    lock->owner = -1;
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELEASE);
}

bool kernel_lock_enter()
{
    struct cpu* cpu = cpu_this();
    if (kernel_lock.owner == cpu->index)
        return false;
    if (net_lock.owner == cpu->index) {
        terminal_printf("\nlock order violation: kernel lock taken under net lock, from 0x%lx\n",
                        (uint64_t)__builtin_return_address(0));
        while (1)
            asm volatile("cli; hlt");
    }
    owner_lock_acquire(&kernel_lock, cpu);
    return true;
}

void kernel_lock_exit()
{
    owner_lock_release(&kernel_lock);
}

bool kernel_lock_drop()
{
    if (kernel_lock.owner != cpu_this()->index)
        return false;
    kernel_lock_exit();
    return true;
}

bool net_lock_enter()
{
    struct cpu* cpu = cpu_this();
    if (net_lock.owner == cpu->index)
        return false;
    if (sock_lock_any_held()) {
        terminal_printf("\nlock order violation: net lock taken under a socket lock, from 0x%lx\n",
                        (uint64_t)__builtin_return_address(0));
        while (1)
            asm volatile("cli; hlt");
    }
    owner_lock_acquire(&net_lock, cpu);
    netif_tx_batch_begin();
    return true;
}

bool net_lock_try_enter()
{
    if (__atomic_load_n(&net_lock.locked, __ATOMIC_RELAXED)
        || __atomic_exchange_n(&net_lock.locked, 1, __ATOMIC_ACQUIRE))
        return false;
    net_lock.owner = cpu_this()->index;
    netif_tx_batch_begin();
    return true;
}

bool net_lock_held()
{
    return net_lock.owner == cpu_this()->index;
}

void net_lock_exit()
{
    owner_lock_release(&net_lock);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    netif_tx_batch_end();
}

bool net_lock_drop()
{
    if (net_lock.owner != cpu_this()->index)
        return false;
    net_lock_exit();
    return true;
}

void smp_kick(const int index)
{
    if (ncpus > 1 && index >= 0 && index < ncpus && cpus[index].online)
        lapic_send_ipi(cpus[index].apic_id, RESCHED_VECTOR);
}

void smp_spin_poll()
{
    if (ncpus > 1)
        tlb_poll(cpu_this());
}

void smp_tlb_shootdown()
{
    if (ncpus == 1)
        return;
    const struct cpu* self = cpu_this();
    for (int i = 0; i < ncpus; i++) {
        if (&cpus[i] != self && cpus[i].online)
            __atomic_store_n(&cpus[i].tlb_flush, true, __ATOMIC_RELEASE);
    }
    lapic_send_others(TLB_SHOOTDOWN_VECTOR);
    for (int i = 0; i < ncpus; i++) {
        while (__atomic_load_n(&cpus[i].tlb_flush, __ATOMIC_ACQUIRE)) {
            smp_spin_poll();
            asm volatile("pause");
        }
    }
}

void smp_drop_lazy_cr3(const uint64_t page_map)
{
    struct cpu* self = cpu_this();
    const uint64_t flags = irq_save();
    if (read_cr3() == page_map)
        switch_vm(mmu_kernel_page_map());
    if (self->lazy_cr3 == page_map)
        __atomic_store_n(&self->lazy_cr3, 0, __ATOMIC_RELEASE);
    irq_restore(flags);
    for (int i = 0; i < ncpus; i++) {
        struct cpu* cpu = &cpus[i];
        if (cpu == self || !cpu->online || __atomic_load_n(&cpu->lazy_cr3, __ATOMIC_ACQUIRE) != page_map)
            continue;
        uint64_t expected = 0;
        while (!__atomic_compare_exchange_n(&cpu->drop_cr3, &expected, page_map, false, __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE)) {
            expected = 0;
            smp_spin_poll();
            asm volatile("pause");
        }
        lapic_send_ipi(cpu->apic_id, TLB_SHOOTDOWN_VECTOR);
        while (__atomic_load_n(&cpu->drop_cr3, __ATOMIC_ACQUIRE)) {
            smp_spin_poll();
            asm volatile("pause");
        }
    }
}

void smp_tlb_interrupt()
{
    tlb_poll(cpu_this());
    lapic_eoi();
}

static void install_tss(const int index, tss_t* tss)
{
    const uint64_t base = (uint64_t)tss;
    constexpr uint64_t limit = sizeof(tss_t) - 1;
    const int slot = TSS_GDT_INDEX + 2 * index;
    tss->iopb = sizeof(tss_t);
    gdt_start[slot] = (limit & 0xFFFF) | ((base & 0xFFFFFF) << 16) | (0x89ULL << 40) | (((limit >> 16) & 0xF) << 48)
                      | (((base >> 24) & 0xFF) << 56);
    gdt_start[slot + 1] = base >> 32;
    asm volatile("ltr %w0" : : "r"((uint16_t)(slot * 8)));
}

static volatile int booting_index;

static void ap_main()
{
    struct cpu* cpu = &cpus[booting_index];
    cpu_install(cpu);

    asm volatile("lgdt %0" : : "m"(kernel_gdtr));
    asm volatile("pushq $0x08; leaq 1f(%%rip), %%rax; pushq %%rax; lretq; 1:" : : : "rax", "memory");
    asm volatile("lidt %0" : : "m"(kernel_idtr));
    install_tss(cpu->index, cpu->tss);
    mmu_cpu_initialize();
    syscalls_cpu_initialize();

    asm volatile("fninit");
    constexpr uint32_t mxcsr = 0x1F80;
    asm volatile("ldmxcsr %0" : : "m"(mxcsr));

    lapic_enable(true);
    lapic_timer_start();
    __atomic_store_n(&cpu->online, true, __ATOMIC_RELEASE);

    process_idle_loop();
}

static bool start_ap(struct cpu* cpu)
{
    void* stack = alloc_kernel_pages(KERNEL_STACK_PAGES);
    tss_t* tss = malloc_safe(sizeof(tss_t));
    if (!stack || !tss)
        return false;

    cpu->tss = tss;
#ifdef HERMES_UNIKERNEL
    tss_install_ist(tss, cpu->index);
#endif
    if (!process_create_idle(cpu->index, (uint64_t)stack))
        return false;

    memcpy((void*)AP_TRAMPOLINE_BASE, ap_trampoline_start, ap_trampoline_end - ap_trampoline_start);
    const uint64_t offset_cr3 = (uint8_t*)ap_trampoline_cr3 - ap_trampoline_start;
    const uint64_t offset_stack = (uint8_t*)ap_trampoline_stack - ap_trampoline_start;
    const uint64_t offset_entry = (uint8_t*)ap_trampoline_entry - ap_trampoline_start;
    *(uint64_t*)(AP_TRAMPOLINE_BASE + offset_cr3) = mmu_kernel_page_map();
    *(uint64_t*)(AP_TRAMPOLINE_BASE + offset_stack) = (uint64_t)stack + KERNEL_STACK_SIZE;
    *(uint64_t*)(AP_TRAMPOLINE_BASE + offset_entry) = (uint64_t)ap_main;
    booting_index = cpu->index;

    lapic_send_init(cpu->apic_id);
    const uint64_t t0 = tsc_micros();
    while (tsc_micros() - t0 < 10000)
        asm volatile("pause");
    for (int attempt = 0; attempt < 2 && !cpu->online; attempt++) {
        lapic_send_startup(cpu->apic_id, AP_TRAMPOLINE_BASE >> 12);
        const uint64_t start = tsc_micros();
        while (!__atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) && tsc_micros() - start < AP_STARTUP_TIMEOUT_US)
            asm volatile("pause");
    }
    return cpu->online;
}

void smp_early_initialize()
{
    cpu_install(&cpus[0]);
}

void smp_initialize()
{
    uint8_t apic_ids[MAX_CPUS];
    uint64_t lapic_phys = 0;
    const int found = acpi_find_cpus(apic_ids, MAX_CPUS, &lapic_phys);
    if (found < 1 || !lapic_initialize(lapic_phys))
        return;

    kernel_gdtr.size = 0x800 - 1;
    kernel_gdtr.address = (uint64_t)gdt_start;
    asm volatile("sidt %0" : "=m"(kernel_idtr));
    idt_set_entry(LAPIC_TIMER_VECTOR, (uintptr_t)irq_lapic_timer);
    idt_set_entry(TLB_SHOOTDOWN_VECTOR, (uintptr_t)irq_tlb_shootdown);
    idt_set_entry(RESCHED_VECTOR, (uintptr_t)irq_resched);
    idt_set_entry(LAPIC_SPURIOUS_VECTOR, (uintptr_t)irq_lapic_spurious);

    const uint64_t flags = irq_save();
    const bool locked = kernel_lock_enter();
    lapic_enable(false);
    if (found > 1)
        lapic_timer_calibrate(HERMES_SCHED_HZ);
    const uint32_t bsp = lapic_id();
    cpus[0].apic_id = bsp;

    for (int i = 0; i < found; i++) {
        if (apic_ids[i] == bsp || ncpus >= MAX_CPUS)
            continue;
        struct cpu* cpu = &cpus[ncpus];
        cpu->index = ncpus;
        cpu->apic_id = apic_ids[i];

        ncpus++;
        if (!start_ap(cpu)) {
            terminal_printf("smp: cpu with apic id %d did not start\n", apic_ids[i]);
            ncpus--;
        }
    }
    terminal_printf("smp: %d cpus online\n", ncpus);
    if (irq_switch_to_ioapic()) {
        lapic_enable(true);
        terminal_printf("smp: interrupts routed through the ioapic\n");
        irq_msi_ready();
    }
    if (locked)
        kernel_lock_exit();
    irq_restore(flags);
}
