// SPDX-License-Identifier: MIT
// spsc::spate 0.7.0（ypipe 式显式边界）：本地写入 + flush、prefetch 快照 + read + release、
// 阻塞等待、生命周期与并发回归。
#include <gtest/gtest.h>

#include "spsc/spate.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <latch>
#include <random>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>

namespace {

// ======================= 编译期能力探测 =======================
template <class Q>
concept CanWritePtr = requires(Q& q, const typename Q::value_type* src, std::size_t n) {
    { q.write(src, n) } noexcept -> std::same_as<typename Q::size_type>;
};

template <class Q, class Factory>
concept CanWriteFactory = requires(Q& q, Factory& f) {
    { q.write(f, 1) } noexcept -> std::same_as<typename Q::size_type>;
};

template <class Q>
concept CanReadPtr = requires(Q& q, typename Q::value_type* dst, std::size_t n) {
    { q.read(dst, n) } noexcept -> std::same_as<typename Q::size_type>;
};

template <class Q, class Visitor>
concept CanReadVisitor = requires(Q& q, Visitor& f) {
    { q.read(f, 1) } noexcept -> std::same_as<typename Q::size_type>;
};

template <class Q>
concept CanWaitWrite = requires(Q& q, const typename Q::value_type* src, std::size_t n) {
    { q.wait_write(src, n) } noexcept -> std::same_as<typename Q::size_type>;
};

template <class Q>
concept CanWaitRead = requires(Q& q, typename Q::value_type* dst, std::size_t n) {
    { q.wait_read(dst, n) } noexcept -> std::same_as<typename Q::size_type>;
};

template <class Q>
concept CanFlushPrefetchRelease = requires(Q& q) {
    { q.flush() } noexcept;
    { q.prefetch() } noexcept -> std::same_as<typename Q::size_type>;
    { q.release() } noexcept;
    { q.size() } noexcept -> std::same_as<typename Q::size_type>;
    { q.write_available() } noexcept -> std::same_as<typename Q::size_type>;
};

// ======================= 探针类型 =======================
// 不可复制、不可移动：指针重载不参与，只能走工厂/访问器。
struct Immovable {
    int value;
    int* destroyed;

    explicit Immovable(int v, int* count = nullptr) noexcept : value(v), destroyed(count) {}
    Immovable(const Immovable&) = delete;
    Immovable(Immovable&&) = delete;
    ~Immovable() noexcept {
        if (destroyed) ++*destroyed;
    }
};

// 可平凡复制，但没有平凡拷贝构造：不能按字节写入，读出仍可用 memcpy。
struct ExplicitLifetime {
    int value;
    explicit ExplicitLifetime(int v) noexcept : value(v) {}
    ExplicitLifetime(const ExplicitLifetime&) = delete;
    ExplicitLifetime(ExplicitLifetime&&) = delete;
    ExplicitLifetime& operator=(const ExplicitLifetime&) = default;
};

// 拷贝会抛：不能进入任何 noexcept 的拷贝接口。
struct ThrowingCopies {
    ThrowingCopies() = default;
    ThrowingCopies(const ThrowingCopies&) noexcept(false) {}
    ThrowingCopies& operator=(const ThrowingCopies&) noexcept(false) { return *this; }
};

// 非平凡类型：验证读出优先不抛移动赋值，且不会选中可抛的可变左值重载。
template <bool NoThrowMove>
struct AssignProbe {
    int value = 0;
    bool used_move = false;
    bool used_mutable_copy = false;

    explicit AssignProbe(int v = 0) noexcept : value(v) {}
    AssignProbe(const AssignProbe&) noexcept = default;
    AssignProbe& operator=(const AssignProbe& other) noexcept {
        value = other.value;
        used_move = false;
        return *this;
    }
    AssignProbe& operator=(AssignProbe& other) noexcept(false) {
        value = other.value;
        used_mutable_copy = true;
        return *this;
    }
    AssignProbe& operator=(AssignProbe&& other) noexcept(NoThrowMove) {
        value = other.value;
        used_move = true;
        return *this;
    }
    ~AssignProbe() noexcept {}
};

// 带计数的非平凡类型。
struct Tracked {
    static inline long live = 0;
    static inline long constructed = 0;
    static inline long destroyed = 0;
    static inline long double_destroy = 0;

    std::string name;

    static void reset() noexcept { live = constructed = destroyed = double_destroy = 0; }

