// spsc_ring_test.cpp — spsc::ring_buffer 的核心语义测试。
//
// 只覆盖新库“最小核心”的契约：单写单读、FIFO、精确容量、移动语义、
// 载荷约束、分配器、析构清理、并发完整性、观测接口。
// 已删除的批量 / 零拷贝 / 认领 / 阻塞等待不再有对应用例。

#include <frb/spsc_ring.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

namespace {

using spsc::ring_buffer;
using spsc::size_type;

// ---------------------------------------------------------------- 工具

struct tracker {
    static inline int live = 0;
    int value = 0;
    tracker() { ++live; }
    explicit tracker(int v) : value(v) { ++live; }
    tracker(const tracker& o) : value(o.value) { ++live; }
    tracker(tracker&& o) noexcept : value(o.value) { ++live; }
    tracker& operator=(const tracker&) = default;
    tracker& operator=(tracker&&) noexcept = default;
    ~tracker() { --live; }
};

struct alignas(64) over_aligned_64 {
    std::uint64_t v[4] = {1, 2, 3, 4};
};

struct alignas(256) over_aligned_256 {
    std::uint64_t v[4] = {5, 6, 7, 8};
};

// 计数分配器：只统计 allocate / deallocate 次数。
std::atomic<int> g_allocations{0};
std::atomic<int> g_deallocations{0};

template <class T>
struct counting_allocator {
    using value_type = T;

    counting_allocator() = default;
    template <class U>
    counting_allocator(const counting_allocator<U>&) noexcept {}

    T* allocate(std::size_t n) {
        ++g_allocations;
        return std::allocator<T>{}.allocate(n);
    }
    void deallocate(T* p, std::size_t n) noexcept {
        ++g_deallocations;
        std::allocator<T>{}.deallocate(p, n);
    }

    template <class U>
    bool operator==(const counting_allocator<U>&) const noexcept {
        return true;
    }
};

} // namespace

// ---------------------------------------------------------------- 基本往返

TEST(SpscRing, StaticSplitRoundTrip) {
    auto [feed, drain] = ring_buffer<int>::split(4);
    EXPECT_EQ(feed.capacity(), 4u);
    EXPECT_TRUE(feed.empty());

    EXPECT_TRUE(feed.try_push(7));
    int out = 0;
    EXPECT_TRUE(drain.try_pop(out));
    EXPECT_EQ(out, 7);
    EXPECT_TRUE(drain.empty());
}

TEST(SpscRing, InstanceSplitLeavesEmptyShell) {
    ring_buffer<int> ring(8);
    EXPECT_EQ(ring.capacity(), 8u);

    auto [feed, drain] = std::move(ring).split();
    EXPECT_EQ(ring.capacity(), 0u);

    EXPECT_TRUE(feed.try_push(1));
    int out = 0;
    EXPECT_TRUE(drain.try_pop(out));
    EXPECT_EQ(out, 1);
}

TEST(SpscRing, ExactArbitraryCapacity) {
    for (size_type cap : {1u, 2u, 3u, 7u, 100u, 1024u, 1025u, 3000u}) {
        auto [feed, drain] = ring_buffer<int>::split(cap);
        EXPECT_EQ(feed.capacity(), cap) << "cap=" << cap;
        for (size_type i = 0; i < cap; ++i) {
            EXPECT_TRUE(feed.try_push(static_cast<int>(i))) << "cap=" << cap << " i=" << i;
        }
        EXPECT_FALSE(feed.try_push(-1)) << "cap=" << cap;
        for (size_type i = 0; i < cap; ++i) {
            int out = -1;
            EXPECT_TRUE(drain.try_pop(out));
            EXPECT_EQ(out, static_cast<int>(i));
        }
        EXPECT_TRUE(drain.empty());
    }
}

TEST(SpscRing, FifoAndWrapAtNonPowerOfTwoCapacity) {
    auto [feed, drain] = ring_buffer<int>::split(3);
    int next_push = 0;
    int next_pop  = 0;

    for (int round = 0; round < 10; ++round) {
        for (int k = 0; k < 2; ++k) {
            ASSERT_TRUE(feed.try_push(next_push));
            ++next_push;
        }
        for (int k = 0; k < 2; ++k) {
            int out = -1;
            ASSERT_TRUE(drain.try_pop(out));
            EXPECT_EQ(out, next_pop);
            ++next_pop;
        }
    }
}

TEST(SpscRing, CapacityOne) {
    auto [feed, drain] = ring_buffer<int>::split(1);
    EXPECT_TRUE(feed.try_push(11));
    EXPECT_FALSE(feed.try_push(12));
    int out = 0;
    EXPECT_TRUE(drain.try_pop(out));
    EXPECT_EQ(out, 11);
    EXPECT_TRUE(feed.try_push(13));
    EXPECT_TRUE(drain.try_pop(out));
    EXPECT_EQ(out, 13);
}

