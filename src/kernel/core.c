#include <aarch64/intrinsic.h>
#include <driver/virtio.h>
#include <kernel/core.h>
#include <kernel/cpu.h>
#include <kernel/printk.h>
#include <kernel/sched.h>
#include <test/test.h>

volatile bool panic_flag;
struct partition root_partition;

static u32 read_le32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

NO_RETURN void idle_entry()
{
    set_cpu_on();
    while (1) {
        yield();
        if (panic_flag)
            break;
        arch_with_trap
        {
            arch_wfi();
        }
    }
    set_cpu_off();
    arch_stop_cpu();
}

NO_RETURN void kernel_entry()
{
    printk("Hello world! (Core %lld)\n", cpuid());
    proc_test();
    vm_test();
    user_proc_test();
    wait_state_test();
    io_test();

    Buf mbr = { .block_no = 0, .flags = 0 };
    ASSERT(virtio_blk_rw(&mbr) == 0);
    if (mbr.data[510] != 0x55 || mbr.data[511] != 0xaa) {
        printk("[MBR] invalid signature: %x %x\n", (u32)mbr.data[510], (u32)mbr.data[511]);
        PANIC();
    }

    const u8 *entry = mbr.data + 0x1ce; // Second 16-byte MBR partition entry.
    root_partition.first_lba = read_le32(entry + 8);
    root_partition.sector_count = read_le32(entry + 12);
    printk("[MBR] signature=%x %x; partition 2: first_lba=%u sectors=%u\n",
           (u32)mbr.data[510], (u32)mbr.data[511],
           root_partition.first_lba, root_partition.sector_count);

    while (1)
        yield();
}

NO_INLINE NO_RETURN void _panic(const char *file, int line)
{
    printk("=====%s:%d PANIC%lld!=====\n", file, line, cpuid());
    panic_flag = true;
    set_cpu_off();
    for (int i = 0; i < NCPU; i++) {
        if (cpus[i].online)
            i--;
    }
    printk("Kernel PANIC invoked at %s:%d. Stopped.\n", file, line);
    arch_stop_cpu();
}