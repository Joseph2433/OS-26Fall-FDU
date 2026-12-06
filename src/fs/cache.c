#include <common/string.h>
#include <fs/cache.h>
#include <kernel/mem.h>

static const SuperBlock *sblock;
static const BlockDevice *device;
static SpinLock lock;             // Cache membership, references and journal accounting.
static ListNode head;             // MRU at the front.
static usize cached;

static LogHeader header, empty_header;
_Static_assert(sizeof(LogHeader) == BLOCK_SIZE, "log header occupies one sector");
_Static_assert(LOG_MAX_SIZE <= 64, "OpContext.touched indexes journal slots");

static struct {
    usize capacity, quota;        // Payload slots; maximum reservation for one operation.
    usize active, reserved;
    usize issued, durable;        // Highest operation ID admitted / fully checkpointed.
    bool committing;
    Semaphore room, completed;
} journal;

static void device_read(Block *b) { device->read(b->block_no, b->data); }
static void device_write(Block *b) { device->write(b->block_no, b->data); }

// Both lookups require lock. A reference protects a caller even before it
// acquires the block's sleep lock.
static Block *find_block(usize no)
{
    for (ListNode *n = head.next; n != &head; n = n->next) {
        Block *b = container_of(n, Block, node);
        if (b->block_no == no)
            return b;
    }
    return NULL;
}

static Block *victim(void)
{
    for (ListNode *n = head.prev; n != &head; n = n->prev) {
        Block *b = container_of(n, Block, node);
        if (!b->refs && !b->pinned)
            return b;
    }
    return NULL;
}

static void trim_idle(void)
{
    while (cached > EVICTION_THRESHOLD) {
        Block *b = victim();
        if (!b)
            break;
        _detach_from_list(&b->node);
        cached--;
        kfree(b);
    }
}

static usize get_num_cached_blocks(void)
{
    acquire_spinlock(&lock);
    usize n = cached;
    release_spinlock(&lock);
    return n;
}

static Block *cache_acquire(usize no)
{
    ASSERT(no < sblock->num_blocks);
    acquire_spinlock(&lock);
    Block *b = find_block(no);
    if (!b) {
        b = cached >= EVICTION_THRESHOLD ? victim() : NULL;
        if (!b) {
            b = kalloc(sizeof(*b));
            ASSERT(b != NULL);
            init_list_node(&b->node);
            init_sleeplock(&b->lock);
            b->refs = 0;
            b->acquired = b->pinned = false;
            cached++;
        }
        b->block_no = no;
        b->valid = false;
    }
    _detach_from_list(&b->node);
    _insert_into_list(&head, &b->node);
    b->refs++;
    release_spinlock(&lock);

    unalertable_acquire_sleeplock(&b->lock);
    acquire_spinlock(&lock);
    b->acquired = true;
    release_spinlock(&lock);
    if (!b->valid) {
        device_read(b);
        b->valid = true;
    }
    return b;
}

static void cache_release(Block *b)
{
    acquire_spinlock(&lock);
    ASSERT(b->acquired && b->refs);
    b->acquired = false;
    release_sleeplock(&b->lock);
    b->refs--;
    trim_idle();
    release_spinlock(&lock);
}

// Called with lock held. A broadcaster also holds it. Taking the semaphore's
// lock first closes the gap between testing the predicate and joining its queue.
static void wait_for_change(Semaphore *event)
{
    _lock_sem(event);
    release_spinlock(&lock);
    ASSERT(_wait_sem(event, false));
    acquire_spinlock(&lock);
}

// A durable nonempty header is the commit point. Leave it on disk until every
// home block has been installed, so a second crash during replay is harmless.
static void install_log(void)
{
    u8 data[BLOCK_SIZE];
    for (usize i = 0; i < header.num_blocks; i++) {
        device->read(sblock->log_start + 1 + i, data);
        device->write(header.block_no[i], data);
    }
    device->write(sblock->log_start, (u8 *)&empty_header);
}

void init_bcache(const SuperBlock *sb, const BlockDevice *dev)
{
    ASSERT(sb && dev && sb->log_start < sb->num_blocks && sb->num_log_blocks > 0);
    ASSERT(sb->num_log_blocks <= sb->num_blocks - sb->log_start);
    // Initialization is exclusive. Discard a previous boot's in-memory state.
    while (head.next && !_empty_list(&head)) {
        Block *b = container_of(head.next, Block, node);
        _detach_from_list(&b->node);
        kfree(b);
    }
    sblock = sb;
    device = dev;
    init_spinlock(&lock);
    init_list_node(&head);
    cached = 0;
    journal.capacity = MIN((usize)sb->num_log_blocks - 1, LOG_MAX_SIZE);
    journal.quota = MIN(journal.capacity, (usize)OP_MAX_NUM_BLOCKS);
    journal.active = journal.reserved = 0;
    journal.issued = journal.durable = 0;
    journal.committing = false;
    init_sem(&journal.room, 0);
    init_sem(&journal.completed, 0);

    device->read(sb->log_start, (u8 *)&header);
    ASSERT(header.num_blocks <= journal.capacity);
    for (usize i = 0; i < header.num_blocks; i++)
        ASSERT(header.block_no[i] < sb->num_blocks);
    if (header.num_blocks) {
        install_log();
        header.num_blocks = 0;
    }
}