    explicit Tracked(std::string v = {}) : name(std::move(v)) { born(); }
    Tracked(const Tracked& other) : name(other.name) { born(); }
    Tracked(Tracked&& other) noexcept : name(std::move(other.name)) { born(); }
    Tracked& operator=(const Tracked&) = default;
    Tracked& operator=(Tracked&&) noexcept = default;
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

struct alignas(256) Overaligned {
    int value;
    explicit Overaligned(int v = 0) noexcept : value(v) {}
};

using IntQueue = spsc::spate<int, 4>;
using ImmovableQueue = spsc::spate<Immovable, 4>;
using ExplicitQueue = spsc::spate<ExplicitLifetime, 4>;
using ThrowingQueue = spsc::spate<ThrowingCopies, 4>;
using TrackedQueue = spsc::spate<Tracked, 4>;

static_assert(std::same_as<IntQueue::value_type, int>);
static_assert(std::same_as<IntQueue::size_type, std::size_t>);
static_assert(IntQueue::capacity() == 4);
static_assert(!std::is_copy_constructible_v<IntQueue> && !std::is_move_constructible_v<IntQueue>);
static_assert(!std::is_copy_assignable_v<IntQueue> && !std::is_move_assignable_v<IntQueue>);
static_assert(CanFlushPrefetchRelease<IntQueue>);

static_assert(CanWritePtr<IntQueue> && CanReadPtr<IntQueue>);
static_assert(CanWaitWrite<IntQueue> && CanWaitRead<IntQueue>);
static_assert(!CanWritePtr<ImmovableQueue> && !CanReadPtr<ImmovableQueue>);
static_assert(!CanWaitWrite<ImmovableQueue> && !CanWaitRead<ImmovableQueue>);
static_assert(!CanWritePtr<ThrowingQueue> && !CanReadPtr<ThrowingQueue>);
static_assert(std::is_trivially_copyable_v<ExplicitLifetime>);
static_assert(!CanWritePtr<ExplicitQueue> && CanReadPtr<ExplicitQueue>);
static_assert(!CanWritePtr<TrackedQueue>);   // 拷贝构造可能抛
static_assert(CanReadPtr<TrackedQueue>);      // 不抛移动赋值

// 指针重载不参与时，同名重载仍可通过工厂/访问器使用。
static_assert(CanWriteFactory<ImmovableQueue, decltype([](std::size_t i) noexcept {
    return Immovable{static_cast<int>(i)};
})>);
static_assert(!CanWriteFactory<ImmovableQueue, decltype([](std::size_t) { return Immovable{0}; })>);
static_assert(!CanWriteFactory<ImmovableQueue, decltype([](std::size_t) noexcept { return 0; })>);
static_assert(CanReadVisitor<ImmovableQueue, decltype([](Immovable&) noexcept {})>);
static_assert(!CanReadVisitor<ImmovableQueue, decltype([](Immovable&) {})>);

// ======================= Bulk：显式边界 =======================
TEST(Bulk, ZeroLengthNeverTouchesThePointer) {
    IntQueue q;
    int out = -1;
    EXPECT_EQ(q.write(nullptr, 0), 0u);
    EXPECT_EQ(q.read(nullptr, 0), 0u);
    EXPECT_EQ(q.read(&out, 0), 0u);
    EXPECT_EQ(out, -1);
    const auto factory = [](std::size_t) noexcept {
        ADD_FAILURE() << "unexpected factory";
        return 9;
    };
    const auto visitor = [](int&) noexcept { ADD_FAILURE() << "unexpected visitor"; };
    EXPECT_EQ(q.write(factory, 0), 0u);
    EXPECT_EQ(q.read(visitor, 0), 0u);
    EXPECT_EQ(q.wait_write(nullptr, 0), 0u);
    EXPECT_EQ(q.wait_write(factory, 0), 0u);
    EXPECT_EQ(q.wait_read(nullptr, 0), 0u);
    EXPECT_EQ(q.wait_read(visitor, 0), 0u);
}

TEST(Bulk, UnflushedWritesAreInvisible) {
    IntQueue q;
    const int src[]{1, 2, 3};
    ASSERT_EQ(q.write(src, 3), 3u);
    EXPECT_EQ(q.prefetch(), 0u);        // 只写了本地
    q.flush();
    EXPECT_EQ(q.prefetch(), 3u);
}

TEST(Bulk, ReadRequiresAPrefetchedWindow) {
    IntQueue q;
    const int src[]{7, 8};
    ASSERT_EQ(q.write(src, 2), 2u);
    q.flush();
    int out = -1;
    EXPECT_EQ(q.read(&out, 1), 0u);     // 没有开窗
    EXPECT_EQ(out, -1);
    ASSERT_EQ(q.prefetch(), 2u);
    EXPECT_EQ(q.read(&out, 1), 1u);
    EXPECT_EQ(out, 7);
}

TEST(Bulk, PrefetchIsASnapshotUntilRefreshed) {
    IntQueue q;
    const int first[]{1, 2};
    ASSERT_EQ(q.write(first, 2), 2u);
    q.flush();
    ASSERT_EQ(q.prefetch(), 2u);        // 快照上界 = 2

    const int second[]{3, 4};
    ASSERT_EQ(q.write(second, 2), 2u);
    q.flush();
    std::array<int, 4> out{};
    EXPECT_EQ(q.read(out.data(), out.size()), 2u);   // 旧窗口只给前两个
    EXPECT_EQ(out[0], 1);
    EXPECT_EQ(out[1], 2);
    ASSERT_EQ(q.prefetch(), 2u);        // 刷新后看到后两个
    EXPECT_EQ(q.read(out.data(), out.size()), 2u);
    EXPECT_EQ(out[0], 3);
    EXPECT_EQ(out[1], 4);
}

TEST(Bulk, ReadDoesNotFreeSlotsUntilRelease) {
    IntQueue q;
    const int src[]{1, 2, 3, 4};
    ASSERT_EQ(q.write(src, 4), 4u);
    EXPECT_EQ(q.write_available(), 0u);
    q.flush();
    ASSERT_EQ(q.prefetch(), 4u);
    int out[2]{};
    ASSERT_EQ(q.read(out, 2), 2u);
    EXPECT_EQ(q.write_available(), 0u);   // 读了但没归还
    q.release();
    EXPECT_EQ(q.write_available(), 2u);
}

// discard：跳过窗口内的元素，不复制出去，但同样要 release 才归还空间。
// 非平凡析构但可 noexcept 拷贝：用于验证 discard 是否销毁槽内对象。
struct Counted {
    int value;
    static inline int destroyed = 0;
    explicit Counted(int v) noexcept : value(v) {}
    Counted(const Counted&) noexcept = default;
    ~Counted() noexcept { ++destroyed; }
};

TEST(Bulk, DiscardSkipsWithoutCopyingAndFreesOnlyOnRelease) {
    IntQueue q;
    const int src[]{1, 2, 3, 4};
    ASSERT_EQ(q.write(src, 4), 4u);
    q.flush();
    ASSERT_EQ(q.prefetch(), 4u);
    EXPECT_EQ(q.discard(0), 0u);
    EXPECT_EQ(q.discard(2), 2u);        // 跳过前两个
    int out[2]{};
    ASSERT_EQ(q.read(out, 2), 2u);      // 剩下的仍可读
    EXPECT_EQ(out[0], 3);
    EXPECT_EQ(out[1], 4);
    EXPECT_EQ(q.write_available(), 0u); // 还没 release
    q.release();
    EXPECT_EQ(q.write_available(), 4u);
    EXPECT_EQ(q.discard(1), 0u);        // 窗口已空
}

TEST(Bulk, DiscardDestroysNonTrivialElements) {
    spsc::spate<Counted, 4> q;
    const Counted value{9};
    ASSERT_EQ(q.write(&value, 1), 1u);
    q.flush();
    ASSERT_EQ(q.prefetch(), 1u);
    const auto before = Counted::destroyed;
    EXPECT_EQ(q.discard(1), 1u);
    EXPECT_EQ(Counted::destroyed, before + 1);
    q.release();
}

// move_write：从非 const 源移动构造，源元素被移空。
TEST(Bulk, MoveWriteTransfersOwnershipFromTheSource) {
    spsc::spate<std::unique_ptr<int>, 4> q;
    std::unique_ptr<int> src[2] = {std::make_unique<int>(1), std::make_unique<int>(2)};
    ASSERT_EQ(q.move_write(src, 2), 2u);
    EXPECT_EQ(src[0], nullptr);
    EXPECT_EQ(src[1], nullptr);
    q.flush();
    ASSERT_EQ(q.prefetch(), 2u);
    std::unique_ptr<int> out[2];
    ASSERT_EQ(q.read(out, 2), 2u);    // read 走移动赋值
    EXPECT_EQ(*out[0], 1);
    EXPECT_EQ(*out[1], 2);
    q.release();
}

// copy_read：即使类型可移动，也强制走拷贝赋值。
TEST(Bulk, CopyReadForcesCopyAssignment) {
    spsc::spate<AssignProbe<true>, 4> q;
    AssignProbe<true> in{};
    in.value = 7;
    ASSERT_EQ(q.write(&in, 1), 1u);
    q.flush();
    ASSERT_EQ(q.prefetch(), 1u);
    AssignProbe<true> out{};
    ASSERT_EQ(q.copy_read(&out, 1), 1u);
    EXPECT_FALSE(out.used_move);       // 明确走拷贝
    EXPECT_EQ(out.value, 7);
    q.release();
}

TEST(Bulk, FlushAndReleaseAreIdempotent) {
    IntQueue q;
    const int src[]{5, 6};
    ASSERT_EQ(q.write(src, 2), 2u);
    q.flush();
    q.flush();                            // 无新进展，不重复发布
    EXPECT_EQ(q.prefetch(), 2u);
    int out[2]{};
    ASSERT_EQ(q.read(out, 2), 2u);
    q.release();
    q.release();
    EXPECT_EQ(q.write_available(), 4u);
    q.flush();                            // 已发布位置不变
    EXPECT_EQ(q.prefetch(), 0u);
}

TEST(Bulk, AllSlotsUsableAndPartialTransfersPreserveTail) {
    IntQueue q;
    const std::array src{0, 1, 2, 3, 4, 5};
    std::array<int, 5> out{};
    ASSERT_EQ(q.write(src.data(), src.size()), q.capacity());
    EXPECT_EQ(q.write(src.data() + 4, 2), 0u);
    q.flush();
    ASSERT_EQ(q.prefetch(), q.capacity());
    ASSERT_EQ(q.read(out.data(), 2), 2u);
    q.release();
    ASSERT_EQ(q.write(src.data() + 4, 2), 2u);   // 归还后才有空间
    q.flush();
    out.fill(-1);
    ASSERT_EQ(q.prefetch(), 4u);
    ASSERT_EQ(q.read(out.data(), out.size()), 4u);
    q.release();
    EXPECT_EQ(out, (std::array<int, 5>{2, 3, 4, 5, -1}));
}

TEST(Bulk, CopiesAcrossRingEndInBothDirections) {
    spsc::spate<std::uint64_t, 8> q;
    const std::array<std::uint64_t, 6> prefix{10, 11, 12, 13, 14, 15};
    std::array<std::uint64_t, 6> out{};
    ASSERT_EQ(q.write(prefix.data(), prefix.size()), prefix.size());
    q.flush();
    ASSERT_EQ(q.prefetch(), prefix.size());
    ASSERT_EQ(q.read(out.data(), out.size()), out.size());
    q.release();
    EXPECT_EQ(out, prefix);

    const std::array<std::uint64_t, 5> next{20, 21, 22, 23, 24};
    ASSERT_EQ(q.write(next.data(), next.size()), next.size());
    q.flush();
    out.fill(99);
    ASSERT_EQ(q.prefetch(), next.size());
    ASSERT_EQ(q.read(out.data(), next.size()), next.size());
    q.release();
    EXPECT_EQ(out, (std::array<std::uint64_t, 6>{20, 21, 22, 23, 24, 99}));
}

TEST(Bulk, NonTrivialCopyInAndSelectedAssignmentOut) {
    const auto run = []<bool NoThrowMove>() {
        using Item = AssignProbe<NoThrowMove>;
        spsc::spate<Item, 2> q;
        const std::array input{Item{6}, Item{7}};
        std::array<Item, 2> out{Item{}, Item{}};
        ASSERT_EQ(q.write(input.data(), input.size()), 2u);
        q.flush();
        ASSERT_EQ(q.prefetch(), 2u);
        ASSERT_EQ(q.read(out.data(), out.size()), 2u);
        q.release();
        EXPECT_EQ(out[0].value, 6);
        EXPECT_EQ(out[1].value, 7);
        EXPECT_EQ(out[0].used_move, NoThrowMove);
        EXPECT_EQ(out[1].used_move, NoThrowMove);
        EXPECT_FALSE(out[0].used_mutable_copy);
        EXPECT_FALSE(out[1].used_mutable_copy);

        Item single{8};
        ASSERT_EQ(q.write(&single, 1), 1u);
        q.flush();
        ASSERT_EQ(q.prefetch(), 1u);
        ASSERT_EQ(q.read(&out[0], 1), 1u);
        q.release();
        EXPECT_EQ(out[0].value, 8);
        EXPECT_FALSE(out[0].used_mutable_copy);
    };
    run.template operator()<true>();
    run.template operator()<false>();
}

TEST(Bulk, FactoryRunsOnlyForAdmittedSlotsAndRestartsIndex) {
    ImmovableQueue q;
    int next = 10;
    std::array<std::size_t, 8> indices{};
    std::size_t calls = 0;
    auto factory = [&](std::size_t i) noexcept {
        if (calls < indices.size()) indices[calls] = i;
        ++calls;
        return Immovable{next + static_cast<int>(i)};
    };
    ASSERT_EQ(q.write(factory, 2), 2u);
    EXPECT_EQ(calls, 2u);
    EXPECT_EQ(indices[0], 0u);
    EXPECT_EQ(indices[1], 1u);

    ASSERT_EQ(q.write(factory, 9), 2u);      // 只剩两格
    EXPECT_EQ(calls, 4u);
    EXPECT_EQ(indices[2], 0u);                // 本次调用重新从 0 计数
    EXPECT_EQ(indices[3], 1u);
    EXPECT_EQ(q.write(factory, 1), 0u);      // 本地已满：不调用工厂
    EXPECT_EQ(calls, 4u);
}

TEST(Bulk, FullQueueDoesNotInvokeTheFactory) {
    spsc::spate<int, 2> q;
    const int payload[]{1, 2};
    ASSERT_EQ(q.write(payload, 2), 2u);

    int calls = 0;
    EXPECT_EQ(q.write([&](std::size_t i) noexcept {
        ++calls;
        return static_cast<int>(i);
    }, 1), 0u);
    EXPECT_EQ(calls, 0);
}


// ======================= InPlace：原位构造与原位处理 =======================
TEST(InPlace, ImmovableObjectsDestroyedOnceIncludingUnconsumedWrap) {
    int destroyed = 0;
    {
        spsc::spate<Immovable, 2> q;
        for (int i = 0; i < 10; ++i) {
    ASSERT_EQ(q.write([&](std::size_t) noexcept { return Immovable{i, &destroyed}; }, 1),
              1u);
            q.flush();
            ASSERT_EQ(q.prefetch(), 1u);
            int seen = -1;
            const auto n = q.read([&](Immovable& item) noexcept { seen = item.value; }, 1);
            ASSERT_EQ(n, 1u);
            q.release();
            EXPECT_EQ(seen, i);
            EXPECT_EQ(destroyed, i + 1);
        }
        ASSERT_EQ(q.write([&](std::size_t) noexcept { return Immovable{99, &destroyed}; }, 1), 1u);
        q.flush();
        EXPECT_EQ(destroyed, 10);
    }
    EXPECT_EQ(destroyed, 11);   // 未消费的一个由队列析构清理
}

TEST(InPlace, TrivialCopyWithoutTrivialCopyConstructorUsesFactoryAndRead) {
    ExplicitQueue q;
    auto factory = [](std::size_t i) noexcept { return ExplicitLifetime{static_cast<int>(i) + 1}; };
    ASSERT_EQ(q.write(factory, 2), 2u);
    q.flush();
    ASSERT_EQ(q.prefetch(), 2u);
    std::array<ExplicitLifetime, 2> out{ExplicitLifetime{0}, ExplicitLifetime{0}};
    ASSERT_EQ(q.read(out.data(), out.size()), 2u);   // 可平凡复制，读出走 memcpy
    q.release();
    EXPECT_EQ(out[0].value, 1);
    EXPECT_EQ(out[1].value, 2);
}

TEST(InPlace, OveralignedTypeRoundTrips) {
    spsc::spate<Overaligned, 2> q;
    ASSERT_EQ(q.write([](std::size_t i) noexcept { return Overaligned{static_cast<int>(i) + 7}; },
                      2),
              2u);
    q.flush();
    ASSERT_EQ(q.prefetch(), 2u);
    std::array<Overaligned, 2> out{Overaligned{0}, Overaligned{0}};
    ASSERT_EQ(q.read([&](Overaligned& item) noexcept {
        const auto index = static_cast<std::size_t>(item.value - 7);
        ASSERT_LT(index, out.size());
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(&item) % alignof(Overaligned), 0u);
        out[index] = Overaligned{item.value};
    }, 2), 2u);
    q.release();
    EXPECT_EQ(out[0].value, 7);
    EXPECT_EQ(out[1].value, 8);
}

TEST(InPlace, NonTrivialBatchesDestroyExactlyWhatWasConstructed) {
    Tracked::reset();
    {
        TrackedQueue q;
        ASSERT_EQ(q.write([](std::size_t i) noexcept {
            return Tracked{"item" + std::to_string(i)};
        }, 3), 3u);
        q.flush();
        EXPECT_EQ(Tracked::live, 3);
        ASSERT_EQ(q.prefetch(), 3u);
        std::array<Tracked, 2> out{Tracked{}, Tracked{}};
        ASSERT_EQ(q.read(out.data(), out.size()), 2u);
        q.release();
        EXPECT_EQ(out[0].name, "item0");
        EXPECT_EQ(out[1].name, "item1");
        EXPECT_EQ(Tracked::destroyed, 2);
    }
    EXPECT_EQ(Tracked::live, 0);
    EXPECT_EQ(Tracked::double_destroy, 0);
}

// ======================= Close：关闭、finished 与近似长度 =======================
TEST(Close, OpenEmptyIsNotFinishedButClosedEmptyIs) {
    IntQueue q;
    EXPECT_FALSE(q.finished());
    q.close();
    EXPECT_TRUE(q.finished());
    q.close();                 // 幂等
    EXPECT_TRUE(q.finished());
}

TEST(Close, ClosePublishesLocalWrites) {
    IntQueue q;
    const int payload[]{17, 18};
    ASSERT_EQ(q.write(payload, 2), 2u);
    EXPECT_EQ(q.prefetch(), 0u);
    q.close();                 // close = flush + 关闭
    EXPECT_FALSE(q.finished());
    ASSERT_EQ(q.prefetch(), 2u);
    int out = 0;
    ASSERT_EQ(q.read(&out, 1), 1u);
    q.release();
    EXPECT_EQ(out, 17);
    EXPECT_FALSE(q.finished());
    ASSERT_EQ(q.read(&out, 1), 1u);
    q.release();
    EXPECT_EQ(out, 18);
    EXPECT_TRUE(q.finished());
}

TEST(Close, EmptySnapshotBeforeFinalPublicationStillSeesTheLastBatch) {
    IntQueue q;
    std::latch snapshot{1};
    bool pushed = false;
    std::thread producer([&] {
        snapshot.wait();
        const int value = 42;
        pushed = q.write(&value, 1) == 1;
        q.close();
    });

    EXPECT_EQ(q.prefetch(), 0u);
    snapshot.count_down();
    producer.join();
    ASSERT_TRUE(pushed);
    EXPECT_FALSE(q.finished());
    int out = 0;
    ASSERT_EQ(q.prefetch(), 1u);
    ASSERT_EQ(q.read(&out, 1), 1u);
    EXPECT_EQ(out, 42);
    q.release();
    EXPECT_TRUE(q.finished());
}

TEST(Close, StopRequestIsNotASubstituteForClose) {
    IntQueue q;
    const int value = 17;
    ASSERT_EQ(q.write(&value, 1), 1u);
    q.flush();
    EXPECT_FALSE(q.stop_requested());
    q.request_stop();
    EXPECT_TRUE(q.stop_requested());
    EXPECT_FALSE(q.finished());
    q.close();
    EXPECT_FALSE(q.finished());
    ASSERT_EQ(q.prefetch(), 1u);
    int out = 0;
    ASSERT_EQ(q.read(&out, 1), 1u);
    q.release();
    EXPECT_TRUE(q.finished());
}

TEST(Close, SizeApproximatesPublishedMinusReleased) {
    IntQueue q;
    const int payload[]{1, 2, 3};
    ASSERT_EQ(q.write(payload, 3), 3u);
    EXPECT_EQ(q.size(), 0u);            // 未发布
    q.flush();
    EXPECT_EQ(q.size(), 3u);
    ASSERT_EQ(q.prefetch(), 3u);
    int out[3]{};
    ASSERT_EQ(q.read(out, 3), 3u);
    EXPECT_EQ(q.size(), 3u);            // 读了但未归还
    q.release();
    EXPECT_EQ(q.size(), 0u);
}


// ======================= Wait：阻塞等待、超时与自动交接 =======================
// wait_*_until：绝对时间点，循环调用不累积计时误差。
TEST(Wait, UntilDeadlineExpiredReturnsZeroWithoutProgress) {
    IntQueue q;
    int out = 0;
    const auto past = IntQueue::clock::now() - std::chrono::milliseconds(1);
    EXPECT_EQ(q.wait_read_until(&out, 1, past), 0u);   // 空且未关闭

    const int src[]{1, 2, 3, 4};
    ASSERT_EQ(q.write(src, 4), 4u);
    q.flush();
    EXPECT_EQ(q.wait_write_until(src, 1, past), 0u);   // 满且未归还
}

TEST(Wait, UntilDeadlineInTheFutureCompletesOnceThePeerMoves) {
    IntQueue q;
    const auto future = IntQueue::clock::now() + std::chrono::seconds(1);
    const int src[]{7, 8};
    EXPECT_EQ(q.wait_write_until(src, 2, future), 2u);
    int out[2]{};
    EXPECT_EQ(q.wait_read_until(out, 2, future), 2u);
    EXPECT_EQ(out[0], 7);
    EXPECT_EQ(out[1], 8);
    q.release();
}

TEST(Wait, ZeroLimitReturnsImmediatelyWhenFull) {
    IntQueue q;
    const std::array<int, 4> src{1, 2, 3, 4};
    ASSERT_EQ(q.write(src.data(), src.size()), 4u);
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(q.wait_write_time(src.data(), 1, std::chrono::milliseconds{0}), 0u);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    EXPECT_LT(elapsed_ms, 100);
}

TEST(Wait, ZeroLimitReturnsImmediatelyWhenEmpty) {
    IntQueue q;
    int out = -1;
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(q.wait_read_time(&out, 1, std::chrono::milliseconds{0}), 0u);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    EXPECT_LT(elapsed_ms, 100);
    EXPECT_EQ(out, -1);
}

TEST(Wait, FiniteLimitTimesOutWithoutProgress) {
    IntQueue q;
    const std::array<int, 4> src{1, 2, 3, 4};
    ASSERT_EQ(q.write(src.data(), src.size()), 4u);
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(q.wait_write_time(src.data(), 1, std::chrono::milliseconds{20}), 0u);
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    EXPECT_GE(elapsed_ms, 10);

    std::array<int, 4> out{};
    q.flush();
    ASSERT_EQ(q.prefetch(), 4u);
    ASSERT_EQ(q.read(out.data(), out.size()), 4u);
    q.release();
    const auto start_read = std::chrono::steady_clock::now();
    EXPECT_EQ(q.wait_read_time(out.data(), 1, std::chrono::milliseconds{20}), 0u);   // 未关闭、无数据
    const auto read_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start_read).count();
    EXPECT_GE(read_ms, 10);
}

