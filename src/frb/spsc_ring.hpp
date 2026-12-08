// spsc_ring.hpp — 最小核心版无锁 SPSC 环形缓冲区（rigtorp SPSCQueue 风格，无 wait_pop）
//
// 线程约定：
//   * producer 的写接口（try_push/push）只能由**同一个线程**调用；
//   * consumer 的读接口（try_pop/pop）只能由**另一个线程**调用；
//   * 两侧的观测接口（size_approx/empty/full/capacity）不改变状态，但也不提供快照保证，
//     只能用于提示/背压，不能当作“能不能写/读”的判据；
//   * 最后一个句柄（producer/consumer）析构时才销毁内部状态，因此销毁必须发生在
//     两个线程都**停止访问**之后；析构期间不得有任何线程再调用 push/pop。
#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#    include <intrin.h>
#endif

#ifndef SPSC_FALSE_SHARING_RANGE
#    if defined(__s390x__)
#        define SPSC_FALSE_SHARING_RANGE 256
#    elif defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64) || defined(__powerpc64__)
#        define SPSC_FALSE_SHARING_RANGE 128
#    else
#        define SPSC_FALSE_SHARING_RANGE 64
#    endif
#endif

namespace spsc {

using size_type = std::size_t;

template <class T, class Allocator = std::allocator<T>>
class producer;

template <class T, class Allocator = std::allocator<T>>
class consumer;

template <class T, class Allocator = std::allocator<T>>
class ring_buffer;

namespace detail {

inline constexpr std::size_t separation_size = SPSC_FALSE_SHARING_RANGE;
static_assert((separation_size & (separation_size - 1)) == 0,
              "SPSC_FALSE_SHARING_RANGE 必须是 2 的幂");

template <class T>
struct alignas(T) slot {
    std::byte raw[sizeof(T)];
};

// 槽区在分配时额外多要一个 separation_size 的余量，并把起点对齐到 separation_size
//（见 ring_state 构造函数）。这样 sizeof(T) 是 64 的倍数的载荷，每个槽正好独占一条缓存行；
// 其它载荷只保证起点对齐，跨行与否由 sizeof(T) 决定。

// 槽区通过 rebind 后的分配器分配，因此 Allocator 必须满足分配器要求：
// allocate 返回的存储要对齐到 alignof(slot<T>)（= alignof(T)）。
// std::allocator 从 C++17 起支持过对齐类型（alignas(64)、alignas(256) 等）；
// 自定义分配器若不支持过对齐，只会在 alignof(T) > alignof(std::max_align_t) 时暴露。

inline void cpu_pause() noexcept {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    asm volatile("yield" ::: "memory");
#endif
}

// 构造前取地址：raw 上还没有 T 对象，此时不能调用 std::launder
//（launder 的前置条件是“该地址已经存在一个 T 对象”）。
template <class T>
[[nodiscard]] inline T* slot_storage_ptr(slot<T>* s) noexcept {
    return reinterpret_cast<T*>(s->raw);
}

// 读取已经构造好的 T：用 launder 得到“指向新对象”的指针。
template <class T>
[[nodiscard]] inline T* slot_ptr(slot<T>* s) noexcept {
    return std::launder(reinterpret_cast<T*>(s->raw));
}

template <class T>
inline void assign_out(T& out, T& src) noexcept(
    std::is_nothrow_move_assignable_v<T> || std::is_nothrow_copy_assignable_v<T>) {
    if constexpr (std::is_nothrow_move_assignable_v<T>) {
        out = std::move(src);
    } else {
        out = src;
    }
}

template <class T, class Allocator = std::allocator<T>>
    requires std::is_nothrow_destructible_v<T>
class ring_state {
public:
    using value_type     = T;
    using size_type      = spsc::size_type;
    using allocator_type = Allocator;
    using slot_type      = slot<T>;
    using slot_alloc     = typename std::allocator_traits<Allocator>::template rebind_alloc<slot_type>;
    using slot_traits    = std::allocator_traits<slot_alloc>;

    static_assert(std::is_nothrow_move_constructible_v<T> || std::is_nothrow_copy_constructible_v<T>,
                  "spsc::ring_buffer<T>: T 必须提供不抛异常的移动或拷贝构造");
    static_assert(std::is_nothrow_move_assignable_v<T> || std::is_nothrow_copy_assignable_v<T>,
                  "spsc::ring_buffer<T>: T 必须提供不抛异常的移动或拷贝赋值");
    static_assert(sizeof(size_type) >= 8, "spsc::ring_buffer<T>: size_type 必须是 64 位");
    static_assert(std::atomic<size_type>::is_always_lock_free,
                  "spsc::ring_buffer<T>: 需要 lock-free 的 64 位原子量");

