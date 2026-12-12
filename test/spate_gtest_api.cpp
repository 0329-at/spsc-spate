// spsc::spate 的 GoogleTest API 正确性测试。
//
// 组织方式：按公开 API 分组（Capacity / Visibility / Bounds / Wrap / Bulk /
// ZeroCopy / Lifetime / Close / Observer / Randomized / Threaded），每组内分
// 正常路径与边界两类用例。
//
// 四类关键不变量各有独立断言（对应 GenMC 验证过的性质）：
//   I1  flush 之前数据对消费者不可见（push/write/reserve+commit 之后 prefetch()==0）
//   I2  prefetch 打开的是快照窗口，生产者继续 flush 不会让本次窗口变大
//   I3  release 之后生产者才可复用槽位（prefetch 与 pop 本身不归还空间）
//   I4  未 flush 的数据在任何时刻都读不到（含已有窗口打开时的追加写入）
#include <gtest/gtest.h>

#include "spsc/spate.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

// ======================= 编译期能力探测 =======================
// reserve/commit 与 peek/advance 带 requires 约束，只对 trivially copyable 的 T 可用。
template <class Q>
concept HasReserve = requires(Q& q, std::size_t n) { q.reserve(n, n); };

template <class Q>
concept HasPeek = requires(Q& q, std::size_t n) { q.peek(n); };

// ======================= 生命周期探针类型 =======================
// 带 std::string 成员（非平凡），统计构造/析构次数，并能发现重复析构。
struct Tracked {
    static inline long live = 0;
    static inline long constructed = 0;
    static inline long destroyed = 0;
    static inline long double_destroy = 0;

    std::string s;

    static void reset() noexcept {
        live = constructed = destroyed = double_destroy = 0;
    }

    Tracked() : s() { born(); }
    explicit Tracked(std::string v) : s(std::move(v)) { born(); }
    Tracked(const Tracked& o) : s(o.s) { born(); }
    Tracked(Tracked&& o) noexcept : s(std::move(o.s)) { born(); }
    Tracked& operator=(const Tracked& o) = default;
    Tracked& operator=(Tracked&& o) noexcept = default;
    ~Tracked() { die(); }

private:
    void born() noexcept {
        ++live;
        ++constructed;
        alive_ = true;
    }
    void die() noexcept {
        if (alive_) {
            alive_ = false;
            --live;
            ++destroyed;
        } else {
            ++double_destroy;
        }
    }
    bool alive_ = false;
};

static_assert(std::is_nothrow_destructible_v<Tracked>);
static_assert(std::is_nothrow_move_constructible_v<Tracked>);
static_assert(!std::is_trivially_copyable_v<Tracked>);

// ======================= 精确游标模型（随机化差分用） =======================
// 逐位复刻实现里的 pcursor/plimit/tail/head/ccursor/cwindow 语义，
// 这样连「生产者窗口陈旧」这类细节也能对齐。
struct RingModel {
    std::size_t cap;
    std::size_t mask;

    std::deque<int> ring;   // 已构造且未被消费的元素（FIFO 顺序）
    std::size_t pcursor = 0;
    std::size_t plimit = 0;
    std::size_t published = 0;  // tail_
    std::size_t released = 0;   // head_
    std::size_t popped = 0;     // 已被消费者取走（销毁）的元素数
    std::size_t ccursor = 0;
    std::size_t cwindow = 0;

    explicit RingModel(std::size_t c) : cap(c), mask(c - 1) {}

    bool refill() {
        if (pcursor - released >= cap) return false;
        plimit = released + cap;
        return pcursor != plimit;
    }

    bool offer(int v) {
        if (pcursor == plimit && !refill()) return false;
        ring.push_back(v);
        ++pcursor;
        return true;
    }

    std::size_t write_n(std::size_t n) {
        if (n == 0) return 0;
        if (n <= plimit - pcursor) {
            pcursor += n;
            return n;
        }
        std::size_t done = 0;
        while (done < n) {
            if (pcursor == plimit && !refill()) break;
            const std::size_t room = plimit - pcursor;
            const std::size_t k = std::min(n - done, room);
            pcursor += k;
            done += k;
        }
        return done;
    }

    std::size_t reserve_n(std::size_t n) {
        if (pcursor == plimit && !refill()) return 0;
        std::size_t room = plimit - pcursor;
        if (n > room) n = room;
        const std::size_t idx = pcursor & mask;
        const std::size_t contig = cap - idx;
        if (n > contig) n = contig;
        return n;
    }

    std::size_t peek_n() {
        if (ccursor == cwindow) {
            cwindow = published;
            if (ccursor == cwindow) return 0;
        }
        std::size_t avail = cwindow - ccursor;
        const std::size_t idx = ccursor & mask;
        const std::size_t contig = cap - idx;
        if (avail > contig) avail = contig;
        return avail;
    }

    void take(std::size_t k) {
        for (std::size_t i = 0; i < k; ++i) ring.pop_front();
        ccursor += k;
        popped += k;
    }
};

} // namespace

// ==========================================================================
// Capacity：构造与容量准入
// ==========================================================================

TEST(Capacity, AcceptsPowersOfTwoAndReportsThem) {
    EXPECT_EQ((spsc::spate<int, 2>().capacity()), 2u);
    EXPECT_EQ((spsc::spate<int, 4>().capacity()), 4u);
    EXPECT_EQ((spsc::spate<int, 1024>().capacity()), 1024u);
    EXPECT_EQ((spsc::spate<int, 4096>().capacity()), 4096u);
}

TEST(Capacity, RoundUpHelperIsConstexprAndMin2) {
    static_assert(spsc::spate_round_up(0) == 2);
    static_assert(spsc::spate_round_up(1) == 2);
    static_assert(spsc::spate_round_up(2) == 2);
    static_assert(spsc::spate_round_up(3) == 4);
    static_assert(spsc::spate_round_up(1000) == 1024);
    static_assert(spsc::spate_round_up(4096) == 4096);
    static_assert(spsc::spate_round_up(4097) == 8192);
    EXPECT_EQ(spsc::spate_round_up(5), 8u);
}

TEST(Capacity, ValidCapacityPredicateBoundaries) {
    static_assert(!spsc::spate_valid_capacity(0));
    static_assert(!spsc::spate_valid_capacity(1));
    static_assert(spsc::spate_valid_capacity(2));
    static_assert(!spsc::spate_valid_capacity(3));
    static_assert(spsc::spate_valid_capacity(4));
    static_assert(!spsc::spate_valid_capacity(7));
    static_assert(spsc::spate_valid_capacity(8));
    static_assert(spsc::spate_valid_capacity(1024));
    static_assert(spsc::spate_valid_capacity(std::size_t{1} << 20));
    EXPECT_TRUE(spsc::spate_valid_capacity(2));
    EXPECT_FALSE(spsc::spate_valid_capacity(3));
}

TEST(Capacity, AliasesAndNonMovable) {
    static_assert(std::is_same_v<spsc::spate<int, 8>::value_type, int>);
    static_assert(std::is_same_v<spsc::spate<int, 8>::size_type, std::size_t>);
    static_assert(!std::is_copy_constructible_v<spsc::spate<int, 8>>);
    static_assert(!std::is_move_constructible_v<spsc::spate<int, 8>>);
    static_assert(!std::is_copy_assignable_v<spsc::spate<int, 8>>);
    static_assert(!std::is_move_assignable_v<spsc::spate<int, 8>>);
    SUCCEED();
}

TEST(Capacity, CacheLineSeparatedLayout) {
    EXPECT_GE((alignof(spsc::spate<int, 8>)), std::size_t{64});
    EXPECT_GE((alignof(spsc::spate<std::uint64_t, 8>)), std::size_t{64});
    EXPECT_GE((alignof(spsc::spate<Tracked, 8>)), std::size_t{64});
}

TEST(Capacity, InitialStateQueries) {
    spsc::spate<int, 8> q;
    EXPECT_EQ(q.capacity(), 8u);
    EXPECT_EQ(q.pending(), 0u);
    EXPECT_EQ(q.available(), 0u);
    EXPECT_TRUE(q.empty());
    EXPECT_EQ(q.size_approx(), 0u);
    EXPECT_FALSE(q.producer_closed());
    EXPECT_FALSE(q.consumer_closed());
    EXPECT_EQ(q.prefetch(), 0u);
    int v = 42;
    EXPECT_FALSE(q.pop(v));
    EXPECT_EQ(v, 42);   // pop 未命中时不改动 out
}

