#ifndef OPOS_SCHEDULER_H
#define OPOS_SCHEDULER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Every thread of every program: starting Wine alone takes over 16. */
#define SCHEDULER_TASK_CAPACITY 64
#define SCHEDULER_FPU_STATE_SIZE 512

typedef void (*scheduler_task_entry)(void *argument);

void scheduler_initialize(void);
void *scheduler_timer_tick(void *interrupt_frame);
/* The yield interrupt (SCHEDULER_YIELD_VECTOR): a task that just went to
   sleep or blocked hands the processor on at once. */
#define SCHEDULER_YIELD_VECTOR 0x81
void *scheduler_yield(void *interrupt_frame);
bool scheduler_spawn(scheduler_task_entry entry, void *argument,
                     uint64_t *task_id);
bool scheduler_task_finished(uint64_t task_id);
bool scheduler_task_slot(uint64_t task_id, size_t *slot);
bool scheduler_self_test(void);
size_t scheduler_current_slot(void);
void scheduler_set_current_context(void *context);
void *scheduler_current_context(void);
bool scheduler_activate_current_address_space(uint64_t address_space);
void scheduler_set_user_return_stack(uintptr_t stack_pointer);
uintptr_t scheduler_user_return_stack(void);
void scheduler_linux_syscall_enter(uint64_t fs_base);
void scheduler_linux_syscall_leave(uint64_t fs_base);
void scheduler_linux_syscall_set_user_stack(uintptr_t stack_pointer);
uintptr_t scheduler_linux_syscall_user_stack(void);
void scheduler_set_user_fs_base(uint64_t fs_base);
/* The current task's user GS base (ARCH_SET_GS), kept across switches. */
void scheduler_set_user_gs_base(uint64_t gs_base);
/* The current task's three set_thread_area descriptors (GDT 12-14). */
void scheduler_set_user_tls(const uint64_t descriptors[3]);
void scheduler_user_tls(uint64_t descriptors[3]);
uint64_t scheduler_user_gs_base(void);
void scheduler_reset_fpu_state(void);
void scheduler_save_current_fpu(uint8_t state[SCHEDULER_FPU_STATE_SIZE]);
void scheduler_restore_current_fpu(
    const uint8_t state[SCHEDULER_FPU_STATE_SIZE]);
bool scheduler_sleep_until(uint64_t wake_tick);
/* Lets other runnable tasks run first, then returns (sched_yield). */
void scheduler_yield_current(void);
bool scheduler_block_current_locked(const void *event);
/* Like scheduler_block_current_locked, but also wakes at wake_tick. */
bool scheduler_block_current_until_locked(const void *event,
                                          uint64_t wake_tick);
/*
 * Kernel code of a task that has no program context can be preempted by
 * the timer only while this is enabled (the boot task starts with it on,
 * spawned tasks with it off). With it off the task gives up the processor
 * only when it sleeps or blocks, so it never stops halfway through
 * changing shared kernel state.
 */
void scheduler_set_kernel_preemption(bool enabled);
/*
 * Interrupts a task's waits: a blocked or sleeping task wakes, and until
 * scheduler_clear_interrupt its blocking waits return false at once
 * (sleeps return early). Used to end processes stuck in a wait.
 */
void scheduler_interrupt_task(size_t slot);
void scheduler_clear_interrupt(void);
/* Timer ticks a task was running for, and ticks nothing was running. */
uint64_t scheduler_task_run_ticks(size_t slot);
uint64_t scheduler_idle_ticks(void);
void scheduler_wake_event(const void *event);
size_t scheduler_wake_event_count(const void *event, size_t maximum);

#endif