TEST(Wait, WaitWriteCompletesWhenTheConsumerReleases) {
    IntQueue q;
    const std::array<int, 4> src{1, 2, 3, 4};
    ASSERT_EQ(q.write(src.data(), src.size()), 4u);
    q.flush();
    ASSERT_EQ(q.prefetch(), 4u);

    std::latch waiting{1};
    std::size_t accepted = 0;
    const int extra = 5;
    std::thread producer([&] {
        waiting.count_down();
        accepted = q.wait_write(&extra, 2);
    });
    waiting.wait();

    int out = 0;
    ASSERT_EQ(q.read(&out, 1), 1u);     // 读走一个
    q.release();                        // 归还一个槽，唤醒生产者
    producer.join();
    EXPECT_EQ(accepted, 1u);            // 只有一个空位
    EXPECT_EQ(q.prefetch(), 4u);        // wait_write 自动发布第 5 个
    std::array<int, 4> rest{};
    ASSERT_EQ(q.read(rest.data(), rest.size()), 4u);
    q.release();
    EXPECT_EQ(rest, (std::array<int, 4>{2, 3, 4, 5}));
}

TEST(Wait, WaitWriteFlushesStagedDataBeforeWaiting) {
    IntQueue q;
    const int staged[]{1, 2, 3, 4};
    ASSERT_EQ(q.write(staged, 4), 4u);   // 本地满，尚未发布
    EXPECT_EQ(q.prefetch(), 0u);

    std::latch started{1};
    std::size_t accepted = 0;
    const int extra = 5;
    std::thread producer([&] {
        started.count_down();
        accepted = q.wait_write(&extra, 1);
    });
    started.wait();

    // wait_write 在等待空间时会 flush，让消费者看到本地数据
    std::size_t visible = 0;
    for (int i = 0; i < 200000 && visible == 0; ++i) visible = q.prefetch();
    ASSERT_EQ(visible, 4u);

    std::array<int, 4> out{};
    ASSERT_EQ(q.read(out.data(), out.size()), 4u);
    q.release();
    producer.join();
    EXPECT_EQ(accepted, 1u);
}