TEST(Capacity, MinimumCapacityTwo) {
    spsc::spate<int, 2> q;
    EXPECT_TRUE(q.push(1));
    EXPECT_TRUE(q.push(2));
    EXPECT_FALSE(q.push(3));    // 2 个槽已满
    q.flush();
    EXPECT_EQ(q.prefetch(), 2u);
    int v = 0;
    EXPECT_TRUE(q.pop(v));
    EXPECT_EQ(v, 1);
    EXPECT_TRUE(q.pop(v));
    EXPECT_EQ(v, 2);
    EXPECT_FALSE(q.pop(v));
    q.release();
    EXPECT_TRUE(q.push(3));
    q.flush();
    EXPECT_EQ(q.prefetch(), 1u);
}

TEST(Capacity, LargeCapacityAllocates) {
    spsc::spate<std::uint64_t, (std::size_t{1} << 12)> q;
    EXPECT_EQ(q.capacity(), std::size_t{1} << 12);
    EXPECT_TRUE(q.push(1));
    q.flush();
    EXPECT_EQ(q.prefetch(), 1u);
}

// ==========================================================================
// Visibility：I1 flush 前不可见 / I2 窗口快照
// ==========================================================================

TEST(Visibility, PushConstInvisibleUntilFlush) {
    spsc::spate<int, 8> q;
    const int a = 11, b = 22;
    ASSERT_TRUE(q.push(a));
    ASSERT_TRUE(q.push(b));
    EXPECT_EQ(q.pending(), 2u);
    EXPECT_EQ(q.prefetch(), 0u);        // I1
    EXPECT_TRUE(q.empty());
    q.flush();
    EXPECT_EQ(q.prefetch(), 2u);
    EXPECT_EQ(q.pending(), 0u);
}

TEST(Visibility, PushRvalueInvisibleUntilFlush) {
    spsc::spate<std::string, 4> q;
    ASSERT_TRUE(q.push(std::string("hello")));
    EXPECT_EQ(q.prefetch(), 0u);        // I1（右值重载同样不发布）
    q.flush();
    ASSERT_EQ(q.prefetch(), 1u);
    std::string out;
    ASSERT_TRUE(q.pop(out));
    EXPECT_EQ(out, "hello");
    q.release();
}

TEST(Visibility, BulkWriteInvisibleUntilFlush) {
    spsc::spate<int, 8> q;
    const std::vector<int> src{1, 2, 3, 4, 5};
    ASSERT_EQ(q.write(src.data(), src.size()), 5u);
    EXPECT_EQ(q.pending(), 5u);
    EXPECT_EQ(q.prefetch(), 0u);        // I1
    q.flush();
    ASSERT_EQ(q.prefetch(), 5u);
    std::vector<int> dst(5, 0);
    ASSERT_EQ(q.read(dst.data(), dst.size()), 5u);
    EXPECT_EQ(dst, src);
    q.release();
}

TEST(Visibility, FillPublishesImmediately) {
    spsc::spate<int, 8> q;
    const std::vector<int> src{7, 8, 9};
    ASSERT_EQ(q.fill(src.data(), src.size()), 3u);
    EXPECT_EQ(q.pending(), 0u);         // fill = write + flush
    EXPECT_EQ(q.prefetch(), 3u);        // 无需手动 flush
}

TEST(Visibility, ZeroCopyCommitInvisibleUntilFlush) {
    spsc::spate<int, 8> q;
    std::size_t n = 0;
    int* p = q.reserve(4, n);
    ASSERT_NE(p, nullptr);
    ASSERT_EQ(n, 4u);
    for (std::size_t i = 0; i < n; ++i) p[i] = static_cast<int>(i);
    q.commit(n);
    EXPECT_EQ(q.pending(), 4u);
    EXPECT_EQ(q.prefetch(), 0u);        // I1：commit 不发布
    q.flush();
    EXPECT_EQ(q.prefetch(), 4u);
}

TEST(Visibility, WindowIsSnapshotAndDoesNotGrow) {
    spsc::spate<int, 8> q;
    ASSERT_TRUE(q.push(1));
    ASSERT_TRUE(q.push(2));
    q.flush();
    ASSERT_EQ(q.prefetch(), 2u);        // 打开窗口，快照 = 2
    int v = 0;
    ASSERT_TRUE(q.pop(v));
    ASSERT_TRUE(q.pop(v));
    EXPECT_FALSE(q.pop(v));

    // 生产者继续写并 flush：本次窗口不应扩大
    ASSERT_TRUE(q.push(3));
    ASSERT_TRUE(q.push(4));
    q.flush();
    EXPECT_EQ(q.available(), 0u);       // I2
    EXPECT_TRUE(q.empty());
    EXPECT_FALSE(q.pop(v));             // I2：必须再次 prefetch

    EXPECT_EQ(q.prefetch(), 2u);
    ASSERT_TRUE(q.pop(v));
    EXPECT_EQ(v, 3);
    ASSERT_TRUE(q.pop(v));
    EXPECT_EQ(v, 4);
    q.release();
}

TEST(Visibility, WrittenButUnflushedHiddenWhileWindowOpen) {
    spsc::spate<int, 8> q;
    ASSERT_TRUE(q.push(1));
    q.flush();
    ASSERT_EQ(q.prefetch(), 1u);        // 窗口 = 1
    ASSERT_TRUE(q.push(2));             // 未 flush
    EXPECT_EQ(q.prefetch(), 1u);        // I4：窗口按 tail_ 快照，仍为 1
    EXPECT_EQ(q.available(), 1u);
    int v = 0;
    ASSERT_TRUE(q.pop(v));
    EXPECT_EQ(v, 1);
    EXPECT_FALSE(q.pop(v));             // I4：2 读不到
    q.flush();
    EXPECT_EQ(q.prefetch(), 1u);
    ASSERT_TRUE(q.pop(v));
    EXPECT_EQ(v, 2);
    q.release();
}

TEST(Visibility, RepeatedFlushIsIdempotent) {
    spsc::spate<int, 8> q;
    ASSERT_TRUE(q.push(1));
    q.flush();
    q.flush();
    q.flush();
    EXPECT_EQ(q.pending(), 0u);
    EXPECT_EQ(q.prefetch(), 1u);
    int v = 0;
    ASSERT_TRUE(q.pop(v));
    EXPECT_FALSE(q.pop(v));
    q.release();
}

// ==========================================================================
// Bounds：满 / 空 / 截断 / I3 release 才归还槽位
// ==========================================================================

TEST(Bounds, PushUntilFullThenReject) {
    spsc::spate<int, 4> q;
    for (int i = 0; i < 4; ++i) EXPECT_TRUE(q.push(i));
    EXPECT_FALSE(q.push(99));           // 满：不阻塞、直接 false
    EXPECT_FALSE(q.push(99));           // 仍满
    q.flush();
    EXPECT_EQ(q.prefetch(), 4u);
    EXPECT_EQ(q.available(), 4u);
    EXPECT_FALSE(q.empty());
}

TEST(Bounds, FullBeforeFlushEvenIfConsumerSawNothing) {
    spsc::spate<int, 4> q;
    for (int i = 0; i < 4; ++i) ASSERT_TRUE(q.push(i));
    EXPECT_FALSE(q.push(4));            // tail_ 与 head_ 都还是 0
    EXPECT_EQ(q.pending(), 4u);
}

TEST(Bounds, PopBeyondWindowReturnsFalse) {
    spsc::spate<int, 8> q;
    ASSERT_TRUE(q.push(1));
    q.flush();
    ASSERT_EQ(q.prefetch(), 1u);
    int v = 0;
    EXPECT_TRUE(q.pop(v));
    EXPECT_FALSE(q.pop(v));
    EXPECT_FALSE(q.pop(v));
    EXPECT_TRUE(q.empty());
    EXPECT_EQ(q.available(), 0u);
    q.release();
}

TEST(Bounds, ReleaseWithoutConsumeDoesNotFreeSlots) {
    spsc::spate<int, 4> q;
    for (int i = 0; i < 4; ++i) ASSERT_TRUE(q.push(i));
    q.flush();
    ASSERT_EQ(q.prefetch(), 4u);
    q.release();                        // 没 pop 就 release
    EXPECT_FALSE(q.push(4));            // 头指针没动，仍然满
}

TEST(Bounds, ReleaseAfterConsumeFreesSlots) {
    // I3：prefetch / pop 本身都不归还空间，只有 release 才行
    spsc::spate<int, 4> q;
    for (int i = 0; i < 4; ++i) ASSERT_TRUE(q.push(i));
    q.flush();
    ASSERT_EQ(q.prefetch(), 4u);
    int v = 0;
    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(q.pop(v));
        EXPECT_EQ(v, i);
        EXPECT_FALSE(q.push(100));      // I3：消费了但没 release，仍不可写
    }
    q.release();
    EXPECT_TRUE(q.push(100));           // I3：release 之后槽位可复用
    q.flush();
    EXPECT_EQ(q.prefetch(), 1u);
}

