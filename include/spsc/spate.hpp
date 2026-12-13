// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <bit>
#include <cassert>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <thread>
#include <type_traits>
#include <utility>

namespace spsc {

// 编译期把请求容量规整到不小于 2 的二次幂：spate<T, spate_capacity(1000)>。
[[nodiscard]] constexpr std::size_t spate_capacity(std::size_t requested) noexcept {
    return requested < 2 ? 2 : std::bit_ceil(requested);
}

// 两端共享状态之间的间隔。刻意用固定常量而不是 std::hardware_destructive_interference_size：
// 后者会随编译器和 -mcpu 变化，会改变对象布局（ABI）。需要时可用宏覆盖。
#ifndef SPSC_SEPARATION
#    if defined(__s390x__)
#        define SPSC_SEPARATION 256
#    else
#        define SPSC_SEPARATION 128
#    endif
#endif
inline constexpr std::size_t spate_separation = SPSC_SEPARATION;
// 两端状态各自 alignas(separation)，间隔至少一个缓存行才不会互相弹缓存。
static_assert(spate_separation >= 64, "SPSC_SEPARATION must cover at least one cache line");

// 有界 SPSC 环，采用 ypipe 式批量边界：
//   生产者 write 只写本地，flush 一次发布；
//   消费者 prefetch 开窗，read 只读本地，release 一次归还。
template <class T, std::size_t N>
class spate {
    static_assert(N >= 2 && (N & (N - 1)) == 0, "capacity must be a power of two >= 2");
    static_assert(std::is_object_v<T> && !std::is_array_v<T> &&
                  std::is_same_v<T, std::remove_cv_t<T>>, "T must be an unqualified object type");
    static_assert(std::is_nothrow_destructible_v<T>, "T must be nothrow destructible");
    static_assert(N <= std::numeric_limits<std::size_t>::max() / sizeof(T));
    static_assert(std::atomic<std::size_t>::is_always_lock_free &&
                  std::atomic<bool>::is_always_lock_free, "spate requires lock-free atomics");

    static constexpr bool byte_copy = std::is_trivially_copyable_v<T>;
    // 仅外层可隐式建构不保证成员也可；要求平凡且可用的复制构造。
    static constexpr bool byte_write = byte_copy && std::is_trivially_copy_constructible_v<T>;
    static constexpr bool move_out = std::is_nothrow_move_assignable_v<T>;
    static constexpr bool read_enabled =
        byte_copy || move_out || std::is_nothrow_copy_assignable_v<T>;

    // requires 表达式保证：不可调用类型只得到 false，不产生硬错误。
    template <class S>
    static constexpr bool noexcept_factory = requires (S& s) {
        { std::invoke(s, std::size_t{}) } noexcept -> std::same_as<T>;
    };
    template <class S>
    static constexpr bool noexcept_visitor = requires (S& s, T& v) {
        { std::invoke(s, v) } noexcept;
    };
    template <class S>
    static constexpr bool writable_source =
        (std::is_convertible_v<S, const T*> &&
         (byte_write || std::is_nothrow_copy_constructible_v<T>)) ||
        (!std::is_convertible_v<S, const T*> && noexcept_factory<S>);
    template <class S>
    static constexpr bool readable_sink =
        (std::is_convertible_v<S, T*> && read_enabled) ||
        (!std::is_convertible_v<S, T*> && noexcept_visitor<S>);

public:
    using value_type = T;
    using size_type = std::size_t;
    using clock = std::chrono::steady_clock;
    using time_point = clock::time_point;

    // 有意不初始化字节缓冲区：元素在首次读取前一定已经构造。
    spate() noexcept {}
    spate(const spate&) = delete;
    spate& operator=(const spate&) = delete;
    spate(spate&&) = delete;
    spate& operator=(spate&&) = delete;

    // 调用方保证两端已停止访问。
    ~spate() {
        if constexpr (!std::is_trivially_destructible_v<T>) {
            for (auto i = consumer_.cursor; i != producer_.cursor; ++i) {
                std::destroy_at(live_slot(i));
            }
        }
    }

