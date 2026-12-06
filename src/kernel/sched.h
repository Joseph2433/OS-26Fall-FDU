#pragma once

#include <kernel/proc.h>

void init_sched();
void init_sched_timer(void);
void init_schinfo(struct schinfo *);

bool activate_proc(Proc *);
bool is_zombie(Proc *);
bool is_unused(Proc *);
void acquire_sched_lock();
void release_sched_lock();
void sched(enum procstate new_state);
// Caller holds sched_lock. Sleep even with a pending kill (e.g. outstanding DMA).
void sched_sleep_uninterruptible(void);

// MUST call lock_for_sched() before sched() !!!
#define yield() (acquire_sched_lock(), sched(RUNNABLE))

Proc *thisproc();