TEST(Bounds, WriteTruncatesAtCapacity) {
    spsc::spate<int, 8> q;
    std::vector<int> src(100, 7);
    EXPECT_EQ(q.write(src.data(), src.size()), 8u);
    EXPECT_EQ(q.write(src.data(), 1), 0u);      // 满
}

TEST(Bounds, WritePartialWhenNearlyFull) {
    spsc::spate<int, 8> q;
    std::vector<int> src(8, 0);
    for (std::size_t i = 0; i < src.size(); ++i) src[i] = static_cast<int>(i);
    ASSERT_EQ(q.write(src.data(), 3), 3u);
    EXPECT_EQ(q.write(src.data(), 8), 5u);      // 只剩 5 个空位
    q.flush();
    ASSERT_EQ(q.prefetch(), 8u);
    q.release();
    q.prefetch();
}

TEST(Bounds, WriteZeroIsNoop) {
    spsc::spate<int, 8> q;
    int v = 0;
    EXPECT_EQ(q.write(&v, 0), 0u);
    EXPECT_EQ(q.pending(), 0u);
    EXPECT_EQ(q.prefetch(), 0u);
}

TEST(Bounds, ReadTruncatesToWindow) {
    spsc::spate<int, 8> q;
    const std::vector<int> src{1, 2, 3};
    ASSERT_EQ(q.write(src.data(), src.size()), 3u);
    q.flush();
    ASSERT_EQ(q.prefetch(), 3u);
    std::vector<int> dst(8, -1);
    EXPECT_EQ(q.read(dst.data(), dst.size()), 3u);   // 只给到窗口大小
    EXPECT_EQ(dst[0], 1);
    EXPECT_EQ(dst[1], 2);
    EXPECT_EQ(dst[2], 3);
    EXPECT_EQ(dst[3], -1);                           // 未越界写入
    EXPECT_EQ(q.read(dst.data(), 1), 0u);
    q.release();
}

TEST(Bounds, ReadZeroIsNoop) {
    spsc::spate<int, 8> q;
    ASSERT_TRUE(q.push(5));
    q.flush();
    ASSERT_EQ(q.prefetch(), 1u);
    int dst = 0;
    EXPECT_EQ(q.read(&dst, 0), 0u);
    EXPECT_EQ(q.available(), 1u);       // 窗口未被消耗
    q.release();
}

TEST(Bounds, FillTruncatesAtCapacity) {
    spsc::spate<int, 4> q;
    std::vector<int> src(10, 3);
    EXPECT_EQ(q.fill(src.data(), src.size()), 4u);
    EXPECT_EQ(q.prefetch(), 4u);        // fill 已 flush
}

TEST(Bounds, FillZeroDoesNotFlush) {
    spsc::spate<int, 4> q;
    EXPECT_EQ(q.write(nullptr, 0), 0u);
    EXPECT_EQ(q.pending(), 0u);
    ASSERT_TRUE(q.push(1));             // 手动写一个不 flush
    EXPECT_EQ(q.fill(nullptr, 0), 0u);  // k==0，不应触发 flush
    EXPECT_EQ(q.pending(), 1u);
    EXPECT_EQ(q.prefetch(), 0u);        // I1 仍然成立
}

TEST(Bounds, DrainOnEmptyRing) {
    spsc::spate<int, 8> q;
    int dst[8] = {0};
    EXPECT_EQ(q.drain(dst, 8), 0u);
    EXPECT_EQ(q.drain(dst, 0), 0u);
    EXPECT_EQ(q.available(), 0u);
}

// ==========================================================================
// Wrap：回绕
// ==========================================================================

TEST(Wrap, SingleElementManyLaps) {
    spsc::spate<std::uint64_t, 8> q;
    std::uint64_t next = 0;
    for (int round = 0; round < 100000; ++round) {
        ASSERT_TRUE(q.push(next)) << "round=" << round;
        q.flush();
        ASSERT_GE(q.prefetch(), 1u);
        std::uint64_t v = ~std::uint64_t{0};
        ASSERT_TRUE(q.pop(v));
        ASSERT_EQ(v, next) << "round=" << round;
        q.release();
        ++next;
    }
}

TEST(Wrap, BulkWriteCrossesBufferEnd) {
    spsc::spate<int, 8> q;
    const std::vector<int> first{1, 2, 3, 4, 5, 6};
    ASSERT_EQ(q.fill(first.data(), first.size()), 6u);
    ASSERT_EQ(q.prefetch(), 6u);
    std::vector<int> sink(6, 0);
    ASSERT_EQ(q.read(sink.data(), sink.size()), 6u);
    EXPECT_EQ(sink, first);
    q.release();                        // pcursor = ccursor = 6 -> idx 6

    const std::vector<int> more{10, 11, 12, 13, 14};
    ASSERT_EQ(q.write(more.data(), more.size()), 5u);   // 2 个到末尾 + 3 个回绕
    q.flush();
    ASSERT_EQ(q.prefetch(), 5u);
    std::vector<int> dst(5, 0);
    ASSERT_EQ(q.read(dst.data(), dst.size()), 5u);
    EXPECT_EQ(dst, more);               // 回绕后顺序必须严格保持
    q.release();
    EXPECT_EQ(q.size_approx(), 0u);
}

TEST(Wrap, BulkReadCrossesBufferEnd) {
    spsc::spate<int, 8> q;
    const std::vector<int> src{0, 1, 2, 3, 4, 5, 6, 7};
    // 让消费者停在 idx 6
    ASSERT_EQ(q.fill(src.data(), 6), 6u);
    ASSERT_EQ(q.prefetch(), 6u);
    std::vector<int> sink(6, 0);
    ASSERT_EQ(q.read(sink.data(), 6), 6u);
    q.release();
    ASSERT_EQ(q.fill(src.data(), 4), 4u);  // pcursor 6 -> 10
    ASSERT_EQ(q.prefetch(), 4u);           // 窗口 [6,10)
    std::vector<int> dst(4, -1);
    ASSERT_EQ(q.read(dst.data(), 4), 4u);  // 从 idx 6 读 4 个，2+2 跨段
    for (int i = 0; i < 4; ++i) EXPECT_EQ(dst[static_cast<std::size_t>(i)], src[static_cast<std::size_t>(i)]);
    q.release();
}

TEST(Wrap, FillDrainCrossesBufferEnd) {
    spsc::spate<std::uint64_t, 8> q;
    std::uint64_t value = 0;
    std::vector<std::uint64_t> dst(8, 0);
    for (int round = 0; round < 2000; ++round) {
        std::vector<std::uint64_t> src(5);
        for (std::size_t i = 0; i < src.size(); ++i) src[i] = value + i;
        ASSERT_EQ(q.fill(src.data(), src.size()), 5u) << "round=" << round;
        const std::size_t k = q.drain(dst.data(), 8);
        ASSERT_EQ(k, 5u) << "round=" << round;
        for (std::size_t i = 0; i < k; ++i) {
            ASSERT_EQ(dst[i], value + i) << "round=" << round;
        }
        value += k;
    }
}

// ==========================================================================
// Bulk：write / read / fill / drain 的正常路径与组合
// ==========================================================================

TEST(Bulk, WriteReadRoundTripFullCapacity) {
    spsc::spate<std::uint64_t, 16> q;
    std::vector<std::uint64_t> src(16), dst(16, 0);
    for (std::size_t i = 0; i < src.size(); ++i) src[i] = i * 3;
    ASSERT_EQ(q.write(src.data(), src.size()), 16u);
    q.flush();
    ASSERT_EQ(q.prefetch(), 16u);
    ASSERT_EQ(q.read(dst.data(), dst.size()), 16u);
    EXPECT_EQ(dst, src);
    q.release();
    EXPECT_EQ(q.size_approx(), 0u);
}

TEST(Bulk, FillDrainRoundTrip) {
    spsc::spate<int, 32> q;
    const std::vector<int> src{1, 2, 3, 4, 5, 6, 7};
    std::vector<int> dst(7, 0);
    ASSERT_EQ(q.fill(src.data(), src.size()), 7u);
    ASSERT_EQ(q.drain(dst.data(), dst.size()), 7u);
    EXPECT_EQ(dst, src);
    EXPECT_EQ(q.available(), 0u);
}