    explicit ring_state(size_type capacity, const Allocator& alloc = Allocator())
        : alloc_(alloc) {
        if (capacity == 0) {
            return;
        }
        constexpr size_type max_slots = (std::numeric_limits<size_type>::max)() / sizeof(slot_type);
        // 多要一个缓存行的余量，把槽区起点对齐到 separation_size：
        // 每个槽都从头开始落在缓存行上（对 sizeof(T) 是 64 的倍数的载荷尤其明显）。
        constexpr size_type slack = (separation_size + sizeof(slot_type) - 1) / sizeof(slot_type);
        if (capacity > max_slots - slack) {
            throw std::invalid_argument("spsc::ring_buffer: capacity 过大导致字节数溢出");
        }
        const size_type count = capacity + slack;
        base_  = slot_traits::allocate(alloc_, count);
        count_ = count;
        auto* p = reinterpret_cast<std::byte*>(base_);
        const auto misalign = reinterpret_cast<std::uintptr_t>(p) % separation_size;
        if (misalign != 0) {
            p += separation_size - misalign;
        }
        slot_type* data = reinterpret_cast<slot_type*>(p);
#if defined(__cpp_lib_start_lifetime_as) && __cpp_lib_start_lifetime_as >= 202207L
        data = std::start_lifetime_as_array<slot_type>(data, capacity);
#endif
        prod_.slots    = data;
        prod_.capacity = capacity;
        cons_.slots    = data;
        cons_.capacity = capacity;
    }

    ~ring_state() {
        if (base_ == nullptr) {
            return;
        }
        // 析构只允许在两个线程都停止访问之后发生（见文件顶部的线程约定）。
        const size_type t    = tail_.load(std::memory_order_acquire);
        const size_type h    = head_.load(std::memory_order_acquire);
        const size_type cap  = prod_.capacity;
        slot_type* const data = prod_.slots;
        size_type       phys = cons_.phys;
        for (size_type i = t; i != h; ++i) {
            std::destroy_at(slot_ptr(data + phys));
            if (++phys == cap) {
                phys = 0;
            }
        }
        slot_traits::deallocate(alloc_, base_, count_);
    }

    ring_state(const ring_state&)            = delete;
    ring_state& operator=(const ring_state&) = delete;
    ring_state(ring_state&&)                 = delete;
    ring_state& operator=(ring_state&&)      = delete;

    [[nodiscard]] size_type capacity() const noexcept { return prod_.capacity; }
    [[nodiscard]] Allocator get_allocator() const { return Allocator(alloc_); }

