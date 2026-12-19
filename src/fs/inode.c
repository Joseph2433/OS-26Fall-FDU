#include <common/string.h>
#include <fs/inode.h>
#include <kernel/mem.h>
#include <kernel/printk.h>

_Static_assert(sizeof(InodeEntry) == 64, "InodeEntry occupies 64 bytes");
_Static_assert(sizeof(IndirectBlock) == BLOCK_SIZE, "IndirectBlock occupies one sector");
_Static_assert(sizeof(DirEntry) == 16, "DirEntry occupies 16 bytes");

/**
    @brief the private reference to the super block.

    @note we need these two variables because we allow the caller to
            specify the block cache and super block to use.
            Correspondingly, you should NEVER use global instance of
            them.

    @see init_inodes
 */
static const SuperBlock* sblock;

/**
    @brief the reference to the underlying block cache.
 */
static const BlockCache* cache;

/**
    @brief global lock for inode layer.

    Use it to protect anything you need.

    e.g. the list of allocated blocks, ref counts, etc.
 */
static SpinLock lock;

/**
    @brief the list of all allocated in-memory inodes.

    We use a linked list to manage all allocated inodes.

    You can implement your own data structure if you want better performance.

    @see Inode
 */
static ListNode head;

// return which block `inode_no` lives on.
static INLINE usize to_block_no(usize inode_no) {
    return sblock->inode_start + (inode_no / (INODE_PER_BLOCK));
}

// return the pointer to on-disk inode.
static INLINE InodeEntry* get_entry(Block* block, usize inode_no) {
    return ((InodeEntry*)block->data) + (inode_no % INODE_PER_BLOCK);
}

// return address array in indirect block.
static INLINE u32* get_addrs(Block* block) {
    return ((IndirectBlock*)block->data)->addrs;
}

// look up an active in-memory inode by number; caller holds `lock`.
static Inode* find_inode(usize inode_no) {
    for (ListNode* n = head.next; n != &head; n = n->next) {
        Inode* inode = container_of(n, Inode, node);
        if (inode->inode_no == inode_no)
            return inode;
    }
    return NULL;
}

static void inode_sync(OpContext* ctx, Inode* inode, bool do_write);

// initialize inode tree.
void init_inodes(const SuperBlock* _sblock, const BlockCache* _cache) {
    init_spinlock(&lock);
    init_list_node(&head);
    sblock = _sblock;
    cache = _cache;

    if (ROOT_INODE_NO < sblock->num_inodes)
        inodes.root = inodes.get(ROOT_INODE_NO);
    else
        printk("(warn) init_inodes: no root inode.\n");
}

// initialize in-memory inode.
static void init_inode(Inode* inode) {
    init_sleeplock(&inode->lock);
    init_rc(&inode->rc);
    init_list_node(&inode->node);
    inode->inode_no = 0;
    inode->valid = false;
}

// see `inode.h`.
static usize inode_alloc(OpContext* ctx, InodeType type) {
    ASSERT(type != INODE_INVALID);

    for (usize ino = 1; ino < sblock->num_inodes;) {
        usize bno = to_block_no(ino);
        Block* block = cache->acquire(bno);
        usize limit = MIN((usize)sblock->num_inodes,
                          (ino / INODE_PER_BLOCK + 1) * INODE_PER_BLOCK);
        for (; ino < limit; ino++) {
            InodeEntry* entry = get_entry(block, ino);
            if (entry->type == INODE_INVALID) {
                memset(entry, 0, sizeof(InodeEntry));
                entry->type = type;
                cache->sync(ctx, block);
                cache->release(block);
                return ino;
            }
        }
        cache->release(block);
    }

    PANIC();
}

// see `inode.h`.
static void inode_lock(Inode* inode) {
    ASSERT(inode != NULL);
    ASSERT(inode->rc.count > 0);
    unalertable_acquire_sleeplock(&inode->lock);
    inode_sync(NULL, inode, false);
}

// see `inode.h`.
static void inode_unlock(Inode* inode) {
    ASSERT(inode != NULL);
    ASSERT(inode->rc.count > 0);
    release_sleeplock(&inode->lock);
}