TEST(Bulk, DrainPerformsReleaseImplicitly) {
    spsc::spate<int, 4> q;
    const std::vector<int> src{1, 2, 3, 4};
    ASSERT_EQ(q.fill(src.data(), src.size()), 4u);
    std::vector<int> dst(4, 0);
    ASSERT_EQ(q.drain(dst.data(), 4), 4u);
    EXPECT_EQ(dst, src);
    EXPECT_EQ(q.size_approx(), 0u);     // drain 内含 head_ 提交
    for (int i = 0; i < 4; ++i) EXPECT_TRUE(q.push(100 + i)) << "i=" << i;
}

// drain() 的等价式是 prefetch + read + release。即使本次可读区间为 0，
// 也必须提交 head_，否则混用 pop() 与 drain() 时已消费的槽位要等到显式
// release() 才回收，与等价式不符。（此不一致由 GenMC 建模 + gtest 发现，
// 已修复实现。）
TEST(Bulk, DrainOnEmptyStillReleasesEarlierPops) {
    spsc::spate<int, 4> q;
    const std::vector<int> src{1, 2, 3, 4};
    ASSERT_EQ(q.fill(src.data(), src.size()), 4u);
    ASSERT_EQ(q.prefetch(), 4u);
    int v = 0;
    for (int i = 0; i < 4; ++i) ASSERT_TRUE(q.pop(v));
    EXPECT_FALSE(q.push(9));            // 还没 release，环是满的
    int dst[4] = {0};
    EXPECT_EQ(q.drain(dst, 4), 0u);     // 空窗口：返回 0
    EXPECT_TRUE(q.push(9));             // 但 head_ 已提交，槽位已归还
}

TEST(Bulk, DrainPicksUpDataFlushedAfterPrefetch) {
    spsc::spate<int, 8> q;
    ASSERT_TRUE(q.push(1));
    q.flush();
    ASSERT_EQ(q.prefetch(), 1u);        // 旧窗口 = 1
    ASSERT_TRUE(q.push(2));
    q.flush();
    int dst[8] = {0};
    EXPECT_EQ(q.drain(dst, 8), 2u);     // drain 重新读 tail_，看到 2 个
    EXPECT_EQ(dst[0], 1);
    EXPECT_EQ(dst[1], 2);
}

TEST(Bulk, DrainHonoursRequestSize) {
    spsc::spate<int, 8> q;
    const std::vector<int> src{1, 2, 3, 4, 5, 6};
    ASSERT_EQ(q.fill(src.data(), src.size()), 6u);
    int dst[8] = {0};
    EXPECT_EQ(q.drain(dst, 2), 2u);
    EXPECT_EQ(dst[0], 1);
    EXPECT_EQ(dst[1], 2);
    EXPECT_EQ(q.drain(dst, 8), 4u);
    EXPECT_EQ(q.drain(dst, 8), 0u);
}

TEST(Bulk, WriteThenReadInManyBatches) {
    spsc::spate<int, 64> q;
    int next = 0;
    int expected = 0;
    for (int round = 0; round < 5000; ++round) {
        std::vector<int> src(17);
        for (std::size_t i = 0; i < src.size(); ++i) src[i] = next + static_cast<int>(i);
        next += static_cast<int>(src.size());
        ASSERT_EQ(q.fill(src.data(), src.size()), 17u) << "round=" << round;
        std::vector<int> dst(17, 0);
        ASSERT_EQ(q.drain(dst.data(), dst.size()), 17u) << "round=" << round;
        for (std::size_t i = 0; i < dst.size(); ++i) {
            ASSERT_EQ(dst[i], expected) << "round=" << round;
            ++expected;
        }
    }
}

// ==========================================================================
// ZeroCopy：reserve/commit 与 peek/advance（含缓冲区末尾截断）
// ==========================================================================

TEST(ZeroCopy, ReserveCommitPeekAdvanceRoundTrip) {
    spsc::spate<int, 8> q;
    std::size_t n = 0;
    int* p = q.reserve(8, n);
    ASSERT_NE(p, nullptr);
    ASSERT_EQ(n, 8u);
    for (std::size_t i = 0; i < n; ++i) p[i] = static_cast<int>(i) * 10;
    q.commit(n);
    q.flush();

    std::size_t m = 0;
    const int* r = q.peek(m);
    ASSERT_NE(r, nullptr);
    ASSERT_EQ(m, 8u);
    for (std::size_t i = 0; i < m; ++i) EXPECT_EQ(r[i], static_cast<int>(i) * 10);
    q.advance(m);
    q.release();
    EXPECT_EQ(q.size_approx(), 0u);
}

TEST(ZeroCopy, ReserveTruncatesAtBufferEnd) {
    // 关键用例：cap=8，把 pcursor 推到 idx=6 再 reserve(8)，只能给 2 个。
    spsc::spate<int, 8> q;
    std::size_t n = 0;
    int* p = q.reserve(6, n);
    ASSERT_EQ(n, 6u);
    for (std::size_t i = 0; i < n; ++i) p[i] = 100 + static_cast<int>(i);
    q.commit(n);
    q.flush();
    ASSERT_EQ(q.prefetch(), 6u);
    std::size_t m = 0;
    const int* r = q.peek(m);
    ASSERT_EQ(m, 6u);
    ASSERT_NE(r, nullptr);
    EXPECT_EQ(r[0], 100);
    q.advance(m);
    q.release();                        // pcursor = ccursor = 6 -> idx 6

    std::size_t n2 = 0;
    int* p2 = q.reserve(8, n2);
    ASSERT_EQ(n2, 2u) << "环里其实有 8 个空位，但连续段只剩 2";
    ASSERT_NE(p2, nullptr);
    p2[0] = 200;
    p2[1] = 201;
    q.commit(n2);
    q.flush();
    ASSERT_EQ(q.prefetch(), 2u);
    std::size_t m2 = 0;
    const int* r2 = q.peek(m2);
    ASSERT_EQ(m2, 2u);
    EXPECT_EQ(r2[0], 200);
    EXPECT_EQ(r2[1], 201);
    q.advance(m2);
    q.release();

    // 跨过末尾后重新对齐到缓冲区起点，整段 8 个又可用了
    std::size_t n3 = 0;
    int* p3 = q.reserve(8, n3);
    ASSERT_EQ(n3, 8u);
    ASSERT_NE(p3, nullptr);
}

TEST(ZeroCopy, PeekTruncatesAtBufferEnd) {
    // 消费端同理：ccursor 落在 idx=6，窗口跨末尾时只能给连续 2 个。
    spsc::spate<int, 8> q;
    std::size_t n = 0;
    int* p = q.reserve(8, n);
    ASSERT_EQ(n, 8u);
    for (std::size_t i = 0; i < n; ++i) p[i] = static_cast<int>(i);
    q.commit(n);
    q.flush();                          // tail_ = 8
    ASSERT_EQ(q.prefetch(), 8u);
    int sink[8] = {0};
    ASSERT_EQ(q.read(sink, 6), 6u);     // ccursor = 6 -> idx 6
    q.release();                        // head_ = 6

    std::size_t n2 = 0;
    int* p2 = q.reserve(8, n2);
    ASSERT_EQ(n2, 6u);                  // 环里只剩 6 个空位（head_=6）
    for (std::size_t i = 0; i < n2; ++i) p2[i] = 100 + static_cast<int>(i);
    q.commit(n2);
    q.flush();                          // tail_ = 14，窗口 [6,14) 共 8 个
    ASSERT_EQ(q.prefetch(), 8u);        // 先把窗口开成 8 个

    std::size_t m = 0;
    const int* r = q.peek(m);
    ASSERT_EQ(m, 2u) << "窗口有 8 个，但 idx=6 处连续段只有 2";
    ASSERT_NE(r, nullptr);
    q.advance(m);
    std::size_t m2 = 0;
    const int* r2 = q.peek(m2);
    ASSERT_EQ(m2, 6u);                  // 回绕后从缓冲区起点给出连续 6 个
    ASSERT_NE(r2, nullptr);
    for (std::size_t i = 0; i < m2; ++i) EXPECT_EQ(r2[i], 100 + static_cast<int>(i));
    q.advance(m2);
    q.release();
}

TEST(ZeroCopy, ReserveOnEmptyRingGivesFullCapacity) {
    spsc::spate<int, 8> q;
    std::size_t n = 0;
    int* p = q.reserve(100, n);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(n, 8u);                   // 不超过容量
    q.commit(n);
}