    template <class... Args>
        requires std::is_constructible_v<T, Args...>
    [[nodiscard]] bool try_push(Args&&... args) noexcept(
        std::is_nothrow_constructible_v<T, Args...>) {
        // 快路径只碰两条线：本线程私有的 prod_ 行 + 发布用的 head_ 行。
        const size_type head = head_.load(std::memory_order_relaxed);
        const size_type cap  = prod_.capacity;
        if (head - prod_.tail_cache == cap) [[unlikely]] {
            prod_.tail_cache = tail_.load(std::memory_order_acquire);
            if (head - prod_.tail_cache == cap) {
                return false;
            }
        }
        const size_type phys = prod_.phys;
        std::construct_at(slot_storage_ptr(prod_.slots + phys), std::forward<Args>(args)...);
        const size_type next = (phys + 1 == cap) ? 0 : (phys + 1);
        prod_.phys   = next;
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    template <class... Args>
        requires std::is_constructible_v<T, Args...>
    void push(Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>) {
        assert(prod_.capacity != 0 && "spsc::ring_buffer: 容量为 0 时 push() 会永久自旋，请改用 try_push/判空");
        while (!try_push(std::forward<Args>(args)...)) {
            cpu_pause();
        }
    }

    [[nodiscard]] bool try_pop(T& out) noexcept(
        std::is_nothrow_move_assignable_v<T> || std::is_nothrow_copy_assignable_v<T>) {
        const size_type tail = tail_.load(std::memory_order_relaxed);
        const size_type cap  = cons_.capacity;
        if (tail == cons_.head_cache) [[unlikely]] {
            cons_.head_cache = head_.load(std::memory_order_acquire);
            if (tail == cons_.head_cache) {
                return false;
            }
        }
        const size_type phys = cons_.phys;
        T* const        p    = slot_ptr(cons_.slots + phys);
        assign_out(out, *p);
        std::destroy_at(p);
        const size_type next = (phys + 1 == cap) ? 0 : (phys + 1);
        cons_.phys   = next;
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    template <class U = T>
        requires std::is_nothrow_move_constructible_v<U> && std::is_nothrow_constructible_v<U, T&&>
    [[nodiscard]] std::optional<U> try_pop() noexcept {
        const size_type tail = tail_.load(std::memory_order_relaxed);
        const size_type cap  = cons_.capacity;
        if (tail == cons_.head_cache) [[unlikely]] {
            cons_.head_cache = head_.load(std::memory_order_acquire);
            if (tail == cons_.head_cache) {
                return std::nullopt;
            }
        }
        const size_type  phys = cons_.phys;
        T* const         p    = slot_ptr(cons_.slots + phys);
        std::optional<U> r{std::in_place, std::move(*p)};
        std::destroy_at(p);
        const size_type next = (phys + 1 == cap) ? 0 : (phys + 1);
        cons_.phys   = next;
        tail_.store(tail + 1, std::memory_order_release);
        return r;
    }

    void pop(T& out) noexcept(
        std::is_nothrow_move_assignable_v<T> || std::is_nothrow_copy_assignable_v<T>) {
        assert(cons_.capacity != 0 && "spsc::ring_buffer: 容量为 0 时 pop() 会永久自旋，请改用 try_pop");
        while (!try_pop(out)) {
            cpu_pause();
        }
    }

    [[nodiscard]] size_type size_approx() const noexcept {
        const size_type h = head_.load(std::memory_order_relaxed);
        const size_type t = tail_.load(std::memory_order_relaxed);
        const size_type n = h - t;
        return n > prod_.capacity ? prod_.capacity : n;
    }

    [[nodiscard]] bool empty() const noexcept { return size_approx() == 0; }

    // 两个 relaxed 读之间对端游标可能推进，因此结果是提示而非快照；
    // 一致性保证只来自 head - tail <= capacity 这个不变量。
    [[nodiscard]] bool full() const noexcept {
        return head_.load(std::memory_order_relaxed) - tail_.load(std::memory_order_relaxed) >=
               prod_.capacity;
    }

private:
    // 数据布局照 rigtorp/SPSCQueue：共享原子各占一行，两侧私有状态各占一行。
    //   head_ | prod_ | tail_ | cons_ | alloc_
    // 生产者热路径：prod_（私有）+ head_（发布）；消费者热路径：cons_（私有）+ tail_（发布）。
    // 容量与槽指针在两侧各存一份，避免热路径再碰一条“公共只读行”。
    struct alignas(separation_size) producer_side {
        size_type  tail_cache{0}; // 对端 tail 的缓存
        size_type  phys{0};       // 游标对应的物理槽位
        size_type  capacity{0};
        slot_type* slots{nullptr};
    };
    struct alignas(separation_size) consumer_side {
        size_type  head_cache{0}; // 对端 head 的缓存
        size_type  phys{0};
        size_type  capacity{0};
        slot_type* slots{nullptr};
    };

    alignas(separation_size) std::atomic<size_type> head_{0};
    alignas(separation_size) producer_side          prod_{};
    alignas(separation_size) std::atomic<size_type> tail_{0};
    alignas(separation_size) consumer_side          cons_{};
    alignas(separation_size) slot_alloc             alloc_{};
    slot_type*                                      base_{nullptr};
    size_type                                       count_{0};
};

} // namespace detail

template <class T, class Allocator>
class producer {
public:
    using value_type = T;
    using size_type  = spsc::size_type;

    producer(producer&&) noexcept            = default;
    producer& operator=(producer&&) noexcept = default;
    producer(const producer&)                = delete;
    producer& operator=(const producer&)     = delete;
    ~producer()                              = default;

    template <class... Args>
        requires std::is_constructible_v<value_type, Args...>
    [[nodiscard]] bool try_push(Args&&... args) noexcept(
        std::is_nothrow_constructible_v<value_type, Args...>) {
        assert(state_ && "spsc::producer: 句柄已被移动（空句柄），try_push 恒为 false");
        return state_ && state_->try_push(std::forward<Args>(args)...);
    }

    template <class... Args>
        requires std::is_constructible_v<value_type, Args...>
    void push(Args&&... args) noexcept(std::is_nothrow_constructible_v<value_type, Args...>) {
        assert(state_ && "spsc::producer: 句柄已被移动（空句柄），push 不会写入任何数据");
        if (state_) {
            state_->push(std::forward<Args>(args)...);
        }
    }

