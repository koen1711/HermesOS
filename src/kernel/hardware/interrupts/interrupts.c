#include "interrupts.h"

#include <os/stdbool.h>
#include <os/stdint.h>
#include <os/errno.h>
#include <hardware/interrupts/irq.h>
#include <hardware/gdt/tss.h>
#include <drivers/syscalls/syscalls.h>
#include <drivers/terminal/terminal.h>
#include <hardware/timer/pit.h>
#include <drivers/scheduler/process.h>
#include <drivers/timer/callout.h>
#include <drivers/scheduler/signal.h>
#include <hardware/memory/vm.h>
#include <hardware/smp/lapic.h>
#include <hardware/smp/smp.h>
#include <drivers/stats/kstat.h>

#include "mode.h"
#include "pic/pic.h"

#ifdef HERMES_PROFILER
#include <profiler.h>
#endif

#define EXCEPTION_COUNT   32
#define PAGE_FAULT_VECTOR 14

void handle_pic_interrupt(const interrupt_context* context);

extern uint64_t exception_stub_table[EXCEPTION_COUNT]; // interrupt.asm

static const char* exception_names[EXCEPTION_COUNT] = {
    "divide error", "debug", "NMI", "breakpoint", "overflow", "bound range",
    "invalid opcode", "device not available", "double fault", "coprocessor segment overrun",
    "invalid TSS", "segment not present", "stack fault", "general protection",
    "page fault", "reserved", "x87 floating point", "alignment check",
    "machine check", "SIMD floating point", "virtualization", "control protection",
    "reserved", "reserved", "reserved", "reserved", "reserved", "reserved",
    "reserved", "VMM communication", "security", "reserved"
};

idt_entry idt[IDT_SIZE];

void idt_set_entry(const uint8_t index, const uintptr_t handler)
{
    idt_entry entry;
    entry.offset_low = handler & 0xFFFF;
    entry.selector = 0x08;
    entry.ist = IDT_DEFAULT_IST;
    entry.type_attr = 0x8E;
    entry.offset_mid = (handler >> 16) & 0xFFFF;
    entry.offset_high = (handler >> 32) & 0xFFFFFFFF;
    entry.zero = 0;

    idt[index] = entry;
}

static bool from_user_mode(const interrupt_context* context)
{
    return frame_from_workload(context);
}

static void handle_exception(const interrupt_context* context)
{
    const bool locked = from_user_mode(context) && kernel_lock_enter();

    uint64_t cr2 = 0;
    asm volatile("mov %%cr2, %0" : "=r"(cr2));

    if (from_user_mode(context) && signal_fault(context, cr2)) {
        if (locked)
            kernel_lock_exit();
        return;
    }

    terminal_printf("\nException %d (%s), error code 0x%lx\n",
                    (int)context->interrupt_number, exception_names[context->interrupt_number],
                    context->error_code);
    terminal_printf("rip 0x%lx  cs 0x%lx  rsp 0x%lx  rflags 0x%lx\n",
                    context->rip, context->cs, context->rsp, context->rflags);
    if (context->interrupt_number == PAGE_FAULT_VECTOR)
        terminal_printf("page fault address (cr2) 0x%lx\n", cr2);

    if (from_user_mode(context)) {
        terminal_printf("killing process %d\n", scheduler_get()->current->pid);
        process_exit_group(signal_for_exception(context->interrupt_number));
    }

    terminal_printf("kernel halted\n");
    while (1)
        asm volatile("cli; hlt");
}

static bool should_preempt(const interrupt_context* context)
{
    const process_t* current = scheduler_get()->current;
    if (current == nullptr)
        return false;
    return from_user_mode(context) || current->pid == IDLE_PROC_PID;
}

static bool resolve_page_fault(const interrupt_context* context)
{
    uint64_t cr2;
    asm volatile("mov %%cr2, %0" : "=r"(cr2));
    kstat_inc(KSTAT_page_faults);
    const process_t* current = scheduler_get()->current;
    return current != nullptr && current->vm != nullptr && vm_fault(current->vm, cr2, context->error_code & 2);
}

