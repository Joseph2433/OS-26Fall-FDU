#include <common/sem.h>
#include <kernel/printk.h>
#include <kernel/sched.h>
#include <test/test.h>

static Semaphore alertable_gate, completion;

static void waiter(u64 unused)
{
    (void)unused;
    ASSERT(!wait_sem(&alertable_gate));
    ASSERT(thisproc()->killed);
    // Even with a pending kill we must sleep until a completion post arrives.
    unalertable_wait_sem(&completion);
    exit(0);
}

static void await_state(Proc *p, enum procstate state)
{
    for (;;) {
        acquire_sched_lock();
        bool ready = p->state == state;
        release_sched_lock();
        if (ready)
            return;
        yield();
    }
}

void wait_state_test(void)
{
    init_sem(&alertable_gate, 0);
    init_sem(&completion, 0);
    Proc *p = create_proc();
    int pid = start_proc(p, waiter, 0);
    await_state(p, SLEEPING);
    ASSERT(kill(pid) == 0);
    await_state(p, DEEPSLEEPING);
    ASSERT(kill(pid) == 0);
    ASSERT(!alert_proc(p));
    acquire_sched_lock();
    ASSERT(p->killed && p->state == DEEPSLEEPING);
    release_sched_lock();
    printk("[wait] ordinary wait interrupted; alert left DEEPSLEEPING intact\n");
    post_sem(&completion);
    int code;
    ASSERT(wait(&code) == pid && code == 0);
    printk("wait_state_test PASS: normal post woke the child\n");
}