TEST(Wait, WaitReadCompletesWhenTheProducerPublishes) {
    IntQueue q;
    std::latch waiting{1};
    int out = -1;
    std::size_t got = 0;
    std::thread consumer([&] {
        waiting.count_down();
        got = q.wait_read(&out, 1);
    });
    waiting.wait();

    const int value = 42;
    ASSERT_EQ(q.write(&value, 1), 1u);
    q.flush();
    consumer.join();
    EXPECT_EQ(got, 1u);
    EXPECT_EQ(out, 42);
    EXPECT_EQ(q.write_available(), 4u);   // wait_read 自动归还
}

TEST(Wait, ConsumerStopUnblocksWaitWrite) {
    IntQueue q;
    const std::array<int, 4> src{1, 2, 3, 4};
    ASSERT_EQ(q.write(src.data(), src.size()), 4u);
    q.request_stop();

    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(q.wait_write(src.data(), 1), 0u);
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    EXPECT_LT(elapsed_ms, 500);
}

TEST(Wait, ProducerCloseUnblocksWaitRead) {
    IntQueue q;
    q.close();
    int out = 0;
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(q.wait_read(&out, 1), 0u);
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    EXPECT_LT(elapsed_ms, 500);
}

TEST(Wait, CallbacksAreNotInvokedWhileWaiting) {
    IntQueue q;
    const std::array<int, 4> src{1, 2, 3, 4};
    ASSERT_EQ(q.write(src.data(), src.size()), 4u);
    q.flush();

    int calls = 0;
    EXPECT_EQ(q.wait_write_time([&](std::size_t i) noexcept {
        ++calls;
        return static_cast<int>(i);
    }, 1, std::chrono::milliseconds{10}), 0u);
    EXPECT_EQ(calls, 0);

    std::array<int, 4> out{};
    ASSERT_EQ(q.prefetch(), 4u);
    ASSERT_EQ(q.read(out.data(), out.size()), 4u);
    q.release();
    EXPECT_EQ(q.wait_read_time([&](int&) noexcept { ++calls; }, 1, std::chrono::milliseconds{10}),
              0u);
    EXPECT_EQ(calls, 0);
}