TEST(ZeroCopy, ReserveWhenFullReturnsNull) {
    spsc::spate<int, 4> q;
    std::size_t n = 0;
    int* p = q.reserve(4, n);
    ASSERT_EQ(n, 4u);
    ASSERT_NE(p, nullptr);
    for (std::size_t i = 0; i < n; ++i) p[i] = static_cast<int>(i);
    q.commit(n);
    q.flush();
    std::size_t n2 = 12345;
    int* p2 = q.reserve(4, n2);
    EXPECT_EQ(p2, nullptr);
    EXPECT_EQ(n2, 0u);
}

TEST(ZeroCopy, ReserveZeroReturnsNull) {
    spsc::spate<int, 8> q;
    std::size_t n = 12345;
    int* p = q.reserve(0, n);
    EXPECT_EQ(p, nullptr);
    EXPECT_EQ(n, 0u);
}

TEST(ZeroCopy, ReserveLimitedByProducerWindow) {
    // 未 release 时生产者窗口不会扩张：plimit_ 决定可写连续段
    spsc::spate<int, 8> q;
    std::size_t n = 0;
    int* p = q.reserve(8, n);
    ASSERT_EQ(n, 8u);
    q.commit(2);                        // 只确认 2 个
    std::size_t n2 = 0;
    int* p2 = q.reserve(8, n2);
    ASSERT_EQ(n2, 6u);                  // 本次窗口只剩 6（共 8）
    ASSERT_EQ(p2, p + 2);
}

TEST(ZeroCopy, PeekOnEmptyReturnsNull) {
    spsc::spate<int, 8> q;
    std::size_t n = 12345;
    const int* p = q.peek(n);
    EXPECT_EQ(p, nullptr);
    EXPECT_EQ(n, 0u);
    ASSERT_TRUE(q.push(1));             // 写但不 flush
    std::size_t n2 = 12345;
    const int* p2 = q.peek(n2);
    EXPECT_EQ(p2, nullptr);             // I1：未发布，peek 也看不到
    EXPECT_EQ(n2, 0u);
}

TEST(ZeroCopy, PeekDoesNotAdvanceCursor) {
    spsc::spate<int, 8> q;
    const std::vector<int> src{1, 2, 3};
    ASSERT_EQ(q.fill(src.data(), src.size()), 3u);
    std::size_t a = 0, b = 0;
    const int* pa = q.peek(a);
    const int* pb = q.peek(b);
    EXPECT_EQ(a, 3u);
    EXPECT_EQ(b, 3u);                   // 多次 peek 不消耗窗口
    EXPECT_EQ(pa, pb);
    EXPECT_EQ(q.available(), 3u);       // peek 自身就是开窗：窗口 = tail_ - ccursor_
    q.advance(a);
    std::size_t c = 0;
    EXPECT_EQ(q.peek(c), nullptr);
    EXPECT_EQ(c, 0u);
    q.release();
}

TEST(ZeroCopy, PeekDoesNotGrowAfterProducerFlush) {
    // I2 的零拷贝版本：窗口已经打开时 peek 不再读 tail_
    spsc::spate<int, 8> q;
    const std::vector<int> one{1};
    ASSERT_EQ(q.fill(one.data(), 1), 1u);
    std::size_t n = 0;
    const int* p = q.peek(n);
    ASSERT_NE(p, nullptr);
    ASSERT_EQ(n, 1u);
    EXPECT_EQ(p[0], 1);
    const std::vector<int> two{2, 3};
    ASSERT_EQ(q.fill(two.data(), 2), 2u);
    std::size_t m = 0;
    (void)q.peek(m);
    EXPECT_EQ(m, 1u);                   // 窗口没扩大
    q.advance(1);
    std::size_t k = 0;
    const int* r = q.peek(k);           // 窗口耗尽后 peek 才会 reload
    ASSERT_EQ(k, 2u);
    ASSERT_NE(r, nullptr);
    EXPECT_EQ(r[0], 2);
    EXPECT_EQ(r[1], 3);
    q.advance(k);
    q.release();
}

TEST(ZeroCopy, AdvanceThenReleaseFreesSlots) {
    spsc::spate<int, 4> q;
    std::size_t n = 0;
    int* p = q.reserve(4, n);
    ASSERT_EQ(n, 4u);
    for (std::size_t i = 0; i < n; ++i) p[i] = static_cast<int>(i);
    q.commit(n);
    q.flush();
    std::size_t m = 0;
    const int* r = q.peek(m);
    ASSERT_EQ(m, 4u);
    ASSERT_NE(r, nullptr);
    EXPECT_EQ(r[0], 0);
    q.advance(m);
    EXPECT_FALSE(q.push(9));            // I3：advance 之后还没 release
    q.release();
    EXPECT_TRUE(q.push(9));             // release 之后槽位可复用
    q.flush();
    EXPECT_EQ(q.prefetch(), 1u);
}

TEST(ZeroCopy, OnlyAvailableForTriviallyCopyable) {
    static_assert(HasReserve<spsc::spate<std::uint64_t, 8>>);
    static_assert(HasPeek<spsc::spate<std::uint64_t, 8>>);
    static_assert(HasReserve<spsc::spate<int, 8>>);
    static_assert(!HasReserve<spsc::spate<std::string, 8>>);
    static_assert(!HasPeek<spsc::spate<std::string, 8>>);
    static_assert(!HasReserve<spsc::spate<Tracked, 8>>);
    static_assert(!HasPeek<spsc::spate<Tracked, 8>>);
    SUCCEED();
}

// 越界 commit/advance 在 release 下也不能静默破坏协议：直接终止进程。
// gtest 的死亡测试在 MinGW/Windows 上依赖临时文件，CI 只在 Linux/macOS 跑。
#if !defined(_WIN32)
TEST(ZeroCopy, CommitBeyondReservedAborts) {
    spsc::spate<int, 8> q;
    std::size_t n = 0;
    int* p = q.reserve(4, n);
    ASSERT_NE(p, nullptr);
    EXPECT_DEATH(q.commit(n + 1), "");
}

TEST(ZeroCopy, AdvanceBeyondPeekedAborts) {
    spsc::spate<int, 8> q;
    std::size_t n = 0;
    int* p = q.reserve(4, n);
    ASSERT_NE(p, nullptr);
    for (std::size_t i = 0; i < n; ++i) p[i] = static_cast<int>(i);
    q.commit(n);
    q.flush();
    std::size_t m = 0;
    const int* r = q.peek(m);
    ASSERT_NE(r, nullptr);
    EXPECT_DEATH(q.advance(m + 1), "");
}
#endif

// ==========================================================================
// Lifetime：非平凡类型的构造/析构配对
// ==========================================================================

TEST(Lifetime, DestroysUnconsumedElements) {
    Tracked::reset();
    {
        spsc::spate<Tracked, 8> q;
        for (int i = 0; i < 5; ++i) {
            ASSERT_TRUE(q.push(Tracked("v" + std::to_string(i))));
        }
        q.flush();
        EXPECT_EQ(Tracked::live, 5);
        EXPECT_EQ(q.prefetch(), 5u);    // 看见但一个都不取
    }
    EXPECT_EQ(Tracked::live, 0);        // 析构队列必须销毁未消费元素
    EXPECT_EQ(Tracked::constructed, Tracked::destroyed);
    EXPECT_EQ(Tracked::double_destroy, 0);
}

TEST(Lifetime, DestroysRemainingAfterPartialConsume) {
    Tracked::reset();
    {
        spsc::spate<Tracked, 8> q;
        for (int i = 0; i < 5; ++i) {
            ASSERT_TRUE(q.push(Tracked("x")));
        }
        q.flush();
        ASSERT_EQ(q.prefetch(), 5u);
        {
            Tracked out;
            for (int i = 0; i < 2; ++i) {
                ASSERT_TRUE(q.pop(out));
                EXPECT_EQ(out.s, "x");
            }
            EXPECT_EQ(q.available(), 3u);   // 窗口里还剩 3 个没取
        }
        q.release();
        EXPECT_EQ(Tracked::live, 3);    // 只剩 3 个未被消费
    }
    EXPECT_EQ(Tracked::live, 0);
    EXPECT_EQ(Tracked::constructed, Tracked::destroyed);
    EXPECT_EQ(Tracked::double_destroy, 0);
}

TEST(Lifetime, DestructorHandlesWrappedRing) {
    Tracked::reset();
    {
        spsc::spate<Tracked, 4> q;
        Tracked out;
        for (int round = 0; round < 3; ++round) {
            for (int i = 0; i < 4; ++i) ASSERT_TRUE(q.push(Tracked("r")));
            q.flush();
            ASSERT_EQ(q.prefetch(), 4u);
            for (int i = 0; i < 4; ++i) ASSERT_TRUE(q.pop(out));
            q.release();
        }
        EXPECT_EQ(Tracked::live, 1);    // 只有 out
        for (int i = 0; i < 3; ++i) ASSERT_TRUE(q.push(Tracked("z")));
        EXPECT_EQ(Tracked::live, 4);
    }
    EXPECT_EQ(Tracked::live, 0);
    EXPECT_EQ(Tracked::constructed, Tracked::destroyed);
    EXPECT_EQ(Tracked::double_destroy, 0);
}

