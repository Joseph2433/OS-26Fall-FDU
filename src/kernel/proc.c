#include <kernel/proc.h>
#include <kernel/mem.h>
#include <kernel/sched.h>
#include <aarch64/mmu.h>
#include <common/list.h>
#include <common/string.h>
#include <kernel/printk.h>

Proc root_proc;

void kernel_entry();
u64 proc_entry(void (*entry)(u64), u64 arg);

// Nested locking order: tree_lock -> semaphore lock -> sched_lock.
// pid_lock is independent of scheduling and is never held across a switch.
static SpinLock tree_lock, pid_lock;
#define PID_LIMIT 32768
static u64 pid_map[PID_LIMIT / 64];
static int next_pid = 1;

static int alloc_pid()
{
    acquire_spinlock(&pid_lock);
    for (int n = 1; n < PID_LIMIT; n++) {
        int pid = next_pid;
        next_pid = pid + 1 == PID_LIMIT ? 1 : pid + 1;
        u64 mask = BIT(pid % 64);
        if (!(pid_map[pid / 64] & mask)) {
            pid_map[pid / 64] |= mask;
            release_spinlock(&pid_lock);
            return pid;
        }
    }
    release_spinlock(&pid_lock);
    PANIC();
}

static void free_pid(int pid)
{
    acquire_spinlock(&pid_lock);
    ASSERT(pid > 0 && pid < PID_LIMIT);
    ASSERT(pid_map[pid / 64] & BIT(pid % 64));
    pid_map[pid / 64] &= ~BIT(pid % 64);
    release_spinlock(&pid_lock);
}

// Called after the memory allocator and scheduler have been initialized.
void init_kproc()
{
    init_spinlock(&tree_lock);
    init_spinlock(&pid_lock);
    init_proc(&root_proc);
    root_proc.parent = &root_proc;
    start_proc(&root_proc, kernel_entry, 123456);
}

void init_proc(Proc *p)
{
    ASSERT(p != NULL);
    memset(p, 0, sizeof(*p));
    p->pid = alloc_pid();
    p->state = UNUSED;
    init_sem(&p->childexit, 0);
    init_list_node(&p->children);
    init_list_node(&p->ptnode);
    init_schinfo(&p->schinfo);
    init_pgdir(&p->pgdir);
    p->kstack = kalloc_page();
    ASSERT(p->kstack != NULL);
    // Both frames have sizes divisible by 16, preserving the AArch64 SP ABI.
    p->ucontext = (UserContext *)((u8 *)p->kstack + PAGE_SIZE) - 1;
    p->kcontext = (KernelContext *)p->ucontext - 1;
    memset(p->ucontext, 0, sizeof(*p->ucontext));
    memset(p->kcontext, 0, sizeof(*p->kcontext));
}

Proc *create_proc()
{
    Proc *p = kalloc(sizeof(Proc));
    init_proc(p);
    return p;
}

void set_parent_to_this(Proc *proc)
{
    acquire_spinlock(&tree_lock);
    ASSERT(proc->parent == NULL);
    proc->parent = thisproc();
    ASSERT(!proc->parent->idle);
    _insert_into_list(&proc->parent->children, &proc->ptnode);
    release_spinlock(&tree_lock);
}

int start_proc(Proc *p, void (*entry)(u64), u64 arg)
{
    acquire_spinlock(&tree_lock);
    ASSERT(p->state == UNUSED && entry != NULL);
    if (p->parent == NULL) {
        p->parent = &root_proc;
        _insert_into_list(&root_proc.children, &p->ptnode);
    }
    p->kcontext->x0 = (u64)entry;
    p->kcontext->x1 = arg;
    p->kcontext->x30 = (u64)proc_entry;
    int pid = p->pid;
    release_spinlock(&tree_lock);
    activate_proc(p);
    // The parent may already have reaped p on another CPU after activation.
    return pid;
}

int wait(int *exitcode)
{
    Proc *p = thisproc();
    acquire_spinlock(&tree_lock);
    if (_empty_list(&p->children)) {
        release_spinlock(&tree_lock);
        return -1;
    }
    release_spinlock(&tree_lock);

    while (!wait_sem(&p->childexit)) {
        if (p->killed)
            return -1; // Let an interrupted wait return to the trap exit.
    }
    acquire_spinlock(&tree_lock);
    for (ListNode *node = p->children.next; node != &p->children; node = node->next) {
        Proc *child = container_of(node, Proc, ptnode);
        // Taking sched_lock also waits for the exiting CPU to switch stacks.
        if (!is_zombie(child))
            continue;
        int pid = child->pid;
        if (exitcode != NULL)
            *exitcode = child->exitcode;
        _detach_from_list(&child->ptnode);
        release_spinlock(&tree_lock);
        kfree_page(child->kstack);
        free_pid(pid);
        kfree(child);
        return pid;
    }
    PANIC(); // Each childexit token must correspond to one zombie child.
}

NO_RETURN void exit(int code)
{
    Proc *p = thisproc();
    ASSERT(p != &root_proc && !p->idle);
    free_pgdir(&p->pgdir);
    acquire_spinlock(&tree_lock);
    p->exitcode = code;
    while (!_empty_list(&p->children)) {
        Proc *child = container_of(p->children.next, Proc, ptnode);
        _detach_from_list(&child->ptnode);
        child->parent = &root_proc;
        _insert_into_list(&root_proc.children, &child->ptnode);
        if (is_zombie(child))
            post_sem(&root_proc.childexit);
    }
    // Publish the notification under tree_lock before taking sched_lock:
    // post_sem itself acquires sched_lock when it wakes the parent.
    post_sem(&p->parent->childexit);
    acquire_sched_lock();
    release_spinlock(&tree_lock);
    // The scheduler lock remains held until execution is on another stack.
    // wait() owns reclamation of this process, its PID and its kernel stack.
    sched(ZOMBIE);
    PANIC();
}

// Walk the tree using its parent links, without consuming kernel stack per child.
static Proc *find_pid_locked(int pid)
{
    Proc *p = &root_proc;
    for (;;) {
        if (p->pid == pid)
            return p;
        if (!_empty_list(&p->children)) {
            p = container_of(p->children.next, Proc, ptnode);
            continue;
        }
        while (p != &root_proc && p->ptnode.next == &p->parent->children)
            p = p->parent;
        if (p == &root_proc)
            return NULL;
        p = container_of(p->ptnode.next, Proc, ptnode);
    }
}

int kill(int pid)
{
    acquire_spinlock(&tree_lock);
    Proc *p = find_pid_locked(pid);
    if (!p || is_unused(p)) {
        release_spinlock(&tree_lock);
        return -1;
    }
    // Keep the tree lock through the wakeup so wait() cannot reclaim p.
    p->killed = true;
    activate_proc(p);
    release_spinlock(&tree_lock);
    return 0;
}
