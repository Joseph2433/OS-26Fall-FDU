#pragma once
#include <common/defines.h>

NO_RETURN void idle_entry();

struct partition {
    u32 first_lba;
    u32 sector_count;
};

// Partition 2, in absolute 512-byte sectors; populated by kernel_entry.
extern struct partition root_partition;