TEST(SpscRing, CapacityZeroIsInert) {
    auto [feed, drain] = ring_buffer<int>::split(0);
    EXPECT_EQ(feed.capacity(), 0u);
    EXPECT_TRUE(feed.empty());
    EXPECT_TRUE(feed.full());
    EXPECT_FALSE(feed.try_push(1));
    int out = 0;
    EXPECT_FALSE(drain.try_pop(out));
    EXPECT_FALSE(drain.try_pop<int>().has_value());
}

// ---------------------------------------------------------------- 载荷

TEST(SpscRing, MoveOnlyPayload) {
    auto [feed, drain] = ring_buffer<std::unique_ptr<int>>::split(4);
    EXPECT_TRUE(feed.try_push(std::make_unique<int>(42)));
    std::unique_ptr<int> out;
    EXPECT_TRUE(drain.try_pop(out));
    ASSERT_NE(out, nullptr);
    EXPECT_EQ(*out, 42);
}

TEST(SpscRing, OverAlignedPayloadSurvivesRoundTrip) {
    {
        auto [feed, drain] = ring_buffer<over_aligned_64>::split(2);
        over_aligned_64 a{};
        EXPECT_TRUE(feed.try_push(a));
        over_aligned_64 out{};
        EXPECT_TRUE(drain.try_pop(out));
        EXPECT_EQ(out.v[3], 4u);
    }
    {
        auto [feed, drain] = ring_buffer<over_aligned_256>::split(2);
        over_aligned_256 a{};
        EXPECT_TRUE(feed.try_push(a));
        over_aligned_256 out{};
        EXPECT_TRUE(drain.try_pop(out));
        EXPECT_EQ(out.v[3], 8u);
    }
}

TEST(SpscRing, OptionalPopSupportsConvertibleType) {
    auto [feed, drain] = ring_buffer<int>::split(4);
    EXPECT_TRUE(feed.try_push(5));
    auto d = drain.try_pop<double>();
    ASSERT_TRUE(d.has_value());
    EXPECT_DOUBLE_EQ(*d, 5.0);
    EXPECT_FALSE(drain.try_pop<double>().has_value());
}

// ---------------------------------------------------------------- 分配器与生命周期

TEST(SpscRing, AllocationHappensExactlyOnce) {
    g_allocations   = 0;
    g_deallocations = 0;
    {
        auto [feed, drain] = ring_buffer<int, counting_allocator<int>>::split(16);
        EXPECT_EQ(feed.capacity(), 16u);
        EXPECT_TRUE(feed.try_push(1));
    }
    EXPECT_EQ(g_allocations.load(), 1);
    EXPECT_EQ(g_deallocations.load(), 1);
}

TEST(SpscRing, DestructorCleansRemainingElements) {
    tracker::live = 0;
    {
        auto [feed, drain] = ring_buffer<tracker>::split(8);
        for (int i = 0; i < 5; ++i) {
            EXPECT_TRUE(feed.try_push(tracker{i}));
        }
        EXPECT_EQ(tracker::live, 5);
    }
    EXPECT_EQ(tracker::live, 0);
}

TEST(SpscRing, ObserversReflectSingleThreadedState) {
    auto [feed, drain] = ring_buffer<int>::split(4);
    EXPECT_EQ(feed.size_approx(), 0u);
    EXPECT_TRUE(feed.empty());
    EXPECT_FALSE(feed.full());

    EXPECT_TRUE(feed.try_push(1));
    EXPECT_TRUE(feed.try_push(2));
    EXPECT_EQ(feed.size_approx(), 2u);
    EXPECT_FALSE(feed.empty());
    EXPECT_FALSE(feed.full());

    int out = 0;
    EXPECT_TRUE(drain.try_pop(out));
    EXPECT_EQ(feed.size_approx(), 1u);
}

// ---------------------------------------------------------------- 并发

TEST(SpscRing, ThreadedIntegrity) {
    auto [feed, drain] = ring_buffer<std::uint64_t>::split(1024);
    constexpr std::uint64_t kCount = 500'000;

    std::uint64_t sum = 0;
    std::thread consumer([&] {
        std::uint64_t got = 0;
        std::uint64_t out = 0;
        while (got < kCount) {
            if (drain.try_pop(out)) {
                sum += out;
                ++got;
            }
        }
    });

    for (std::uint64_t i = 0; i < kCount; ++i) {
        while (!feed.try_push(i)) {
        }
    }
    consumer.join();

    EXPECT_EQ(sum, kCount * (kCount - 1) / 2);
}

// ---------------------------------------------------------------- 类型约束

TEST(SpscRing, NonCopyableHandleTypes) {
    using producer_t = spsc::producer<int>;
    using consumer_t = spsc::consumer<int>;

    static_assert(!std::is_copy_constructible_v<producer_t>);
    static_assert(!std::is_copy_assignable_v<producer_t>);
    static_assert(std::is_move_constructible_v<producer_t>);
    static_assert(!std::is_copy_constructible_v<consumer_t>);
    static_assert(std::is_move_constructible_v<consumer_t>);
    SUCCEED();
}