TEST(Wait, WaitWriteTimeAcceptsAPartialBatchAndPublishes) {
    IntQueue q;
    const std::array<int, 4> src{1, 2, 3, 4};
    ASSERT_EQ(q.write(src.data(), 3), 3u);
    EXPECT_EQ(q.wait_write_time(src.data(), 4, std::chrono::milliseconds{20}), 1u);
    EXPECT_EQ(q.write_available(), 0u);
    EXPECT_EQ(q.prefetch(), 4u);
}

TEST(Wait, WaitReadTimeAcceptsAPartialBatchAndReleases) {
    IntQueue q;
    const int payload[]{9, 10};
    ASSERT_EQ(q.write(payload, 2), 2u);
    q.flush();
    std::array<int, 4> out{};
    EXPECT_EQ(q.wait_read(out.data(), out.size()), 2u);
    EXPECT_EQ(out[0], 9);
    EXPECT_EQ(out[1], 10);
    EXPECT_EQ(q.write_available(), 4u);
}

TEST(Wait, WaitWriteFactoryCompletesPartialConstruction) {
    IntQueue q;
    const int payload[]{1, 2, 3};
    ASSERT_EQ(q.write(payload, 3), 3u);
    EXPECT_EQ(q.wait_write([](std::size_t i) noexcept { return 60 + static_cast<int>(i); }, 4), 1u);
    ASSERT_EQ(q.prefetch(), 4u);
    std::array<int, 4> out{};
    ASSERT_EQ(q.read(out.data(), out.size()), 4u);
    q.release();
    EXPECT_EQ(out[3], 60);
}