    [[nodiscard]] static constexpr size_type capacity() noexcept { return N; }

    // 仅生产者：本地可写槽数，不预留。
    [[nodiscard]] size_type write_available() noexcept { return writable(N); }

    // ===================== 生产者 =====================

    // 仅生产者：写入本地前缀，不发布；需自行 flush。count 为 0 时不访问 source。
    [[nodiscard]] size_type write(const T* source, size_type count) noexcept
        requires (byte_write || std::is_nothrow_copy_constructible_v<T>) {
        debug_check_writable();
        const auto cursor = producer_.cursor;
        const auto accepted = writable(count);
        if (accepted == 0) return 0;
        if constexpr (byte_write) {
            copy_bytes_out(source, cursor, accepted);
        } else {
            for (size_type i = 0; i < accepted; ++i) {
                std::construct_at(raw_slot(cursor + i), source[i]);
            }
        }
        producer_.cursor = cursor + accepted;
        return accepted;
    }

    // 仅生产者：从非 const 源移动构造，源数组元素被移走。可平凡复制时退化为复制。
    [[nodiscard]] size_type move_write(T* source, size_type count) noexcept
        requires std::is_nothrow_move_constructible_v<T> {
        debug_check_writable();
        const auto cursor = producer_.cursor;
        const auto accepted = writable(count);
        if (accepted == 0) return 0;
        if constexpr (byte_write) {
            copy_bytes_out(source, cursor, accepted);
        } else {
            for (size_type i = 0; i < accepted; ++i) {
                std::construct_at(raw_slot(cursor + i), std::move(source[i]));
            }
        }
        producer_.cursor = cursor + accepted;
        return accepted;
    }

    // 仅生产者：原位构造本地前缀，不发布。工厂为实际接纳的元素返回 T 纯右值。
    template <class Factory>
        requires noexcept_factory<Factory>
    [[nodiscard]] size_type write(Factory&& factory, size_type count) noexcept {
        debug_check_writable();
        const auto cursor = producer_.cursor;
        const auto accepted = writable(count);
        if (accepted == 0) return 0;
        for (size_type i = 0; i < accepted; ++i) {
            ::new (static_cast<void*>(raw_slot(cursor + i))) T(std::invoke(factory, size_type{i}));
        }
        producer_.cursor = cursor + accepted;
        return accepted;
    }

    // 仅生产者：一次 release store 发布此前的全部本地写入。
    void flush() noexcept {
        debug_check_writable();
        const auto cursor = producer_.cursor;
        if (cursor != producer_.published) [[likely]] {
            producer_.published = cursor;
            tail_.store(cursor, std::memory_order_release);
        }
    }

    // 仅生产者：最后一批 flush 后调用。
    void close() noexcept {
        if (closed_.load(std::memory_order_relaxed)) return;   // 幂等：重复调用不再 flush
        flush();
        closed_.store(true, std::memory_order_release);
    }

    // 仅生产者：等待空间；满环时先 flush 让消费者能推进，再退避。
    template <class Source>
        requires writable_source<Source>
    [[nodiscard]] size_type wait_write(Source&& source, size_type count) noexcept {
        return wait_write_time(std::forward<Source>(source), count,
                               std::chrono::milliseconds::max());
    }

    template <class Source>
        requires writable_source<Source>
    [[nodiscard]] size_type wait_write_time(Source&& source, size_type count,
                                            std::chrono::milliseconds limit) noexcept {
        if (count == 0) return 0;
        if (!await_writable(limit)) return 0;
        const auto accepted = write(std::forward<Source>(source), count);
        if (accepted != 0) flush();   // 阻塞入口完成一次交接：写入并发布
        return accepted;
    }

    // 同上，但接受绝对时间点：循环里反复调用不会累积计时误差。
    template <class Source>
        requires writable_source<Source>
    [[nodiscard]] size_type wait_write_until(Source&& source, size_type count,
                                             time_point deadline) noexcept {
        if (count == 0) return 0;
        if (!await_writable_until(deadline)) return 0;
        const auto accepted = write(std::forward<Source>(source), count);
        if (accepted != 0) flush();
        return accepted;
    }

