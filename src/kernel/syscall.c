#include <kernel/syscall.h>
#include <test/test.h>

typedef u64 (*Syscall)(u64, u64, u64, u64, u64, u64);

// The syscall ABI supplies six arguments; myreport consumes only the first.
static u64 report_entry(u64 id, u64, u64, u64, u64, u64)
{
    return syscall_myreport(id);
}

Syscall syscall_table[NR_SYSCALL] = {
    [SYS_myreport] = report_entry,
};

void syscall_entry(UserContext *context)
{
    u64 *x = context->x;
    u64 id = x[8];
    if (id >= NR_SYSCALL || !syscall_table[id])
        PANIC();
    x[0] = syscall_table[id](x[0], x[1], x[2], x[3], x[4], x[5]);
}