TEST(Wait, StopFromTheConsumerThreadInterruptsAnInfiniteWaitWrite) {
    IntQueue q;
    const std::array<int, 4> src{1, 2, 3, 4};
    ASSERT_EQ(q.write(src.data(), src.size()), 4u);

    std::latch waiting{1};
    std::size_t accepted = 1;
    std::thread producer([&] {
        waiting.count_down();
        accepted = q.wait_write(src.data(), 1);
    });
    waiting.wait();
    q.request_stop();
    producer.join();
    EXPECT_EQ(accepted, 0u);
}


// ======================= Randomized：五操作与 FIFO 模型差分 =======================
TEST(Randomized, WriteFlushReadReleaseMatchFifoModel) {
    spsc::spate<int, 8> q;
    std::deque<int> items;      // 已发布、未被读取
    std::deque<int> staged;     // 本地已写、未发布
    std::size_t published = 0;
    std::size_t cursor = 0;
    std::size_t released = 0;
    std::size_t window = 0;
    int next = 0;
    std::mt19937 rng(20240501);
    std::array<int, 16> buffer{};

    for (int step = 0; step < 20000; ++step) {
        const auto want = static_cast<std::size_t>(rng() % 5);
        switch (rng() % 6) {
        case 0: {
            const std::size_t local = published + staged.size();
            const std::size_t free = 8 - (local - released);
            const auto expect = std::min(want, free);
            const auto n = q.write([&](std::size_t i) noexcept {
                return next + static_cast<int>(i);
            }, want);
            ASSERT_EQ(n, expect);
            for (std::size_t i = 0; i < n; ++i) staged.push_back(next + static_cast<int>(i));
            next += static_cast<int>(n);
            break;
        }
        case 1: {
            const std::size_t local = published + staged.size();
            const std::size_t free = 8 - (local - released);
            const auto expect = std::min(want, free);
            for (std::size_t i = 0; i < want; ++i) buffer[i] = next + static_cast<int>(i);
            const auto n = q.write(buffer.data(), want);
            ASSERT_EQ(n, expect);
            for (std::size_t i = 0; i < n; ++i) staged.push_back(next + static_cast<int>(i));
            next += static_cast<int>(n);
            break;
        }
        case 2: {
            q.flush();
            for (int value : staged) items.push_back(value);
            published += staged.size();
            staged.clear();
            break;
        }
        case 3: {
            window = q.prefetch() + cursor;
            ASSERT_EQ(window, published);
            break;
        }
        case 4: {
            const std::size_t ready = window - cursor;
            const auto expect = std::min(want, ready);
            const auto n = q.read(buffer.data(), want);
            ASSERT_EQ(n, expect);
            for (std::size_t i = 0; i < n; ++i) {
                ASSERT_FALSE(items.empty());
                EXPECT_EQ(buffer[i], items.front());
                items.pop_front();
            }
            cursor += n;
            break;
        }
        default: {
            const std::size_t ready = window - cursor;
            const auto expect = std::min(want, ready);
            const auto n = q.read([&](int& value) noexcept {
                ASSERT_FALSE(items.empty());
                EXPECT_EQ(value, items.front());
                items.pop_front();
            }, want);
            ASSERT_EQ(n, expect);
            cursor += n;
            break;
        }
        case 5: {
            q.release();
            released = cursor;
            break;
        }
        }
    }

    q.flush();
    for (int value : staged) items.push_back(value);
    published += staged.size();
    staged.clear();

    q.close();
    for (;;) {
        const auto n = q.prefetch();
        if (n == 0) break;
        ASSERT_EQ(q.read(buffer.data(), buffer.size()), n);
        for (std::size_t i = 0; i < n; ++i) {
            ASSERT_FALSE(items.empty());
            EXPECT_EQ(buffer[i], items.front());
            items.pop_front();
        }
        cursor += n;
        q.release();
        released = cursor;
    }
    EXPECT_TRUE(items.empty());
    EXPECT_EQ(cursor, published);
    EXPECT_TRUE(q.finished());
}