    // ===================== 消费者 =====================

    // 仅消费者：acquire 读取发布位置，打开快照窗口；返回窗口内可读数量。
    // 有副作用（刷新窗口），返回值可忽略，因此不加 nodiscard。
    size_type prefetch() noexcept {

        #ifndef NDEBUG
        consumer_.window_open = true;   // 之后才允许 read / discard
        #endif
        consumer_.window = tail_.load(std::memory_order_acquire);
        return consumer_.window - consumer_.cursor;
    }

    // 仅消费者：从当前窗口读取，不归还；需自行 release。
    [[nodiscard]] size_type read(T* target, size_type count) noexcept requires read_enabled {
        const auto cursor = consumer_.cursor;
        const auto accepted = readable(count);
        if (accepted == 0) return 0;
#ifndef NDEBUG
        assert(consumer_.window_open && "spate: read/discard before prefetch()");
#endif
                debug_check_releasable();
        if constexpr (byte_copy) {
            copy_bytes_in(target, cursor, accepted);
        } else {
            for (size_type i = 0; i < accepted; ++i) {
                extract(target[i], live_slot(cursor + i));
            }
        }
        consumer_.cursor = cursor + accepted;
        return accepted;
    }

    // 仅消费者：强制拷贝赋值读出，不移动源元素。
    [[nodiscard]] size_type copy_read(T* target, size_type count) noexcept
        requires (byte_copy || std::is_nothrow_copy_assignable_v<T>) {
        const auto cursor = consumer_.cursor;
        const auto accepted = readable(count);
        if (accepted == 0) return 0;
#ifndef NDEBUG
        assert(consumer_.window_open && "spate: copy_read before prefetch()");
#endif
        debug_check_releasable();
        if constexpr (byte_copy) {
            copy_bytes_in(target, cursor, accepted);
        } else {
            for (size_type i = 0; i < accepted; ++i) {
                auto* item = live_slot(cursor + i);
                target[i] = std::as_const(*item);
                std::destroy_at(item);
            }
        }
        consumer_.cursor = cursor + accepted;
        return accepted;
    }

    // 仅消费者：原位访问当前窗口，不归还。引用只在回调期间有效。
    template <class Visitor>
        requires noexcept_visitor<Visitor>
    [[nodiscard]] size_type read(Visitor&& visitor, size_type count) noexcept {
        const auto cursor = consumer_.cursor;
        const auto accepted = readable(count);
        if (accepted == 0) return 0;
#ifndef NDEBUG
        assert(consumer_.window_open && "spate: read/discard before prefetch()");
#endif
                debug_check_releasable();
        for (size_type i = 0; i < accepted; ++i) {
            auto* item = live_slot(cursor + i);
            std::invoke(visitor, *item);
            if constexpr (!std::is_trivially_destructible_v<T>) std::destroy_at(item);
        }
        consumer_.cursor = cursor + accepted;
        return accepted;
    }

    // 仅消费者：跳过并销毁窗口内前 count 个元素，不复制到外部，不归还。
    [[nodiscard]] size_type discard(size_type count) noexcept {
        const auto cursor = consumer_.cursor;
        const auto accepted = readable(count);
        if (accepted == 0) return 0;
#ifndef NDEBUG
        assert(consumer_.window_open && "spate: read/discard before prefetch()");
#endif
                debug_check_releasable();
        if constexpr (!std::is_trivially_destructible_v<T>) {
            for (size_type i = 0; i < accepted; ++i) {
                std::destroy_at(live_slot(cursor + i));
            }
        }
        consumer_.cursor = cursor + accepted;
        return accepted;
    }

    // 仅消费者：一次 release store 归还此前的全部消费。
    void release() noexcept {
        debug_check_releasable();
        const auto cursor = consumer_.cursor;
        if (cursor != consumer_.released) [[likely]] {
            consumer_.released = cursor;
            head_.store(cursor, std::memory_order_release);
        }
    }

