// Deterministic cuts around the commit record, using the course's mock disk.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include "assert.hpp"
#include "mock/block_device.hpp"

enum class Cut { before_commit, before_install, before_clear };

template <class F> static void expect_offline(F action)
{
    try {
        action();
    } catch (const Offline &) {
        mock.offline = false;
        mock.on_write = {};
        return;
    }
    throw AssertionFailure("disk did not go offline at the selected write");
}

static void expect_block(usize no, u8 value)
{
    const u8 *p = mock.inspect(no);
    assert_true(std::all_of(p, p + BLOCK_SIZE, [value](u8 v) { return v == value; }));
}

static void run_cut(Cut cut)
{
    initialize(16, 32);
    const usize a = sblock.num_blocks - 2, b = a + 1;
    std::fill_n(mock.inspect(a), BLOCK_SIZE, 0x11);
    std::fill_n(mock.inspect(b), BLOCK_SIZE, 0x22);
    OpContext ctx;
    bcache.begin_op(&ctx);
    for (usize n : {a, b}) {
        auto *blk = bcache.acquire(n);
        std::fill_n(blk->data, BLOCK_SIZE, n == a ? 0xa1 : 0xb2);
        bcache.sync(&ctx, blk);
        bcache.release(blk);
    }

    mock.on_write = [&](usize n, u8 *data) {
        if (n == sblock.log_start) {
            usize length;
            std::memcpy(&length, data, sizeof(length));
            if ((cut == Cut::before_commit && length) || (cut == Cut::before_clear && !length))
                mock.offline = true;
        }
        if (cut == Cut::before_install && n == a)
            mock.offline = true;
    };
    expect_offline([&] { bcache.end_op(&ctx); });
    const bool committed = cut != Cut::before_commit;
    assert_eq(mock.inspect_log_header()->num_blocks, committed ? 2u : 0u);
    expect_block(a, cut == Cut::before_clear ? 0xa1 : 0x11);
    expect_block(b, cut == Cut::before_clear ? 0xb2 : 0x22);

    if (cut == Cut::before_install) {
        // Restart from the same bytes, then lose power in the recovery itself.
        mock.on_write = [&](usize n, u8 *) { if (n == b) mock.offline = true; };
        expect_offline([] { init_bcache(&sblock, &device); });
        expect_block(a, 0xa1);
        expect_block(b, 0x22);
        assert_eq(mock.inspect_log_header()->num_blocks, 2u);
        std::puts("[cut] during replay: first home new, second old, header still 2");
    }
    init_bcache(&sblock, &device);
    expect_block(a, committed ? 0xa1 : 0x11);
    expect_block(b, committed ? 0xb2 : 0x22);
    assert_eq(mock.inspect_log_header()->num_blocks, 0u);
}

int main()
{
    run_cut(Cut::before_commit);
    std::puts("[cut] before commit record: both old, header 0");
    run_cut(Cut::before_install);
    std::puts("[cut] restarted replay: both new, header 0");
    run_cut(Cut::before_clear);
    std::puts("[cut] before header clear: both new after replay, header 0");
    std::puts("recovery_cut_test PASS");
}