TEST(Lifetime, MovePayloadSurvivesRing) {
    Tracked::reset();
    {
        spsc::spate<Tracked, 4> q;
        ASSERT_TRUE(q.push(Tracked("payload")));
        q.flush();
        ASSERT_EQ(q.prefetch(), 1u);
        {
            Tracked out;
            ASSERT_TRUE(q.pop(out));
            EXPECT_EQ(out.s, "payload");
        }
        q.release();
    }
    EXPECT_EQ(Tracked::live, 0);
    EXPECT_EQ(Tracked::constructed, Tracked::destroyed);
}

TEST(Lifetime, BulkWriteReadNonTrivialType) {
    Tracked::reset();
    {
        spsc::spate<Tracked, 4> q;
        std::vector<Tracked> src;
        src.reserve(4);
        for (int i = 0; i < 4; ++i) src.emplace_back("s" + std::to_string(i));
        ASSERT_EQ(q.write(src.data(), src.size()), 4u);
        q.flush();
        ASSERT_EQ(q.prefetch(), 4u);
        std::vector<Tracked> dst(4);
        ASSERT_EQ(q.read(dst.data(), dst.size()), 4u);
        for (int i = 0; i < 4; ++i) {
            EXPECT_EQ(dst[static_cast<std::size_t>(i)].s, "s" + std::to_string(i));
        }
        q.release();
        EXPECT_EQ(q.size_approx(), 0u);
    }
    EXPECT_EQ(Tracked::live, 0);
    EXPECT_EQ(Tracked::constructed, Tracked::destroyed);
    EXPECT_EQ(Tracked::double_destroy, 0);
}

TEST(Lifetime, ManyPushPopCyclesBalance) {
    Tracked::reset();
    {
        spsc::spate<Tracked, 8> q;
        Tracked out;
        for (int round = 0; round < 20000; ++round) {
            ASSERT_TRUE(q.push(Tracked("c" + std::to_string(round % 7)))) << "round=" << round;
            q.flush();
            ASSERT_EQ(q.prefetch(), 1u) << "round=" << round;
            ASSERT_TRUE(q.pop(out)) << "round=" << round;
            q.release();
        }
        EXPECT_EQ(Tracked::live, 1);
    }
    EXPECT_EQ(Tracked::live, 0);
    EXPECT_EQ(Tracked::constructed, Tracked::destroyed);
    EXPECT_EQ(Tracked::double_destroy, 0);
}

TEST(Lifetime, StaticCountersStartClean) {
    Tracked::reset();
    spsc::spate<Tracked, 2> q;
    EXPECT_EQ(Tracked::live, 0);
    EXPECT_EQ(Tracked::constructed, 0);
    EXPECT_EQ(Tracked::destroyed, 0);
}

// ==========================================================================
// Close：生产者 / 消费者关闭
// ==========================================================================

TEST(Close, ProducerCloseImpliesFlush) {
    spsc::spate<int, 8> q;
    ASSERT_TRUE(q.push(1));
    ASSERT_EQ(q.prefetch(), 0u);
    q.close();
    EXPECT_TRUE(q.producer_closed());
    EXPECT_EQ(q.prefetch(), 1u);        // close 内含 flush
    int v = 0;
    ASSERT_TRUE(q.pop(v));
    EXPECT_EQ(v, 1);
    q.release();
}

TEST(Close, ProducerClosedFlagStickyAndIdempotent) {
    spsc::spate<int, 4> q;
    EXPECT_FALSE(q.producer_closed());
    q.close();
    EXPECT_TRUE(q.producer_closed());
    q.close();
    EXPECT_TRUE(q.producer_closed());
    EXPECT_FALSE(q.consumer_closed());  // 两个标志相互独立
}

TEST(Close, ConsumerClosedFlag) {
    spsc::spate<int, 4> q;
    EXPECT_FALSE(q.consumer_closed());
    q.close_from_consumer();
    EXPECT_TRUE(q.consumer_closed());
    q.close_from_consumer();
    EXPECT_TRUE(q.consumer_closed());
}

TEST(Close, FlagsAreIndependent) {
    spsc::spate<int, 4> q;
    q.close_from_consumer();
    EXPECT_FALSE(q.producer_closed());
    q.close();
    EXPECT_TRUE(q.consumer_closed());
    EXPECT_TRUE(q.producer_closed());
}

TEST(Close, CloseOnEmptyRing) {
    spsc::spate<int, 4> q;
    q.close();
    EXPECT_TRUE(q.producer_closed());
    EXPECT_EQ(q.pending(), 0u);
    EXPECT_EQ(q.prefetch(), 0u);
    q.close_from_consumer();
    EXPECT_TRUE(q.consumer_closed());
}

TEST(Close, ConsumerCloseDoesNotAffectProducerPath) {
    spsc::spate<int, 4> q;
    q.close_from_consumer();
    EXPECT_TRUE(q.push(1));             // 只置标志，不动数据通路
    q.flush();
    EXPECT_EQ(q.prefetch(), 1u);
    int v = 0;
    ASSERT_TRUE(q.pop(v));
    q.close_from_consumer();
    EXPECT_EQ(v, 1);
    q.release();
}

TEST(Close, DataAfterProducerCloseStillDrainable) {
    spsc::spate<int, 8> q;
    const std::vector<int> src{1, 2, 3, 4, 5};
    ASSERT_EQ(q.fill(src.data(), src.size()), 5u);
    q.close();
    EXPECT_TRUE(q.producer_closed());
    int dst[8] = {0};
    EXPECT_EQ(q.drain(dst, 8), 5u);
    for (std::size_t i = 0; i < 5; ++i) EXPECT_EQ(dst[i], src[i]);
    EXPECT_EQ(q.size_approx(), 0u);
}

// ==========================================================================
// Observer：size_approx / available / empty / pending
// ==========================================================================

TEST(Observer, SizeApproxIgnoresUnflushedData) {
    spsc::spate<int, 8> q;
    for (int i = 0; i < 3; ++i) ASSERT_TRUE(q.push(i));
    EXPECT_EQ(q.size_approx(), 0u);     // tail_ 还没更新
    EXPECT_EQ(q.pending(), 3u);
    q.flush();
    EXPECT_EQ(q.size_approx(), 3u);
    EXPECT_EQ(q.pending(), 0u);
}

TEST(Observer, SizeApproxIgnoresUnreleasedConsumption) {
    spsc::spate<int, 8> q;
    for (int i = 0; i < 4; ++i) ASSERT_TRUE(q.push(i));
    q.flush();
    ASSERT_EQ(q.prefetch(), 4u);
    int v = 0;
    while (q.pop(v)) { }
    EXPECT_EQ(q.size_approx(), 4u);     // head_ 未推进
    q.release();
    EXPECT_EQ(q.size_approx(), 0u);
}

TEST(Observer, SizeApproxNeverExceedsCapacity) {
    spsc::spate<int, 4> q;
    for (int i = 0; i < 4; ++i) ASSERT_TRUE(q.push(i));
    q.flush();
    EXPECT_EQ(q.size_approx(), 4u);
    EXPECT_LE(q.size_approx(), q.capacity());
    EXPECT_FALSE(q.push(4));
    EXPECT_LE(q.size_approx(), q.capacity());
}

TEST(Observer, AvailableAndEmptyTrackWindow) {
    spsc::spate<int, 8> q;
    ASSERT_TRUE(q.push(1));
    q.flush();
    EXPECT_EQ(q.available(), 0u);       // 未 prefetch，窗口还是 0
    EXPECT_TRUE(q.empty());
    ASSERT_EQ(q.prefetch(), 1u);
    EXPECT_EQ(q.available(), 1u);
    EXPECT_FALSE(q.empty());
    int v = 0;
    ASSERT_TRUE(q.pop(v));
    EXPECT_EQ(q.available(), 0u);
    EXPECT_TRUE(q.empty());
    q.release();
}

// ==========================================================================
// Randomized：对照精确游标模型做差分
// ==========================================================================