    [[nodiscard]] size_type size_approx() const noexcept {
        return state_ ? state_->size_approx() : 0;
    }
    [[nodiscard]] bool empty() const noexcept { return !state_ || state_->empty(); }
    [[nodiscard]] bool full() const noexcept { return !state_ || state_->full(); }
    [[nodiscard]] size_type capacity() const noexcept {
        return state_ ? state_->capacity() : 0;
    }

private:
    friend class ring_buffer<T, Allocator>;

    explicit producer(std::shared_ptr<detail::ring_state<T, Allocator>> state) noexcept
        : state_(std::move(state)) {}

    std::shared_ptr<detail::ring_state<T, Allocator>> state_;
};

template <class T, class Allocator>
class consumer {
public:
    using value_type = T;
    using size_type  = spsc::size_type;

    consumer(consumer&&) noexcept            = default;
    consumer& operator=(consumer&&) noexcept = default;
    consumer(const consumer&)                = delete;
    consumer& operator=(const consumer&)     = delete;
    ~consumer()                              = default;

    [[nodiscard]] bool try_pop(value_type& out) noexcept(
        std::is_nothrow_move_assignable_v<value_type> ||
        std::is_nothrow_copy_assignable_v<value_type>) {
        assert(state_ && "spsc::consumer: 句柄已被移动（空句柄），try_pop 恒为 false");
        return state_ && state_->try_pop(out);
    }

    void pop(value_type& out) noexcept(
        std::is_nothrow_move_assignable_v<value_type> ||
        std::is_nothrow_copy_assignable_v<value_type>) {
        assert(state_ && "spsc::consumer: 句柄已被移动（空句柄），pop 不会写入任何数据");
        if (state_) {
            state_->pop(out);
        }
    }

    template <class U = value_type>
        requires std::is_nothrow_move_constructible_v<U> &&
                 std::is_nothrow_constructible_v<U, value_type&&>
    [[nodiscard]] std::optional<U> try_pop() noexcept {
        assert(state_ && "spsc::consumer: 句柄已被移动（空句柄），try_pop 恒为 nullopt");
        return state_ ? state_->template try_pop<U>() : std::nullopt;
    }

    [[nodiscard]] size_type size_approx() const noexcept {
        return state_ ? state_->size_approx() : 0;
    }
    [[nodiscard]] bool empty() const noexcept { return !state_ || state_->empty(); }
    [[nodiscard]] bool full() const noexcept { return !state_ || state_->full(); }
    [[nodiscard]] size_type capacity() const noexcept {
        return state_ ? state_->capacity() : 0;
    }

private:
    friend class ring_buffer<T, Allocator>;

    explicit consumer(std::shared_ptr<detail::ring_state<T, Allocator>> state) noexcept
        : state_(std::move(state)) {}

    std::shared_ptr<detail::ring_state<T, Allocator>> state_;
};

template <class T, class Allocator>
class ring_buffer {
    static_assert(std::is_nothrow_destructible_v<T>,
                  "spsc::ring_buffer<T>: T 必须是不抛异常的析构类型");

public:
    using value_type     = T;
    using size_type      = spsc::size_type;
    using allocator_type = Allocator;
    using producer_type  = producer<T, Allocator>;
    using consumer_type  = consumer<T, Allocator>;

    explicit ring_buffer(size_type capacity, const Allocator& alloc = Allocator())
        : state_(std::make_shared<detail::ring_state<T, Allocator>>(capacity, alloc)) {}

    ring_buffer(ring_buffer&&) noexcept            = default;
    ring_buffer& operator=(ring_buffer&&) noexcept = default;
    ring_buffer(const ring_buffer&)                = delete;
    ring_buffer& operator=(const ring_buffer&)     = delete;

    [[nodiscard]] size_type capacity() const noexcept {
        return state_ ? state_->capacity() : 0;
    }

    [[nodiscard]] Allocator get_allocator() const {
        return state_ ? state_->get_allocator() : Allocator{};
    }

    [[nodiscard]] std::pair<producer_type, consumer_type> split() && noexcept {
        auto st = std::move(state_);
        return {producer_type{st}, consumer_type{st}};
    }

    [[nodiscard]] static std::pair<producer_type, consumer_type>
    split(size_type capacity, const Allocator& alloc = Allocator()) {
        return ring_buffer(capacity, alloc).split();
    }

private:
    std::shared_ptr<detail::ring_state<T, Allocator>> state_;
};

} // namespace spsc



