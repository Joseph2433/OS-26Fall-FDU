#include <kernel/pt.h>
#include <kernel/mem.h>
#include <common/string.h>
#include <aarch64/intrinsic.h>

static PTEntriesPtr new_table(void)
{
    PTEntriesPtr table = kalloc_page();
    if (table)
        memset(table, 0, PAGE_SIZE);
    return table;
}

PTEntriesPtr get_pte(struct pgdir *pgdir, u64 va, bool alloc)
{
    if (!pgdir->pt) {
        if (!alloc || !(pgdir->pt = new_table()))
            return NULL;
    }

    const u64 index[] = { VA_PART0(va), VA_PART1(va), VA_PART2(va) };
    PTEntriesPtr table = pgdir->pt;
    for (int level = 0; level < 3; level++) {
        PTEntry *entry = &table[index[level]];
        if (!(*entry & PTE_VALID)) {
            if (!alloc || !(table = new_table()))
                return NULL;
            *entry = K2P(table) | PTE_TABLE;
        } else {
            if ((*entry & PTE_TABLE) != PTE_TABLE)
                return NULL; // A block mapping is not a child table.
            table = (PTEntriesPtr)P2K(PTE_ADDRESS(*entry));
        }
    }
    return &table[VA_PART3(va)];
}

void init_pgdir(struct pgdir *pgdir)
{
    pgdir->pt = NULL;
}

static void free_table(PTEntriesPtr table, int level)
{
    // L3 entries describe data or code pages owned by the caller.
    if (level < 3) {
        for (int i = 0; i < N_PTE_PER_TABLE; i++) {
            PTEntry entry = table[i];
            if ((entry & PTE_TABLE) == PTE_TABLE)
                free_table((PTEntriesPtr)P2K(PTE_ADDRESS(entry)), level + 1);
        }
    }
    kfree_page(table);
}

void free_pgdir(struct pgdir *pgdir)
{
    PTEntriesPtr root = pgdir->pt;
    if (!root)
        return;
    pgdir->pt = NULL;
    if (arch_get_ttbr0() == K2P(root))
        attach_pgdir(pgdir);
    free_table(root, 0);
}

void attach_pgdir(struct pgdir *pgdir)
{
    extern PTEntries invalid_pt;
    if (pgdir->pt)
        arch_set_ttbr0(K2P(pgdir->pt));
    else
        arch_set_ttbr0(K2P(&invalid_pt));
}