namespace {

template <std::size_t Cap>
void run_randomized(unsigned seed, int iters) {
    spsc::spate<int, Cap> q;
    RingModel m(Cap);
    std::mt19937 rng(seed);
    std::vector<int> src(Cap * 2 + 4, 0);
    std::vector<int> dst(Cap * 2 + 4, -1);
    int next = 0;
    bool failed = false;

    auto check_all = [&](const char* where) {
        EXPECT_EQ(m.ring.size(), m.pcursor - m.popped) << where;
        EXPECT_EQ(q.pending(), m.pcursor - m.published) << where;
        EXPECT_EQ(q.available(), m.cwindow - m.ccursor) << where;
        EXPECT_EQ(q.empty(), m.ccursor == m.cwindow) << where;
        EXPECT_EQ(q.size_approx(), std::min(m.published - m.released, Cap)) << where;
        if (::testing::Test::HasFailure()) failed = true;
    };

    for (int it = 0; it < iters && !failed; ++it) {
        const int op = static_cast<int>(rng() % 14u);
        switch (op) {
        case 0: {   // push(lvalue)
            const bool want = m.offer(next);
            const bool got = q.push(next);
            EXPECT_EQ(got, want) << "push(lvalue) it=" << it;
            if (got) ++next;
            break;
        }
        case 1: {   // push(rvalue)
            int tmp = next;
            const bool want = m.offer(tmp);
            const bool got = q.push(std::move(tmp));
            EXPECT_EQ(got, want) << "push(rvalue) it=" << it;
            if (got) ++next;
            break;
        }
        case 2: {   // write
            const std::size_t n = 1u + rng() % (Cap * 2u);
            for (std::size_t i = 0; i < n; ++i) src[i] = next + static_cast<int>(i);
            const std::size_t want = m.write_n(n);
            const std::size_t got = q.write(src.data(), n);
            EXPECT_EQ(got, want) << "write it=" << it;
            for (std::size_t i = 0; i < got; ++i) m.ring.push_back(next + static_cast<int>(i));
            next += static_cast<int>(got);
            break;
        }
        case 3: {   // fill (= write + flush)
            const std::size_t n = 1u + rng() % (Cap * 2u);
            for (std::size_t i = 0; i < n; ++i) src[i] = next + static_cast<int>(i);
            const std::size_t want = m.write_n(n);
            const std::size_t got = q.fill(src.data(), n);
            EXPECT_EQ(got, want) << "fill it=" << it;
            for (std::size_t i = 0; i < got; ++i) m.ring.push_back(next + static_cast<int>(i));
            next += static_cast<int>(got);
            if (want != 0) m.published = m.pcursor;
            break;
        }
        case 4: {   // flush
            q.flush();
            m.published = m.pcursor;
            break;
        }
        case 5: {   // prefetch
            m.cwindow = m.published;
            EXPECT_EQ(q.prefetch(), m.cwindow - m.ccursor) << "prefetch it=" << it;
            break;
        }
        case 6: {   // pop 若干
            const std::size_t take = rng() % 5u;
            for (std::size_t i = 0; i < take; ++i) {
                int v = -1;
                const bool want = (m.ccursor != m.cwindow);
                const bool got = q.pop(v);
                EXPECT_EQ(got, want) << "pop it=" << it;
                if (!got) break;
                EXPECT_EQ(v, m.ring.front()) << "pop value it=" << it;
                m.take(1);
            }
            break;
        }
        case 7: {   // read
            const std::size_t n = rng() % (Cap + 2u);
            const std::size_t k = std::min(n, m.cwindow - m.ccursor);
            const std::size_t got = q.read(dst.data(), n);
            EXPECT_EQ(got, k) << "read it=" << it;
            for (std::size_t i = 0; i < got; ++i) {
                EXPECT_EQ(dst[i], m.ring.front()) << "read value it=" << it;
                m.ring.pop_front();
            }
            m.ccursor += got;
            m.popped += got;
            break;
        }
        case 8: {   // drain
            const std::size_t n = rng() % (Cap + 2u);
            m.cwindow = m.published;
            const std::size_t avail = m.cwindow - m.ccursor;
            const std::size_t k = std::min(n, avail);
            const std::size_t got = q.drain(dst.data(), n);
            EXPECT_EQ(got, k) << "drain it=" << it;
            // drain 总是提交 head_（空窗口也不例外），兑现
            // 「prefetch + read + release」的等价式
            for (std::size_t i = 0; i < got; ++i) {
                EXPECT_EQ(dst[i], m.ring.front()) << "drain value it=" << it;
                m.ring.pop_front();
            }
            m.ccursor += got;
            m.popped += got;
            m.released = m.ccursor;
            break;
        }
        case 9: {   // reserve + commit
            const std::size_t n = 1u + rng() % (Cap + 2u);
            const std::size_t want = m.reserve_n(n);
            std::size_t out_n = 999999;
            int* p = q.reserve(n, out_n);
            EXPECT_EQ(out_n, want) << "reserve it=" << it;
            EXPECT_EQ(p != nullptr, want != 0) << "reserve ptr it=" << it;
            for (std::size_t i = 0; i < out_n; ++i) p[i] = next + static_cast<int>(i);
            q.commit(out_n);
            m.pcursor += out_n;
            for (std::size_t i = 0; i < out_n; ++i) m.ring.push_back(next + static_cast<int>(i));
            next += static_cast<int>(out_n);
            break;
        }
        case 10: {  // peek + advance
            const std::size_t want = m.peek_n();
            std::size_t out_n = 999999;
            const int* p = q.peek(out_n);
            EXPECT_EQ(out_n, want) << "peek it=" << it;
            EXPECT_EQ(p != nullptr, want != 0) << "peek ptr it=" << it;
            for (std::size_t i = 0; i < out_n; ++i) {
                EXPECT_EQ(p[i], m.ring[i]) << "peek value it=" << it;
            }
            q.advance(out_n);
            m.ccursor += out_n;
            m.popped += out_n;
            for (std::size_t i = 0; i < out_n; ++i) m.ring.pop_front();
            break;
        }
        case 11: {  // release
            q.release();
            m.released = m.ccursor;
            break;
        }
        case 12: {  // close_from_consumer（不动数据通路）
            q.close_from_consumer();
            EXPECT_TRUE(q.consumer_closed());
            break;
        }
        default: {  // 纯观测
            EXPECT_EQ(q.capacity(), Cap);
            break;
        }
        }
        check_all("循环内");
    }

    if (failed) return;

    // 收尾：flush 后把剩下的全部读空，元素顺序必须与模型一致
    q.flush();
    m.published = m.pcursor;
    while (m.ccursor != m.published) {
        m.cwindow = m.published;
        ASSERT_EQ(q.prefetch(), m.cwindow - m.ccursor);   // read 不会自己开窗
        const std::size_t got = q.read(dst.data(), Cap);
        ASSERT_GT(got, 0u);
        for (std::size_t i = 0; i < got; ++i) {
            EXPECT_EQ(dst[i], m.ring.front());
            m.ring.pop_front();
        }
        m.ccursor += got;
        m.popped += got;
        q.release();
        m.released = m.ccursor;
        if (::testing::Test::HasFailure()) return;
    }
    q.release();
    m.released = m.ccursor;
    EXPECT_TRUE(m.ring.empty());
    EXPECT_EQ(q.size_approx(), 0u);
    EXPECT_EQ(q.pending(), 0u);
    EXPECT_TRUE(q.empty());
}

} // namespace

TEST(Randomized, DifferentialAgainstCursorModel) {
    for (unsigned seed : {1u, 2u, 3u, 7u, 42u, 1234u}) {
        SCOPED_TRACE(::testing::Message() << "seed=" << seed << " cap=8");
        run_randomized<8>(seed, 20000);
    }
}

TEST(Randomized, DifferentialSmallCapacity) {
    run_randomized<2>(99u, 5000);
    run_randomized<4>(100u, 8000);
}

TEST(Randomized, DifferentialLargerCapacity) {
    run_randomized<16>(555u, 20000);
    run_randomized<64>(556u, 12000);
}

// ==========================================================================
// Threaded：双线程压测（序列连续、无丢失、无重复）
// ==========================================================================