static void deliver_pending_signals(interrupt_context* context)
{
    const process_t* current = scheduler_get()->current;
    if (!from_user_mode(context) || current == nullptr || current->pid == IDLE_PROC_PID
        || !((current->sig_pending & ~current->sig_blocked) || current->sig_restore_mask))
        return;
    const bool locked = kernel_lock_enter();
    signal_deliver(context);
    if (locked)
        kernel_lock_exit();
}

static void deliver_syscall_signals(interrupt_context* context)
{
    if (!from_user_mode(context))
        return;
    process_t* current = scheduler_get()->current;
    if (current == nullptr || current->pid == IDLE_PROC_PID)
        return;
    if ((int64_t)context->rax != -ERESTARTSYS && !(current->sig_pending & ~current->sig_blocked)
        && !current->sig_restore_mask) {
        current->syscall_nr = -1;
        return;
    }
    const bool locked = kernel_lock_enter();
    signal_deliver(context);
    if (locked)
        kernel_lock_exit();
}

void syscall_dispatch(interrupt_context* context)
{
    handle_syscall(context);
    deliver_syscall_signals(context);
}

void trap_handler(interrupt_context* context)
{
    const uint64_t vector = context->interrupt_number;
    cpu_this()->halted = false;

    if (vector == TLB_SHOOTDOWN_VECTOR) {
        smp_tlb_interrupt();
        return;
    }
    if (vector == LAPIC_SPURIOUS_VECTOR)
        return;

    if (vector == LAPIC_TIMER_VECTOR || vector == RESCHED_VECTOR) {
        lapic_eoi();
        if (vector == LAPIC_TIMER_VECTOR) {
            struct cpu* cpu = cpu_this();
            cpu->irq_depth++;
            callout_tick_local();
            cpu->irq_depth--;
        }
        irq_softintr();
    } else if (vector != PAGE_FAULT_VECTOR || !resolve_page_fault(context)) {
        if (vector < EXCEPTION_COUNT)
            handle_exception(context);
        else if (vector == SYSCALL_VECTOR)
            syscall_dispatch(context);
        else if (vector >= IRQ_OFFSET && vector < IRQ_OFFSET + IRQ_MAX_LINES)
            handle_pic_interrupt(context);
    }

    const bool tick = vector == LAPIC_TIMER_VECTOR || vector == IRQ_OFFSET + PIT_IRQ;
#ifdef HERMES_PROFILER
    if (tick)
        profiler_tick();
#endif
    const bool wake = vector == RESCHED_VECTOR || (vector >= IRQ_OFFSET && vector < IRQ_OFFSET + IRQ_MAX_LINES);
    if ((tick && should_preempt(context)) || (wake && scheduler_get()->current->pid == IDLE_PROC_PID))
        process_yield();
    if (vector != SYSCALL_VECTOR)
        deliver_pending_signals(context);
}



bool are_interrupts_enabled()
{
    uint64_t flags;
    asm volatile ( "pushfq\n\t"
                   "popq %0"
                   : "=g"(flags) );
    return flags & 1 << 9;
}


void idt_initialize()
{

    struct {
        uint16_t size;
        uint64_t address;
    } __attribute__((packed)) idtr;

    idtr.size = IDT_SIZE * IDT_ENTRY_SIZE - 1;
    idtr.address = (uint64_t)idt;

    for (int i = 0; i < EXCEPTION_COUNT; i++)
        idt_set_entry(i, exception_stub_table[i]);
#ifdef HERMES_UNIKERNEL
    idt[2].ist = IST_FATAL;
    idt[8].ist = IST_FATAL;
#endif

    pic_remap(IRQ_OFFSET, IRQ_OFFSET + 8);

    asm volatile("lidt %0" : : "m"(idtr));
}