// see `inode.h`.
static void inode_sync(OpContext* ctx, Inode* inode, bool do_write) {
    ASSERT(inode != NULL);
    if (do_write) {
        if (!inode->valid)
            PANIC();
        Block* block = cache->acquire(to_block_no(inode->inode_no));
        *get_entry(block, inode->inode_no) = inode->entry;
        cache->sync(ctx, block);
        cache->release(block);
    } else if (!inode->valid) {
        Block* block = cache->acquire(to_block_no(inode->inode_no));
        inode->entry = *get_entry(block, inode->inode_no);
        inode->valid = true;
        cache->release(block);
    }
}

// see `inode.h`.
static Inode* inode_get(usize inode_no) {
    ASSERT(inode_no > 0);
    ASSERT(inode_no < sblock->num_inodes);

    acquire_spinlock(&lock);
    Inode* inode = find_inode(inode_no);
    if (inode != NULL) {
        increment_rc(&inode->rc);
        release_spinlock(&lock);
        return inode;
    }
    release_spinlock(&lock);

    Inode* allocated = kalloc(sizeof(Inode));
    ASSERT(allocated != NULL);
    init_inode(allocated);
    allocated->inode_no = inode_no;

    acquire_spinlock(&lock);
    inode = find_inode(inode_no);
    if (inode != NULL) {
        increment_rc(&inode->rc);
        release_spinlock(&lock);
        kfree(allocated);
        return inode;
    }
    increment_rc(&allocated->rc);
    _insert_into_list(&head, &allocated->node);
    release_spinlock(&lock);
    return allocated;
}

// see `inode.h`.
static void inode_clear(OpContext* ctx, Inode* inode) {
    ASSERT(inode != NULL && inode->valid);
    InodeEntry* entry = &inode->entry;

    for (usize i = 0; i < INODE_NUM_DIRECT; i++) {
        if (entry->addrs[i] != 0) {
            cache->free(ctx, entry->addrs[i]);
            entry->addrs[i] = 0;
        }
    }

    if (entry->indirect != 0) {
        Block* iblock = cache->acquire(entry->indirect);
        u32* addrs = get_addrs(iblock);
        for (usize i = 0; i < INODE_NUM_INDIRECT; i++) {
            if (addrs[i] != 0)
                cache->free(ctx, addrs[i]);
        }
        cache->release(iblock);
        cache->free(ctx, entry->indirect);
        entry->indirect = 0;
    }

    entry->num_bytes = 0;
    inode_sync(ctx, inode, true);
}

// see `inode.h`.
static Inode* inode_share(Inode* inode) {
    ASSERT(inode != NULL);
    acquire_spinlock(&lock);
    ASSERT(inode->rc.count > 0);
    increment_rc(&inode->rc);
    release_spinlock(&lock);
    return inode;
}

// see `inode.h`.
static void inode_put(OpContext* ctx, Inode* inode) {
    ASSERT(inode != NULL);

    acquire_spinlock(&lock);
    ASSERT(inode->rc.count > 0);
    if (inode->rc.count > 1) {
        decrement_rc(&inode->rc);
        release_spinlock(&lock);
        return;
    }
    release_spinlock(&lock);

    unalertable_acquire_sleeplock(&inode->lock);
    inode_sync(ctx, inode, false);

    acquire_spinlock(&lock);
    if (inode->rc.count > 1) {
        decrement_rc(&inode->rc);
        release_spinlock(&lock);
        release_sleeplock(&inode->lock);
        return;
    }
    ASSERT(inode->rc.count == 1);
    ASSERT(decrement_rc(&inode->rc));
    _detach_from_list(&inode->node);
    release_spinlock(&lock);

    if (inode->entry.num_links == 0) {
        inode_clear(ctx, inode);
        memset(&inode->entry, 0, sizeof(InodeEntry));
        inode->entry.type = INODE_INVALID;
        inode_sync(ctx, inode, true);
    }

    release_sleeplock(&inode->lock);
    kfree(inode);
}

