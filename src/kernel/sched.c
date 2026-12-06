#include <kernel/sched.h>
#include <kernel/proc.h>
#include <kernel/mem.h>
#include <kernel/printk.h>
#include <aarch64/intrinsic.h>
#include <kernel/cpu.h>
#include <common/rbtree.h>

static SpinLock sched_lock;
static ListNode run_queue;
static struct timer slice_timer[NCPU];
enum { RR_SLICE_MS = 5 };

static void slice_expired(struct timer *timer)
{
    // Rearm on this CPU before yield(): the suspended task may resume elsewhere.
    set_cpu_timer(timer);
    yield();
}

void init_sched_timer(void)
{
    struct timer *timer = &slice_timer[cpuid()];
    timer->elapse = RR_SLICE_MS;
    timer->handler = slice_expired;
    set_cpu_timer(timer);
}

extern void swtch(KernelContext *new_ctx, KernelContext **old_ctx);

void init_sched()
{
    init_spinlock(&sched_lock);
    init_list_node(&run_queue);
    for (int i = 0; i < NCPU; i++) {
        Proc *idle = &cpus[i].sched.idle;
        idle->idle = true;
        idle->pid = -1 - i;
        idle->state = RUNNING;
        init_schinfo(&idle->schinfo);
        // The boot stack becomes this CPU's idle stack on its first switch.
        cpus[i].sched.current = idle;
    }
}

Proc *thisproc()
{
    return cpus[cpuid()].sched.current;
}

void init_schinfo(struct schinfo *p)
{
    init_list_node(&p->run_node);
}

void acquire_sched_lock()
{
    acquire_spinlock(&sched_lock);
}

void release_sched_lock()
{
    release_spinlock(&sched_lock);
}

bool is_zombie(Proc *p)
{
    bool r;
    acquire_sched_lock();
    r = p->state == ZOMBIE;
    release_sched_lock();
    return r;
}

bool is_unused(Proc *p)
{
    bool r;
    acquire_sched_lock();
    r = p->state == UNUSED;
    release_sched_lock();
    return r;
}

bool _activate_proc(Proc *p, bool onalert)
{
    acquire_sched_lock();
    if (p->state == RUNNING || p->state == RUNNABLE || p->state == ZOMBIE ||
        (onalert && p->state == DEEPSLEEPING)) {
        release_sched_lock();
        return false;
    }
    ASSERT(!p->idle && (p->state == SLEEPING || p->state == DEEPSLEEPING || p->state == UNUSED));
    ASSERT(_empty_list(&p->schinfo.run_node));
    p->state = RUNNABLE;
    _insert_into_list(run_queue.prev, &p->schinfo.run_node);
    release_sched_lock();
    return true;
}

static void update_this_state(enum procstate new_state)
{
    Proc *p = thisproc();
    ASSERT(new_state == RUNNABLE || new_state == SLEEPING ||
           new_state == DEEPSLEEPING || new_state == ZOMBIE);
    ASSERT(!p->idle || new_state == RUNNABLE);
    p->state = new_state;
    // Only RUNNABLE non-idle processes are on the shared FIFO queue.
    if (!p->idle && new_state == RUNNABLE)
        _insert_into_list(run_queue.prev, &p->schinfo.run_node);
}

static Proc *pick_next()
{
    if (_empty_list(&run_queue))
        return &cpus[cpuid()].sched.idle;
    ListNode *node = run_queue.next;
    _detach_from_list(node);
    return container_of(node, Proc, schinfo.run_node);
}

static void update_this_proc(Proc *p)
{
    cpus[cpuid()].sched.current = p;
}

// A simple scheduler.
// You are allowed to replace it with whatever you like.
// call with sched_lock
static void switch_locked(enum procstate new_state)
{
    auto this = thisproc();
    ASSERT(this->state == RUNNING);
    update_this_state(new_state);
    auto next = pick_next();
    update_this_proc(next);
    ASSERT(next->state == RUNNABLE);
    next->state = RUNNING;
    if (next != this) {
        attach_pgdir(&next->pgdir);
        swtch(next->kcontext, &this->kcontext);
    }
    release_sched_lock();
}

void sched(enum procstate new_state)
{
    if (thisproc()->killed && new_state != ZOMBIE && new_state != DEEPSLEEPING) {
        release_sched_lock();
        return;
    }
    switch_locked(new_state);
}

void sched_sleep_uninterruptible(void)
{
    sched(DEEPSLEEPING);
}

u64 proc_entry(void (*entry)(u64), u64 arg)
{
    release_sched_lock();
    set_return_addr(entry);
    return arg;
}