namespace {

// 生产者 fill / 消费者 read+release
template <std::size_t B, std::size_t Cap>
void run_threaded_fill_read(std::uint64_t total) {
    spsc::spate<std::uint64_t, Cap> q;
    std::atomic<std::uint64_t> mismatches{0};
    std::atomic<std::uint64_t> consumed{0};
    std::atomic<bool> stalled{false};
    std::atomic<bool> write_overrun{false};

    std::thread cons([&] {
        std::vector<std::uint64_t> buf(B);
        std::uint64_t expect = 0;
        std::uint64_t spins = 0;
        for (;;) {
            if (q.prefetch() == 0) {
                if (q.producer_closed() && expect >= total) break;
                if (++spins > 50000000ull) { stalled.store(true); break; }
                std::this_thread::yield();
                continue;
            }
            spins = 0;
            const std::size_t k = q.read(buf.data(), B);
            for (std::size_t i = 0; i < k; ++i) {
                if (buf[i] != expect + i) mismatches.fetch_add(1, std::memory_order_relaxed);
            }
            expect += k;
            consumed.store(expect, std::memory_order_relaxed);
            q.release();
        }
    });

    std::vector<std::uint64_t> buf(B);
    std::uint64_t v = 0;
    while (v < total) {
        const std::size_t n = static_cast<std::size_t>(
            std::min<std::uint64_t>(static_cast<std::uint64_t>(B), total - v));
        for (std::size_t i = 0; i < n; ++i) buf[i] = v + i;
        const std::size_t k = q.fill(buf.data(), n);
        if (k > n) write_overrun.store(true);
        v += k;
        if (k == 0) std::this_thread::yield();
    }
    q.close();
    cons.join();

    EXPECT_FALSE(stalled.load());
    EXPECT_FALSE(write_overrun.load());
    EXPECT_EQ(consumed.load(), total);
    EXPECT_EQ(mismatches.load(), 0u);
    EXPECT_EQ(q.size_approx(), 0u);
}

// 生产者 reserve/commit+flush、消费者 peek/advance+release（零拷贝）
template <std::size_t B, std::size_t Cap>
void run_threaded_reserve_peek(std::uint64_t total) {
    spsc::spate<std::uint64_t, Cap> q;
    std::atomic<std::uint64_t> mismatches{0};
    std::atomic<std::uint64_t> consumed{0};
    std::atomic<bool> stalled{false};

    std::thread cons([&] {
        std::uint64_t expect = 0;
        std::uint64_t spins = 0;
        for (;;) {
            std::size_t n = 0;
            const std::uint64_t* p = q.peek(n);
            if (n == 0) {
                if (q.producer_closed() && expect >= total) break;
                if (++spins > 50000000ull) { stalled.store(true); break; }
                std::this_thread::yield();
                continue;
            }
            spins = 0;
            for (std::size_t i = 0; i < n; ++i) {
                if (p[i] != expect + i) mismatches.fetch_add(1, std::memory_order_relaxed);
            }
            expect += n;
            consumed.store(expect, std::memory_order_relaxed);
            q.advance(n);
            q.release();
        }
    });

    std::uint64_t v = 0;
    while (v < total) {
        const std::size_t want = static_cast<std::size_t>(
            std::min<std::uint64_t>(static_cast<std::uint64_t>(B), total - v));
        std::size_t n = 0;
        std::uint64_t* p = q.reserve(want, n);
        if (p == nullptr || n == 0) {
            std::this_thread::yield();
            continue;
        }
        for (std::size_t i = 0; i < n; ++i) p[i] = v + i;
        q.commit(n);
        q.flush();
        v += n;
    }
    q.close();
    cons.join();

    EXPECT_FALSE(stalled.load());
    EXPECT_EQ(consumed.load(), total);
    EXPECT_EQ(mismatches.load(), 0u);
    EXPECT_EQ(q.size_approx(), 0u);
}

} // namespace

TEST(Threaded, FillReadBatch1) {
    run_threaded_fill_read<1, 4096>(1000000);
}

TEST(Threaded, FillReadBatch8) {
    run_threaded_fill_read<8, 4096>(2000000);
}

TEST(Threaded, FillReadBatch64) {
    run_threaded_fill_read<64, 4096>(3000000);
}

TEST(Threaded, FillReadBatch1024) {
    run_threaded_fill_read<1024, 4096>(3000000);
}

TEST(Threaded, ReservePeekBatch1) {
    run_threaded_reserve_peek<1, 4096>(1000000);
}

TEST(Threaded, ReservePeekBatch64) {
    run_threaded_reserve_peek<64, 4096>(2000000);
}

TEST(Threaded, ReservePeekBatch1024) {
    run_threaded_reserve_peek<1024, 4096>(2000000);
}

TEST(Threaded, SlotsNotReusableUntilReleaseCrossThread) {
    // I3 的跨线程版本：release 之前生产者一定被挡住，release 之后一定写得进去。
    // 时序靠两段握手固定：消费者在 producer_ready 之前不会碰队列。
    spsc::spate<int, 4> q;
    std::atomic<bool> producer_ready{false};
    std::atomic<bool> consumer_done{false};
    std::atomic<bool> blocked_before_release{false};
    std::atomic<bool> writable_after_release{false};
    std::atomic<int> popped_sum{0};
    std::atomic<int> pushed_count{0};

    std::thread prod([&] {
        for (int i = 0; i < 4; ++i) {
            if (q.push(i)) pushed_count.fetch_add(1, std::memory_order_relaxed);
        }
        q.flush();
        // 消费者此刻还没开始跑（它先等 producer_ready），所以这次 push 必然失败
        blocked_before_release.store(!q.push(4), std::memory_order_relaxed);
        producer_ready.store(true, std::memory_order_release);
        while (!consumer_done.load(std::memory_order_acquire)) std::this_thread::yield();
        writable_after_release.store(q.push(4), std::memory_order_relaxed);
        q.close();
    });

    while (!producer_ready.load(std::memory_order_acquire)) std::this_thread::yield();
    const std::size_t n = q.prefetch();
    int v = 0;
    int sum = 0;
    std::size_t popped = 0;
    while (q.pop(v)) { sum += v; ++popped; }
    q.release();
    popped_sum.store(n == 4u && popped == 4u ? sum : -1, std::memory_order_relaxed);
    consumer_done.store(true, std::memory_order_release);
    prod.join();

    EXPECT_EQ(pushed_count.load(), 4);
    EXPECT_EQ(popped_sum.load(), 0 + 1 + 2 + 3);
    EXPECT_TRUE(blocked_before_release.load());
    EXPECT_TRUE(writable_after_release.load());
}

TEST(Threaded, DrainSideConsumer) {
    // 消费者一直用 drain（自带 prefetch + release），生产者 fill。
    spsc::spate<std::uint64_t, 4096> q;
    constexpr std::uint64_t kTotal = 2000000;
    std::atomic<std::uint64_t> mismatches{0};
    std::atomic<std::uint64_t> consumed{0};

    std::thread cons([&] {
        std::vector<std::uint64_t> buf(256);
        std::uint64_t expect = 0;
        std::uint64_t spins = 0;
        for (;;) {
            const std::size_t k = q.drain(buf.data(), buf.size());
            if (k == 0) {
                if (q.producer_closed() && expect >= kTotal) break;
                if (++spins > 50000000ull) break;
                std::this_thread::yield();
                continue;
            }
            spins = 0;
            for (std::size_t i = 0; i < k; ++i) {
                if (buf[i] != expect + i) mismatches.fetch_add(1, std::memory_order_relaxed);
            }
            expect += k;
            consumed.store(expect, std::memory_order_relaxed);
        }
    });

    std::vector<std::uint64_t> buf(256);
    std::uint64_t v = 0;
    while (v < kTotal) {
        const std::size_t n = static_cast<std::size_t>(
            std::min<std::uint64_t>(256, kTotal - v));
        for (std::size_t i = 0; i < n; ++i) buf[i] = v + i;
        const std::size_t k = q.fill(buf.data(), n);
        v += k;
        if (k == 0) std::this_thread::yield();
    }
    q.close();
    cons.join();

    EXPECT_EQ(consumed.load(), kTotal);
    EXPECT_EQ(mismatches.load(), 0u);
}

// ==========================================================================
// LazyRelease：可调的消费者发布节奏
// ==========================================================================

TEST(LazyRelease, PublishesOnlyAfterThresholdOrEmptyWindow) {
    spsc::spate<int, 8> q;
    for (int i = 0; i < 8; ++i) EXPECT_TRUE(q.push(i));
    q.flush();

    ASSERT_EQ(q.prefetch(), 8u);
    int v = 0;
    for (int i = 0; i < 4; ++i) EXPECT_TRUE(q.pop(v));

    q.release_lazy(8);          // 只消费 4 个：未达阈值且窗口非空 -> 不发布
    EXPECT_FALSE(q.push(99));   // 生产者仍然看到环满

    for (int i = 0; i < 4; ++i) EXPECT_TRUE(q.pop(v));
    q.release_lazy(8);          // 窗口已空 -> 强制发布
    EXPECT_TRUE(q.push(99));    // 生产者拿回空间
}

// 自带 main：不依赖 gtest_main，避免不同工具链/包管理器下缺少入口点
// （MSVC 上曾出现 LNK1561: entry point must be defined）。
int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