// ======================= Threaded：双线程与批末交接 =======================
template <std::size_t Cap, bool UseFactory, bool UseVisitor>
void run_threaded_stream(std::size_t write_batch, std::size_t read_batch) {
    spsc::spate<std::uint64_t, Cap> q;
    constexpr std::uint64_t total = 20000;
    std::atomic<std::uint64_t> consumed{0};
    bool ordered = true;

    std::thread consumer([&] {
        std::uint64_t expect = 0;
        std::array<std::uint64_t, 64> buffer{};
        for (;;) {
            const auto ready = q.prefetch();
            std::size_t n = 0;
            if (ready != 0) {
                if constexpr (UseVisitor) {
                    n = q.read([&](std::uint64_t& value) noexcept {
                        if (value != expect) ordered = false;
                        ++expect;
                    }, std::min(read_batch, ready));
                } else {
                    n = q.read(buffer.data(), std::min(read_batch, buffer.size()));
                    for (std::size_t i = 0; i < n; ++i) {
                        if (buffer[i] != expect) ordered = false;
                        ++expect;
                    }
                }
                q.release();
                consumed.store(expect, std::memory_order_relaxed);
                continue;
            }
            if (q.finished()) break;
            std::this_thread::yield();
        }
    });

    std::array<std::uint64_t, 64> buffer{};
    for (std::uint64_t sent = 0; sent < total;) {
        const auto want = std::min<std::uint64_t>(write_batch, total - sent);
        std::size_t n = 0;
        if constexpr (UseFactory) {
            n = q.write([&](std::size_t i) noexcept { return sent + i; }, want);
        } else {
            for (std::size_t i = 0; i < want; ++i) buffer[i] = sent + i;
            n = q.write(buffer.data(), want);
        }
        if (n != 0) q.flush();
        sent += n;
        if (n == 0) std::this_thread::yield();
    }
    q.close();
    consumer.join();

    EXPECT_TRUE(ordered);
    EXPECT_EQ(consumed.load(), total);
}