    // debug 构建下的协议自检：release 构建完全移除。
    void debug_check_writable() const noexcept {
#ifndef NDEBUG
        assert(!closed_.load(std::memory_order_relaxed) &&
               "spate: write/flush after close()");
        assert(producer_.cursor - producer_.remote <= N &&
               "spate: producer cursor advanced past its window");
#endif
    }

    void debug_check_releasable() const noexcept {
#ifndef NDEBUG
        assert(consumer_.window - consumer_.cursor <= N &&
               "spate: consumer window exceeds capacity");
        assert(consumer_.cursor - consumer_.released <= N &&
               "spate: consumer released more than it consumed");
#endif
    }

    // 仅消费者：先观察关闭，再读最终发布位置，避免用旧窗口判断结束。
    [[nodiscard]] bool finished() const noexcept {
        return closed_.load(std::memory_order_acquire) &&
               tail_.load(std::memory_order_relaxed) == consumer_.cursor;
    }

    // 仅消费者：等待数据；无数据时先 prefetch，再按退避等待。
    template <class Sink>
        requires readable_sink<Sink>
    [[nodiscard]] size_type wait_read(Sink&& sink, size_type count) noexcept {
        return wait_read_time(std::forward<Sink>(sink), count, std::chrono::milliseconds::max());
    }

    template <class Sink>
        requires readable_sink<Sink>
    [[nodiscard]] size_type wait_read_time(Sink&& sink, size_type count,
                                           std::chrono::milliseconds limit) noexcept {
        if (count == 0) return 0;
        if (!await_readable(limit)) return 0;
        const auto accepted = read(std::forward<Sink>(sink), count);
        if (accepted != 0) release();  // 阻塞入口完成一次交接：读取并归还
        return accepted;
    }

    // 同上，但接受绝对时间点：循环里反复调用不会累积计时误差。
    template <class Sink>
        requires readable_sink<Sink>
    [[nodiscard]] size_type wait_read_until(Sink&& sink, size_type count,
                                            time_point deadline) noexcept {
        if (count == 0) return 0;
        if (!await_readable_until(deadline)) return 0;
        const auto accepted = read(std::forward<Sink>(sink), count);
        if (accepted != 0) release();
        return accepted;
    }

    // 仅消费者：通知生产者停止；不清空、不中断正在执行的批次。
    void request_stop() noexcept {
        consumer_stop_.store(true, std::memory_order_release);
    }

    // 仅生产者：显式观察消费者提前退出的信号。
    [[nodiscard]] bool stop_requested() const noexcept {
        return consumer_stop_.load(std::memory_order_acquire);
    }

    // ===================== 观察 =====================

    // 粗略长度：两端共享水位之差，仅供监控。
    [[nodiscard]] size_type size() const noexcept {
        const auto t = tail_.load(std::memory_order_relaxed);
        const auto h = head_.load(std::memory_order_relaxed);
        const auto n = t - h;
        return n > N ? N : n;
    }

private:
    // 只使用标准对齐语法，各平台的常见缓存行在此距离内分离。
    static constexpr size_type separation = spate_separation;
    // 纯让出若干次再睡：短等待不进内核，长等待交给 futex / WaitOnAddress。
    static constexpr size_type kSpinTries = 64;
    static constexpr size_type storage_alignment =
        alignof(T) > separation ? alignof(T) : separation;

    [[nodiscard]] T* raw_slot(size_type cursor) noexcept {
        return reinterpret_cast<T*>(storage_ + (cursor & (N - 1)) * sizeof(T));
    }

    [[nodiscard]] T* live_slot(size_type cursor) noexcept {
        return std::launder(raw_slot(cursor));
    }

    static void extract(T& target, T* item) noexcept {
        if constexpr (move_out) target = std::move(*item);
        else target = std::as_const(*item);
        std::destroy_at(item);
    }