/**
    @brief get which block is the offset of the inode in.

    e.g. `inode_map(ctx, my_inode, 1234, &modified)` will return the block_no
    of the block that contains the 1234th byte of the file
    represented by `my_inode`.

    If a block has not been allocated for that byte, `inode_map` will
    allocate a new block and update `my_inode`, at which time, `modified`
    will be set to true.

    HOWEVER, if `ctx == NULL`, `inode_map` will NOT try to allocate any new block,
    and when it finds that the block has not been allocated, it will return 0.
    
    @param[out] modified true if some new block is allocated and `inode`
    has been changed.

    @return usize the block number of that block, or 0 if `ctx == NULL` and
    the required block has not been allocated.

    @note the caller must hold the lock of `inode`.
 */
static usize inode_map(OpContext* ctx,
                       Inode* inode,
                       usize offset,
                       bool* modified) {
    ASSERT(inode != NULL && inode->valid);
    ASSERT(offset < INODE_MAX_BYTES);
    if (modified != NULL)
        *modified = false;

    InodeEntry* entry = &inode->entry;
    usize idx = offset / BLOCK_SIZE;
    if (idx < INODE_NUM_DIRECT) {
        if (entry->addrs[idx] == 0) {
            if (ctx == NULL)
                return 0;
            entry->addrs[idx] = (u32)cache->alloc(ctx);
            if (modified != NULL)
                *modified = true;
        }
        return entry->addrs[idx];
    }

    idx -= INODE_NUM_DIRECT;
    ASSERT(idx < INODE_NUM_INDIRECT);
    if (entry->indirect == 0) {
        if (ctx == NULL)
            return 0;
        entry->indirect = (u32)cache->alloc(ctx);
        if (modified != NULL)
            *modified = true;
    }

    Block* iblock = cache->acquire(entry->indirect);
    u32* addrs = get_addrs(iblock);
    u32 addr = addrs[idx];
    if (addr == 0 && ctx != NULL) {
        addr = (u32)cache->alloc(ctx);
        addrs[idx] = addr;
        cache->sync(ctx, iblock);
    }
    cache->release(iblock);
    return addr;
}

// see `inode.h`.
static usize inode_read(Inode* inode, u8* dest, usize offset, usize count) {
    ASSERT(inode != NULL && inode->valid);
    InodeEntry* entry = &inode->entry;
    ASSERT(offset <= entry->num_bytes);
    if (count > entry->num_bytes - offset)
        count = entry->num_bytes - offset;
    usize end = offset + count;
    ASSERT(offset <= entry->num_bytes);
    ASSERT(end <= entry->num_bytes);
    ASSERT(offset <= end);

    for (usize cur = offset; cur < end;) {
        usize off = cur % BLOCK_SIZE;
        usize step = MIN(end - cur, (usize)BLOCK_SIZE - off);
        bool modified = false;
        usize bno = inode_map(NULL, inode, cur, &modified);
        ASSERT(!modified);
        if (bno == 0) {
            memset(dest + (cur - offset), 0, step);
        } else {
            Block* block = cache->acquire(bno);
            memcpy(dest + (cur - offset), block->data + off, step);
            cache->release(block);
        }
        cur += step;
    }
    return count;
}

// see `inode.h`.
static usize inode_write(OpContext* ctx,
                         Inode* inode,
                         u8* src,
                         usize offset,
                         usize count) {
    ASSERT(inode != NULL && inode->valid);
    InodeEntry* entry = &inode->entry;
    ASSERT(offset <= entry->num_bytes);
    ASSERT(count <= INODE_MAX_BYTES - offset);
    usize end = offset + count;
    ASSERT(offset <= entry->num_bytes);
    ASSERT(end <= INODE_MAX_BYTES);
    ASSERT(offset <= end);

    if (count == 0)
        return 0;

    bool inode_modified = false;
    for (usize cur = offset; cur < end;) {
        usize off = cur % BLOCK_SIZE;
        usize step = MIN(end - cur, (usize)BLOCK_SIZE - off);
        bool modified = false;
        usize bno = inode_map(ctx, inode, cur, &modified);
        ASSERT(bno != 0);
        inode_modified |= modified;

        Block* block = cache->acquire(bno);
        memcpy(block->data + off, src + (cur - offset), step);
        cache->sync(ctx, block);
        cache->release(block);
        cur += step;
    }

    if (end > entry->num_bytes) {
        entry->num_bytes = (u32)end;
        inode_modified = true;
    }
    if (inode_modified)
        inode_sync(ctx, inode, true);

    return count;
}