TEST(Threaded, CopyBatchesPreserveOrderAndPayload) {
    run_threaded_stream<64, false, false>(33, 17);
}
TEST(Threaded, FactoryBatchesPreserveOrderAndPayload) {
    run_threaded_stream<16, true, true>(39, 31);
}
TEST(Threaded, CopyWriteAndVisitorReadCanBeMixed) { run_threaded_stream<64, false, true>(17, 21); }
TEST(Threaded, FactoryWriteAndCopyReadCanBeMixed) { run_threaded_stream<64, true, false>(1, 1); }

// 浸泡：持续批量传输直到消费者用完预算并主动停止，覆盖 stop/close 与批末边界的交错。
// 在 TSan 下运行能放大罕见交错，因此这里刻意跑满一个固定预算而不是几条消息。
TEST(Threaded, SoakUntilConsumerStopsThenShutdown) {
    spsc::spate<std::uint64_t, 1024> q;
    constexpr std::uint64_t kBudget = 200000;
    std::atomic<std::uint64_t> consumed{0};
    std::atomic<bool> bad{false};

    std::thread consumer([&] {
        std::array<std::uint64_t, 256> batch{};
        std::uint64_t expect = 0;
        while (expect < kBudget) {
            if (q.prefetch() == 0) {
                if (q.finished()) return;
                std::this_thread::yield();
                continue;
            }
            const auto want = std::min<std::size_t>(batch.size(), kBudget - expect);
            const auto n = q.read(batch.data(), want);
            for (std::size_t i = 0; i < n; ++i) {
                if (batch[i] != expect + i) bad = true;
            }
            expect += n;
            consumed.store(expect, std::memory_order_relaxed);
            q.release();
        }
        q.request_stop();
    });

    std::array<std::uint64_t, 256> batch{};
    std::uint64_t next = 0;
    while (!q.stop_requested()) {
        const auto want = std::min<std::size_t>(batch.size(), 1000000 - next);
        for (std::size_t i = 0; i < want; ++i) batch[i] = next + i;
        const auto n = q.write(batch.data(), want);
        if (n != 0) q.flush();
        next += n;
        if (n == 0) std::this_thread::yield();
    }
    q.close();
    consumer.join();

    EXPECT_FALSE(bad.load());
    EXPECT_EQ(consumed.load(), kBudget);
}

TEST(Threaded, ProducerBatchIsInvisibleUntilFlush) {
    spsc::spate<int, 8> q;
    std::latch entered{1};
    std::latch resume{1};
    std::size_t produced = 0;
    std::thread producer([&] {
        produced = q.write([&](std::size_t i) noexcept {
            if (i == 1) {
                entered.count_down();
                resume.wait();
            }
            return 10 + static_cast<int>(i);
        }, 2);
        q.flush();
    });

    entered.wait();
    std::array<int, 2> out{};
    EXPECT_EQ(q.prefetch(), 0u);   // 尚未 flush
    resume.count_down();
    producer.join();

    EXPECT_EQ(produced, 2u);
    ASSERT_EQ(q.prefetch(), 2u);
    ASSERT_EQ(q.read(out.data(), out.size()), 2u);
    q.release();
    EXPECT_EQ(out[0], 10);
    EXPECT_EQ(out[1], 11);
}

TEST(Threaded, ConsumerBatchHoldsSlotsUntilRelease) {
    spsc::spate<int, 2> q;
    const std::array<int, 2> src{5, 6};
    ASSERT_EQ(q.write(src.data(), src.size()), 2u);
    q.flush();
    ASSERT_EQ(q.prefetch(), 2u);

    std::latch entered{1};
    std::latch resume{1};
    std::size_t consumed = 0;
    std::thread consumer([&] {
        int calls = 0;
        consumed = q.read([&](int&) noexcept {
            if (calls++ == 0) entered.count_down();
            resume.wait();
        }, 2);
    });

    entered.wait();
    EXPECT_EQ(q.write_available(), 0u);   // 读了但未 release
    resume.count_down();
    consumer.join();

    EXPECT_EQ(consumed, 2u);
    EXPECT_EQ(q.write_available(), 0u);   // read 不归还
    q.release();
    EXPECT_EQ(q.write_available(), 2u);
}

TEST(Threaded, ConsumerStopUnblocksAFullQueueProducer) {
    IntQueue q;
    const std::array<int, 4> src{1, 2, 3, 4};
    bool reached_capacity = false;
    bool observed_stop = false;

    std::latch full{1};
    std::thread producer([&] {
        reached_capacity = q.write(src.data(), src.size()) == src.size();
        full.count_down();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (!(observed_stop = q.stop_requested()) &&
           std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        q.close();
    });

    full.wait();
    q.request_stop();
    producer.join();

    EXPECT_TRUE(reached_capacity);
    EXPECT_TRUE(observed_stop);
    EXPECT_FALSE(q.finished());
    ASSERT_EQ(q.prefetch(), 4u);
    EXPECT_EQ(q.read([](int&) noexcept {}, 4), 4u);
    q.release();
    EXPECT_TRUE(q.finished());
}

} // namespace

// 自带 main：不依赖 gtest_main，避免不同工具链下缺少入口。
int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}