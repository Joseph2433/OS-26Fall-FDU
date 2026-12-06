#pragma once

#include <common/defines.h>
#include <common/list.h>
#include <common/sem.h>
#include <common/rbtree.h>
#include <kernel/pt.h>

enum procstate { UNUSED, RUNNABLE, RUNNING, SLEEPING, DEEPSLEEPING, ZOMBIE };

typedef struct UserContext {
    u64 x[31];
    u64 sp_el0;
    u64 spsr_el1;
    u64 elr_el1;
} UserContext;

typedef struct KernelContext {
    u64 x19, x20, x21, x22, x23, x24;
    u64 x25, x26, x27, x28, x29, x30;
    u64 x0, x1; // Arguments used on the first return into proc_entry.
} KernelContext;

// Keep the C layout in sync with swtch.S and trap.S (16-byte aligned stacks).
_Static_assert(sizeof(KernelContext) == 112, "KernelContext size");
_Static_assert(__builtin_offsetof(KernelContext, x30) == 88, "LR offset");
_Static_assert(__builtin_offsetof(KernelContext, x0) == 96, "argument offset");
_Static_assert(sizeof(UserContext) == 272, "UserContext size");
_Static_assert(__builtin_offsetof(UserContext, sp_el0) == 248, "SP_EL0 offset");
_Static_assert(__builtin_offsetof(UserContext, spsr_el1) == 256, "SPSR offset");
_Static_assert(__builtin_offsetof(UserContext, elr_el1) == 264, "ELR offset");

// embeded data for procs
struct schinfo {
    ListNode run_node;
};

typedef struct Proc {
    _Atomic bool killed; // Set by another CPU, read on the way back to EL0.
    bool idle;
    int pid;
    int exitcode;
    enum procstate state;
    Semaphore childexit;
    ListNode children;
    ListNode ptnode;
    struct Proc *parent;
    struct schinfo schinfo;
    struct pgdir pgdir;
    void *kstack;
    UserContext *ucontext;
    KernelContext *kcontext;
} Proc;

void init_kproc();
void init_proc(Proc *);
WARN_RESULT Proc *create_proc();
void set_parent_to_this(Proc *);
int start_proc(Proc *, void (*entry)(u64), u64 arg);
NO_RETURN void exit(int code);
WARN_RESULT int wait(int *exitcode);
WARN_RESULT int kill(int pid);