static void cache_begin_op(OpContext *ctx)
{
    ASSERT(ctx);
    acquire_spinlock(&lock);
    while (journal.committing ||
           header.num_blocks + journal.reserved + journal.quota > journal.capacity)
        wait_for_change(&journal.room);
    journal.active++;
    journal.reserved += journal.quota;
    ctx->rm = OP_MAX_NUM_BLOCKS;
    ctx->ts = ++journal.issued;
    ctx->touched = 0;
    release_spinlock(&lock);
}

static void cache_sync(OpContext *ctx, Block *b)
{
    if (!ctx) {
        device_write(b);
        return;
    }
    acquire_spinlock(&lock);
    usize i = 0;
    while (i < header.num_blocks && header.block_no[i] != b->block_no)
        i++;
    bool new_slot = (i == header.num_blocks);
    if (new_slot && i == journal.capacity) {
        release_spinlock(&lock);
        PANIC();
    }
    if (!(ctx->touched & BIT(i))) {
        if (!ctx->rm) {
            release_spinlock(&lock);
            PANIC();
        }
        ctx->touched |= BIT(i);
        ctx->rm--;
        journal.reserved--;
        if (new_slot) {
            header.block_no[header.num_blocks++] = b->block_no;
            b->pinned = true;
        } else {
            // This operation used a credit but shared an existing payload slot.
            post_all_sem(&journal.room);
        }
    }
    release_spinlock(&lock);
}

static void checkpoint(void)
{
    if (!header.num_blocks)
        return;
    for (usize i = 0; i < header.num_blocks; i++) {
        Block *b = cache_acquire(header.block_no[i]); // still pinned
        device->write(sblock->log_start + 1 + i, b->data);
        cache_release(b);
    }
    device->write(sblock->log_start, (u8 *)&header);
    install_log();
}

static void cache_end_op(OpContext *ctx)
{
    ASSERT(ctx);
    acquire_spinlock(&lock);
    ASSERT(journal.active && ctx->ts > journal.durable && ctx->ts <= journal.issued);
    journal.reserved -= journal.quota - (OP_MAX_NUM_BLOCKS - ctx->rm);
    if (--journal.active) {
        post_all_sem(&journal.room);
        while (journal.durable < ctx->ts)
            wait_for_change(&journal.completed);
    } else {
        journal.committing = true;
        release_spinlock(&lock);
        checkpoint();
        acquire_spinlock(&lock);
        for (usize i = 0; i < header.num_blocks; i++)
            find_block(header.block_no[i])->pinned = false;
        header.num_blocks = 0;
        trim_idle();
        journal.durable = journal.issued;
        journal.committing = false;
        post_all_sem(&journal.completed);
        post_all_sem(&journal.room);
    }
    release_spinlock(&lock);
}

static usize cache_alloc(OpContext *ctx)
{
    for (usize base = 0; base < sblock->num_blocks; base += BIT_PER_BLOCK) {
        Block *map = cache_acquire(sblock->bitmap_start + base / BIT_PER_BLOCK);
        usize limit = MIN((usize)BIT_PER_BLOCK, sblock->num_blocks - base);
        for (usize i = 0; i < limit; i++) {
            u8 mask = (u8)(1u << (i % 8));
            if (map->data[i / 8] & mask)
                continue;
            map->data[i / 8] |= mask;
            cache_sync(ctx, map);
            cache_release(map);
            Block *b = cache_acquire(base + i);
            memset(b->data, 0, BLOCK_SIZE);
            cache_sync(ctx, b);
            cache_release(b);
            return base + i;
        }
        cache_release(map);
    }
    PANIC(); // All valid bits were set.
}

static void cache_free(OpContext *ctx, usize no)
{
    if (no >= sblock->num_blocks)
        return;
    Block *map = cache_acquire(sblock->bitmap_start + no / BIT_PER_BLOCK);
    usize i = no % BIT_PER_BLOCK;
    u8 mask = (u8)(1u << (i % 8));
    if (map->data[i / 8] & mask) {
        map->data[i / 8] &= (u8)~mask;
        cache_sync(ctx, map);
    }
    cache_release(map);
}

BlockCache bcache = {
    .get_num_cached_blocks = get_num_cached_blocks,
    .acquire = cache_acquire,
    .release = cache_release,
    .begin_op = cache_begin_op,
    .sync = cache_sync,
    .end_op = cache_end_op,
    .alloc = cache_alloc,
    .free = cache_free,
};