// see `inode.h`.
static usize inode_lookup(Inode* inode, const char* name, usize* index) {
    ASSERT(inode != NULL && inode->valid && name != NULL);
    InodeEntry* entry = &inode->entry;
    ASSERT(entry->type == INODE_DIRECTORY);
    ASSERT(entry->num_bytes % sizeof(DirEntry) == 0);

    usize total = entry->num_bytes / sizeof(DirEntry);
    for (usize i = 0; i < total; i++) {
        DirEntry de;
        usize n = inode_read(inode, (u8*)&de, i * sizeof(DirEntry), sizeof(DirEntry));
        ASSERT(n == sizeof(DirEntry));
        if (de.inode_no != 0 && strncmp(de.name, name, FILE_NAME_MAX_LENGTH) == 0) {
            if (index != NULL)
                *index = i;
            return de.inode_no;
        }
    }
    return 0;
}

// see `inode.h`.
static usize inode_insert(OpContext* ctx,
                          Inode* inode,
                          const char* name,
                          usize inode_no) {
    ASSERT(inode != NULL && inode->valid && name != NULL);
    InodeEntry* entry = &inode->entry;
    ASSERT(entry->type == INODE_DIRECTORY);
    ASSERT(entry->num_bytes % sizeof(DirEntry) == 0);
    ASSERT(inode_no > 0 && inode_no < sblock->num_inodes && inode_no <= 0xffff);

    usize total = entry->num_bytes / sizeof(DirEntry);
    usize free_idx = total;
    for (usize i = 0; i < total; i++) {
        DirEntry de;
        usize n = inode_read(inode, (u8*)&de, i * sizeof(DirEntry), sizeof(DirEntry));
        ASSERT(n == sizeof(DirEntry));
        if (de.inode_no == 0) {
            if (free_idx == total)
                free_idx = i;
        } else if (strncmp(de.name, name, FILE_NAME_MAX_LENGTH) == 0) {
            return (usize)-1;
        }
    }

    DirEntry de;
    memset(&de, 0, sizeof(de));
    de.inode_no = (u16)inode_no;
    for (usize i = 0; i < FILE_NAME_MAX_LENGTH && name[i] != '\0'; i++)
        de.name[i] = name[i];

    usize n = inode_write(ctx, inode, (u8*)&de,
                          free_idx * sizeof(DirEntry), sizeof(DirEntry));
    ASSERT(n == sizeof(DirEntry));
    return free_idx;
}

// see `inode.h`.
static void inode_remove(OpContext* ctx, Inode* inode, usize index) {
    ASSERT(inode != NULL && inode->valid);
    InodeEntry* entry = &inode->entry;
    ASSERT(entry->type == INODE_DIRECTORY);
    ASSERT(entry->num_bytes % sizeof(DirEntry) == 0);

    usize total = entry->num_bytes / sizeof(DirEntry);
    if (index >= total)
        return;

    usize offset = index * sizeof(DirEntry);
    DirEntry de;
    usize n = inode_read(inode, (u8*)&de, offset, sizeof(DirEntry));
    ASSERT(n == sizeof(DirEntry));
    if (de.inode_no == 0)
        return;

    memset(&de, 0, sizeof(de));
    n = inode_write(ctx, inode, (u8*)&de, offset, sizeof(DirEntry));
    ASSERT(n == sizeof(DirEntry));
}

InodeTree inodes = {
    .alloc = inode_alloc,
    .lock = inode_lock,
    .unlock = inode_unlock,
    .sync = inode_sync,
    .get = inode_get,
    .clear = inode_clear,
    .share = inode_share,
    .put = inode_put,
    .read = inode_read,
    .write = inode_write,
    .lookup = inode_lookup,
    .insert = inode_insert,
    .remove = inode_remove,
};