    void copy_bytes_out(const T* source, size_type cursor, size_type count) noexcept {
        const auto offset = cursor & (N - 1);
        auto* dest = storage_ + offset * sizeof(T);
        if (count == 1) {
            std::memcpy(dest, source, sizeof(T));
        } else if (const auto first = N - offset; count <= first) {
            std::memcpy(dest, source, count * sizeof(T));
        } else {
            std::memcpy(dest, source, first * sizeof(T));
            std::memcpy(storage_, source + first, (count - first) * sizeof(T));
        }
    }

    void copy_bytes_in(T* target, size_type cursor, size_type count) noexcept {
        const auto offset = cursor & (N - 1);
        const auto* source = storage_ + offset * sizeof(T);
        if (count == 1) {
            std::memcpy(target, source, sizeof(T));
        } else if (const auto first = N - offset; count <= first) {
            std::memcpy(target, source, count * sizeof(T));
        } else {
            std::memcpy(target, source, first * sizeof(T));
            std::memcpy(target + first, storage_, (count - first) * sizeof(T));
        }
    }

    [[nodiscard]] size_type writable(size_type requested) noexcept {
        auto free = N - (producer_.cursor - producer_.remote);
        if (requested <= free) return requested;
        const auto head = head_.load(std::memory_order_acquire);
        producer_.remote = head;
        free = N - (producer_.cursor - head);
        return requested < free ? requested : free;
    }

    [[nodiscard]] size_type readable(size_type requested) noexcept {
        const auto ready = consumer_.window - consumer_.cursor;
        return requested < ready ? requested : ready;
    }

    [[nodiscard]] bool await_writable(std::chrono::milliseconds limit) noexcept {
        const bool infinite = limit == std::chrono::milliseconds::max();
        return await_writable_until(infinite ? time_point::max() : clock::now() + limit);
    }

    [[nodiscard]] bool await_readable(std::chrono::milliseconds limit) noexcept {
        const bool infinite = limit == std::chrono::milliseconds::max();
        return await_readable_until(infinite ? time_point::max() : clock::now() + limit);
    }

    // 有限超时与无限等待都走退避：MinGW 的原子等待缺少定时版本，混合实现会丢唤醒。
    [[nodiscard]] bool await_writable_until(time_point deadline) noexcept {
        size_type tries = 0;
        for (;;) {
            // 先发布本地写入，消费者才可能消费并归还空间。
            flush();
            if (writable(1) != 0) return true;
            if (stop_requested()) return false;
            if (clock::now() >= deadline) return false;
            backoff(++tries);
        }
    }

    [[nodiscard]] bool await_readable_until(time_point deadline) noexcept {
        size_type tries = 0;
        for (;;) {
            if (prefetch() != 0) return true;
            if (finished()) return false;
            if (clock::now() >= deadline) return false;
            backoff(++tries);
        }
    }

    // 有限超时的退避：先让出时间片，持续无进展再短暂睡眠。
    static void backoff(size_type tries) noexcept {
        if (tries < 256) std::this_thread::yield();
        else std::this_thread::sleep_for(std::chrono::microseconds(50));
    }

    // 每个结构独占缓存行，内部字段只由一方写：生产者写 published，消费者写 window/released。
    struct alignas(separation) producer_cache {
        size_type cursor{0};
        size_type remote{0};      // 缓存的 head
        size_type published{0};   // 已发布的 tail
    };

    struct alignas(separation) consumer_cache {
        size_type cursor{0};
        size_type window{0};      // prefetch 打开的窗口上界
        size_type released{0};    // 已归还的 head
#ifndef NDEBUG
        bool window_open{false};  // 是否已经 prefetch 过
#endif
    };

    alignas(storage_alignment) std::byte storage_[sizeof(T) * N];
    alignas(separation) std::atomic<size_type> head_{0};
    alignas(separation) std::atomic<size_type> tail_{0};
    alignas(separation) std::atomic<bool> closed_{false};
    std::atomic<bool> consumer_stop_{false};
    producer_cache producer_;
    consumer_cache consumer_;
};

} // namespace spsc