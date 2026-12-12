// spsc::spate — throughput-first bounded SPSC ring, as a SINGLE object.
//
// Batched-flush/prefetch on a fixed-capacity ring: shared-memory traffic is paid
// once per BATCH instead of once per element:
//
//   producer thread                        consumer thread
//   ----------------                       ---------------
//   q.push(v)        0 atomics             q.prefetch()   1 acquire load
//   q.push(v)        0 atomics             q.pop(v)       0 atomics
//   q.push(v)        0 atomics             q.pop(v)       0 atomics
//   q.flush()        1 release store       q.release()    1 release store
//
//   auto q = spsc::spate<Msg>(4096);        // one object, stack or heap
//
//   std::thread prod([&]{
//       for (auto& m : batch) q.push(m);    // zero atomics
//       q.flush();                          // one release store
//   });
//   std::thread cons([&]{
//       if (q.prefetch() > 0) {             // one acquire load opens window
//           Msg m;
//           while (q.pop(m)) consume(m);    // zero atomics
//           q.release();                    // one release store
//       }
//   });
//
// Batch-shaped helpers (same semantics, one call instead of three):
//   q.fill(src, n)   == write(src, n) + flush()
//   q.drain(dst, n)  == prefetch() + read(dst, n) + release()
//
// Zero-copy batch (trivially-copyable T only) — skip the memcpy entirely by
// writing into / reading from the ring buffer in place:
//
//   producer:  size_type n; T* p = q.reserve(want, n);
//              for (i < n) p[i] = make();
//              q.commit(n); q.flush();
//   consumer:  size_type n; const T* p = q.peek(n);
//              for (i < n) consume(p[i]);
//              q.advance(n); q.release();
//
// reserve()/peek() return a run that never crosses the buffer end (the length
// comes back in `n`), so a wrap just costs an extra round trip, never a split
// copy. Measured gain over write/read: 1.9x on u64, 1.5x on 64-byte, 1.2x on
// 128-byte payloads — the memcpy was the real cost.
//
// == Contract ==
//
// * Exactly one producer thread calls push/write/fill/flush/close; exactly one
//   consumer thread calls prefetch/pop/read/drain/release. Any other split is UB.
// * The object MUST outlive both threads. There is no shared ownership: that is
//   the price of a single object, and it removes all refcount traffic.
// * push/pop never block and never spin. push returns false when the ring is
//   full; pop returns false when the prefetched window is exhausted.
// * Writes stay invisible to the consumer until flush(). The consumer sees a
//   snapshot: data published after prefetch() needs another prefetch().
// * Slots are not reusable by the producer until the consumer calls release().
//
// == Pitfall: do not flush() after a failed write/push ==
//
// If write()/push() returns 0/false the ring is full; calling flush() anyway
// emits a release store to tail_ — the very line the consumer is polling — and
// pulls it back across cores for nothing. Measured on a per-element loop:
// 37 ns -> 55 ns per element (+35%) purely from that redundant flush. Only
// flush when there is something new to publish.
//
// == Sizing (measured, see bench/) ==
//
// capacity >= 4 * batch. Below that the producer stalls on a full ring and
// throughput collapses (cap=256 measured 2.6-4.4 ns/elem vs 0.6-0.9 at cap=4096).
// Sweet spot: capacity 4096, batch 256-512 -> ~0.6 ns/elem.
//
// == Why batching wins ==
//
// The expensive part of a queue crossing is not the payload copy but the
// cache-line transfer plus the atomic publication. Measured on u64: copy is
// 0.17 ns of a 3.9 ns per-element cost, i.e. 96% is synchronization and line
// migration. Moving both out of the per-element path is what makes a batch of
// n cost O(1) shared-memory traffic instead of O(n).

#pragma once

#include <atomic>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

#ifndef SPSC_SPATE_SEPARATION
#    if defined(__s390x__)
#        define SPSC_SPATE_SEPARATION 256
#    elif defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || \
        defined(_M_ARM64) || defined(__powerpc64__)
#        define SPSC_SPATE_SEPARATION 128
#    else
#        define SPSC_SPATE_SEPARATION 64
#    endif
#endif

#if !defined(SPSC_SPATE_NOINLINE)
#    if defined(_MSC_VER)
#        define SPSC_SPATE_NOINLINE __declspec(noinline)
#    elif defined(__GNUC__) || defined(__clang__)
#        define SPSC_SPATE_NOINLINE __attribute__((noinline))
#    else
#        define SPSC_SPATE_NOINLINE
#    endif
#endif

// 生产者游标没有前进时，flush() 跳过发布，避免无谓地冲刷消费者正在轮询的
// 缓存行。设为 0 恢复无条件 store。
#ifndef SPSC_SPATE_GUARD_REDUNDANT_FLUSH
#    define SPSC_SPATE_GUARD_REDUNDANT_FLUSH 1
#endif

// 批量源/目的指针：契约上不与环形缓冲区重叠（见 copy_in/copy_out 注释）。
#if defined(_MSC_VER)
#    define SPSC_SPATE_RESTRICT __restrict
#elif defined(__GNUC__) || defined(__clang__)
#    define SPSC_SPATE_RESTRICT __restrict__
#else
#    define SPSC_SPATE_RESTRICT
#endif

// 冷路径标记：把 refill 排到热路径代码之外。
#if defined(__GNUC__) || defined(__clang__)
#    define SPSC_SPATE_COLD __attribute__((cold))
#else
#    define SPSC_SPATE_COLD
#endif

namespace spsc {

using spate_size_type = std::size_t;

namespace detail {

// 编译期容量：缓冲区内联在对象里，不触碰堆。
template <class T, spate_size_type N>
struct ring_storage {
    static constexpr spate_size_type capacity = N;
    static constexpr spate_size_type mask = N - 1;
    static constexpr spate_size_type alignment = alignof(T) > 64 ? alignof(T) : 64;

    alignas(alignment) std::byte data[sizeof(T) * N];

    [[nodiscard]] T* buf() noexcept { return reinterpret_cast<T*>(data); }
};

} // namespace detail

// 把请求容量向上取整到最小的 2 的幂，且不小于 2。
//
// 容量是编译期模板参数，任意请求值可以先在编译期规整：
//   spsc::spate<T, spsc::spate_round_up(n)> q;
// 用 std::bit_ceil 而不是手写循环：GCC/Clang/MSVC 都把它编译成一条
// lzcnt/bsr 指令（O(1)），没有分支。0 与 1 都规整到 2 —— 容量 1 无法区分
// 「空」和「满」。
//
// 前置：n <= 2^(bits-1)（bits = sizeof(size_type) * 8）。更大时 bit_ceil 的
// 结果不可表示，标准规定是 UB，调用方需要自己保证。
[[nodiscard]] constexpr spate_size_type spate_round_up(spate_size_type n) noexcept {
    return n < 2 ? spate_size_type{2} : std::bit_ceil(n);
}

// 判断一个值是否已经是合法的（已规整的）容量：>= 2 且是 2 的幂。
[[nodiscard]] constexpr bool spate_valid_capacity(spate_size_type n) noexcept {
    return n >= 2 && (n & (n - 1)) == 0;
}

// 吞吐优先的有界 SPSC 环形队列。单一对象，两端用不同的方法。
//
//   spsc::spate<T, N>    编译期容量 N（2 的幂，>= 2），缓冲区内联在对象里，零堆分配
template <class T, spate_size_type N>
class alignas(SPSC_SPATE_SEPARATION) spate {
    static_assert(std::is_nothrow_destructible_v<T>,
                  "spsc::spate<T>: T must have a nothrow destructor");
    static_assert(std::is_nothrow_move_constructible_v<T>,
                  "spsc::spate<T>: T must be nothrow move constructible");
    static_assert(spate_valid_capacity(N),
                  "spsc::spate<T, N>: N must be a power of two and at least 2");
    static_assert(N <= std::numeric_limits<spate_size_type>::max() / sizeof(T),
                  "spsc::spate<T, N>: N * sizeof(T) overflows size_type");

public:
    using value_type = T;
    using size_type = spate_size_type;
    using storage_type = detail::ring_storage<T, N>;
    static_assert(std::atomic<size_type>::is_always_lock_free,
                  "spsc::spate<T, N>: size_type atomics must be lock-free");

    // 容量、存储都在编译期确定：缓冲区内联在对象里，零堆分配。
    // 这里是**用户提供的**空构造函数：若写成 = default，值初始化会先把整个
    // storage_ 清零（512KB 的环每次构造一次 memset）；缓冲区在被读取之前一定
    // 已经被写入，清零是纯开销。
    spate() noexcept {}

    ~spate() {
        // 销毁所有已构造但尚未被消费的元素：已消费区间是 [0, ccursor_)，
        // 已构造区间是 [0, pcursor_)。
        if constexpr (!std::is_trivially_destructible_v<T>) {
            for (size_type i = ccursor_; i != pcursor_; ++i) {
                std::destroy_at(slot_ptr(i));
            }
        }
    }

    spate(const spate&) = delete;
    spate& operator=(const spate&) = delete;
    spate(spate&&) = delete;
    spate& operator=(spate&&) = delete;

    // ===================== producer role (one thread) =====================

    // 写入一个元素。常见路径零原子操作，**不发布**（需要 flush）。
    // 满时返回 false，不阻塞、不自旋。
    [[nodiscard]] bool push(const T& v) noexcept {
        // 窗口耗尽才是慢路径；稳态下这个分支从不进入。
        if (pcursor_ == plimit_ && !refill()) [[unlikely]] return false;
        if constexpr (std::is_trivially_copyable_v<T>) {
            std::memcpy(slot_ptr(pcursor_), &v, sizeof(T));
        } else {
            std::construct_at(slot_ptr(pcursor_), v);
        }
        ++pcursor_;
        return true;
    }

    [[nodiscard]] bool push(T&& v) noexcept {
        if (pcursor_ == plimit_ && !refill()) [[unlikely]] return false;
        if constexpr (std::is_trivially_copyable_v<T>) {
            std::memcpy(slot_ptr(pcursor_), &v, sizeof(T));
        } else {
            std::construct_at(slot_ptr(pcursor_), std::move(v));
        }
        ++pcursor_;
        return true;
    }

    // 批量写入，返回实际写入数量（0..min(n, capacity)）。仍然需要 flush()。
    size_type write(const T* src, size_type n) noexcept {
        if (n == 0) [[unlikely]] return 0;
        // 快路径：当前窗口一次装得下（绝大多数批次都是这种情况）。
        if (n <= plimit_ - pcursor_) [[likely]] {
            copy_in(src, n);
            pcursor_ += n;
            return n;
        }
        size_type done = 0;
        while (done < n) {
            if (pcursor_ == plimit_ && !refill()) break;
            const size_type room = plimit_ - pcursor_;
            const size_type k = (n - done) < room ? (n - done) : room;
            copy_in(src + done, k);
            pcursor_ += k;
            done += k;
        }
        return done;
    }

    // write + flush 合并：吞吐场景的常用形态，省掉一次调用与一次分支。
    size_type fill(const T* src, size_type n) noexcept {
        const size_type k = write(src, n);
        if (k != 0) flush();
        return k;
    }

    // ==== 零拷贝批量：生产者直接写进环形缓冲区，省掉一次 memcpy ====
    // 对 trivially copyable 的 T 才有意义（非平凡类型必须走 push/write 的构造/析构）。
    // 返回的区间**不跨缓冲区末尾**，长度通过 out_n 返回（<= n，可能为 0）。
    // 用法：
    //     size_type n; T* p = q.reserve(want, n);
    //     for (i < n) p[i] = make();
    //     q.commit(n); q.flush();
    [[nodiscard]] T* reserve(size_type n, size_type& out_n) noexcept
        requires std::is_trivially_copyable_v<T> {
        if (pcursor_ == plimit_ && !refill()) { out_n = 0; return nullptr; }
        size_type room = plimit_ - pcursor_;
        if (n > room) n = room;
        const size_type idx = pcursor_ & storage_.mask;
        const size_type contig = storage_.capacity - idx;          // 到缓冲区末尾的连续长度
        if (n > contig) n = contig;
        out_n = n;
        reserved_ = n;
        return n ? slot_ptr(pcursor_) : nullptr;
    }

    // 确认已写入 k 个元素，推进生产者游标。不发布，仍需 flush()。
    // 必须与上一次 reserve() 配对：k 不得超过它返回的 out_n，且一次 reserve
    // 只能被 commit 一次（否则写指针会越过已预留区间，破坏与消费者的约定）。
    void commit(size_type k) noexcept
        requires std::is_trivially_copyable_v<T> {
        if (k > reserved_) [[unlikely]] {
            assert(false && "spsc::spate::commit(): k exceeds the reserved window");
            std::abort();
        }
        reserved_ = 0;
        pcursor_ += k;
    }

    // 一次 release store，让此前所有写入对消费者可见。
    void flush() noexcept {
#if SPSC_SPATE_GUARD_REDUNDANT_FLUSH
        // 只在生产者游标真的前进过时发布；tail_ 只由本函数写，它的当前值
        // 就是上次发布的位置。省掉「空转刷 flush」对消费者缓存行的冲刷。
        const size_type c = pcursor_;
        if (c != tail_.load(std::memory_order_relaxed)) [[likely]] {
            tail_.store(c, std::memory_order_release);
        }
#else
        tail_.store(pcursor_, std::memory_order_release);
#endif
    }

    // 生产者结束：flush 并置位 closed，让消费者能自然退出。
    void close() noexcept {
        flush();
        flags_.fetch_or(kProducerClosed, std::memory_order_release);
    }

    // 已写入但尚未 flush 的元素数。
    [[nodiscard]] size_type pending() const noexcept {
        return pcursor_ - tail_.load(std::memory_order_relaxed);
    }

    // ===================== consumer role (other thread) =====================

    // 一次 acquire load 打开窗口，返回本次可读数量。
    size_type prefetch() noexcept {
        cwindow_ = tail_.load(std::memory_order_acquire);
        return cwindow_ - ccursor_;
    }

    // 从已打开的窗口读取一个元素。零原子。
    [[nodiscard]] bool pop(T& out) noexcept {
        // 窗口读尽才是慢路径。
        if (ccursor_ == cwindow_) [[unlikely]] return false;
        T* const p = slot_ptr(ccursor_);
        if constexpr (std::is_trivially_copyable_v<T>) {
            std::memcpy(&out, p, sizeof(T));
        } else {
            if constexpr (std::is_nothrow_move_assignable_v<T>) {
                out = std::move(*p);
            } else {
                out = *p;
            }
            std::destroy_at(p);
        }
        ++ccursor_;
        return true;
    }

    // 批量读出，返回实际数量（不超过已打开窗口）。
    size_type read(T* dst, size_type n) noexcept {
        const size_type avail = cwindow_ - ccursor_;
        if (n <= avail) {
            if (n == 0) return 0;
            copy_out(dst, n);
            ccursor_ += n;
            return n;
        }
        if (avail == 0) return 0;
        copy_out(dst, avail);
        ccursor_ += avail;
        return avail;
    }

    // prefetch + read + release 合并：consumer 热路径的一条调用，
    // 每批只付 1 次 acquire load + 1 次 release store。
    size_type drain(T* dst, size_type n) noexcept {
        cwindow_ = tail_.load(std::memory_order_acquire);
        const size_type avail = cwindow_ - ccursor_;
        if (avail == 0) {
            // 即使本次没有新数据，也要归还此前已消费的位置，才符合
            // 「drain == prefetch + read + release」的等价式；release()
            // 内部会跳过「游标没动」的无效写。
            release();
            return 0;
        }
        const size_type k = n < avail ? n : avail;
        copy_out(dst, k);
        ccursor_ += k;
        release();
        return k;
    }

    // ==== 零拷贝批量：消费者原地读取，省掉一次 memcpy ====
    // 开窗（一次 acquire load）并返回一段连续可读区间，长度通过 out_n 返回。
    // 用法：
    //     size_type n; const T* p = q.peek(n);
    //     for (i < n) consume(p[i]);
    //     q.advance(n); q.release();
    [[nodiscard]] const T* peek(size_type& out_n) noexcept
        requires std::is_trivially_copyable_v<T> {
        if (ccursor_ == cwindow_) {
            cwindow_ = tail_.load(std::memory_order_acquire);
            if (ccursor_ == cwindow_) { out_n = 0; return nullptr; }
        }
        size_type avail = cwindow_ - ccursor_;
        const size_type idx = ccursor_ & storage_.mask;
        const size_type contig = storage_.capacity - idx;
        if (avail > contig) avail = contig;
        out_n = avail;
        peeked_ = avail;
        return avail ? slot_ptr(ccursor_) : nullptr;
    }

    // 消费 k 个元素，推进消费者游标。不归还空间，仍需 release()。
    // 必须与上一次 peek() 配对：k 不得超过它返回的 out_n。
    void advance(size_type k) noexcept
        requires std::is_trivially_copyable_v<T> {
        if (k > peeked_) [[unlikely]] {
            assert(false && "spsc::spate::advance(): k exceeds the peeked window");
            std::abort();
        }
        peeked_ = 0;
        ccursor_ += k;
    }

    // 一次 release store，把消费位置交还给生产者。
    // 只有游标真的前进时才写：消费者空转时反复写 head_ 会不断冲刷生产者
    // 正在读的那条缓存行，拖慢它的 refill。
    void release() noexcept {
        if (ccursor_ != released_) {
            head_.store(ccursor_, std::memory_order_release);
            released_ = ccursor_;
        }
    }

    // 消费者侧的可调发布策略：攒够 threshold 个元素、或窗口已空时，才把
    // head_ 交还生产者。threshold == 0 等价于 release()。
    //
    // 滞后发布能显著减少跨核写（JCTools / Disruptor 的默认做法），但会缩小
    // 生产者的可用窗口——阈值需要在目标机器上按「消费/生产速率比」标定。
    void release_lazy(size_type threshold) noexcept {
        if (threshold == 0 || ccursor_ == cwindow_ ||
            ccursor_ - released_ >= threshold) {
            release();
        }
    }

    // 消费者关闭（告知生产者「不会再取数据」）。
    void close_from_consumer() noexcept {
        flags_.fetch_or(kConsumerClosed, std::memory_order_release);
    }

    // ===================== shared queries =====================

    [[nodiscard]] size_type capacity() const noexcept { return storage_.capacity; }
    [[nodiscard]] bool empty() const noexcept { return ccursor_ == cwindow_; }
    [[nodiscard]] size_type available() const noexcept { return cwindow_ - ccursor_; }
    [[nodiscard]] bool producer_closed() const noexcept {
        return (flags_.load(std::memory_order_acquire) & kProducerClosed) != 0;
    }
    [[nodiscard]] bool consumer_closed() const noexcept {
        return (flags_.load(std::memory_order_acquire) & kConsumerClosed) != 0;
    }

    // 粗略长度（读两个共享游标，仅供观测，不用于正确性判断）。
    [[nodiscard]] size_type size_approx() const noexcept {
        const size_type t = tail_.load(std::memory_order_relaxed);
        const size_type h = head_.load(std::memory_order_relaxed);
        const size_type n = t - h;
        return n > storage_.capacity ? storage_.capacity : n;
    }

private:
    static constexpr unsigned kProducerClosed = 1u << 0;
    static constexpr unsigned kConsumerClosed = 1u << 1;

    // 缓冲区按其元素类型的真实对齐要求分配，下限 64B（缓存行）。
    static constexpr spate_size_type buf_alignment =
        alignof(T) > 64 ? alignof(T) : 64;

    // 槽位地址的对齐：base 是 buf_alignment 的倍数，第 idx 个槽位再加
    // idx * sizeof(T)，所以最终地址一定是 gcd(buf_alignment, sizeof(T)) 的倍数。
    // 对最终指针声明这个对齐，编译器才能生成对齐的向量搬运；同时避免
    // 「assume_aligned<64>(base) 之后又加上变长下标」这种 UB。
    static constexpr spate_size_type slot_alignment = std::gcd(buf_alignment, sizeof(T));

    [[nodiscard]] T* slot_ptr(size_type cursor) noexcept {
        return std::assume_aligned<slot_alignment>(storage_.buf()) +
               (cursor & storage_.mask);
    }

    // 冷路径：窗口耗尽时重新读取消费者位置，重算可写上界。
    [[nodiscard]] SPSC_SPATE_NOINLINE SPSC_SPATE_COLD bool refill() noexcept {
        const size_type head = head_.load(std::memory_order_acquire);
        if (pcursor_ - head >= storage_.capacity) return false;   // 环满
        plimit_ = head + storage_.capacity;
        return pcursor_ != plimit_;
    }

    // 环形缓冲的批量搬运必须处理回绕：从 idx 开始的 k 个元素可能在缓冲区
    // 末尾被截断，因此拆成两段。单元素路径用 & storage_.mask 定位，不受影响。
    void copy_in(const T* SPSC_SPATE_RESTRICT src, size_type k) noexcept {
        const size_type idx = pcursor_ & storage_.mask;
        const size_type first = (storage_.capacity - idx) < k ? (storage_.capacity - idx) : k;
        if constexpr (std::is_trivially_copyable_v<T>) {
            std::memcpy(slot_ptr(pcursor_), src, first * sizeof(T));
            if (first != k) {
                std::memcpy(slot_ptr(pcursor_ + first), src + first, (k - first) * sizeof(T));
            }
        } else {
            for (size_type i = 0; i < k; ++i) {
                std::construct_at(slot_ptr(pcursor_ + i), src[i]);
            }
        }
    }

    void copy_out(T* SPSC_SPATE_RESTRICT dst, size_type k) noexcept {
        const size_type idx = ccursor_ & storage_.mask;
        const size_type first = (storage_.capacity - idx) < k ? (storage_.capacity - idx) : k;
        if constexpr (std::is_trivially_copyable_v<T>) {
            std::memcpy(dst, slot_ptr(ccursor_), first * sizeof(T));
            if (first != k) {
                std::memcpy(dst + first, slot_ptr(ccursor_ + first), (k - first) * sizeof(T));
            }
        } else {
            for (size_type i = 0; i < k; ++i) {
                T* const p = slot_ptr(ccursor_ + i);
                if constexpr (std::is_nothrow_move_assignable_v<T>) {
                    dst[i] = std::move(*p);
                } else {
                    dst[i] = *p;
                }
                std::destroy_at(p);
            }
        }
    }

    // ---- storage: inline for spate<T, N>, heap-backed for spate<T> ----
    storage_type storage_;

    // ---- consumer-owned boundary: written by consumer, read by producer ----
    alignas(SPSC_SPATE_SEPARATION) std::atomic<size_type> head_{0};
    // ---- producer-owned boundary: written by producer, read by consumer ----
    alignas(SPSC_SPATE_SEPARATION) std::atomic<size_type> tail_{0};
    // ---- close flags ----
    alignas(SPSC_SPATE_SEPARATION) std::atomic<unsigned> flags_{0};

    // ---- producer private (single-thread, no atomics needed) ----
    alignas(SPSC_SPATE_SEPARATION) size_type pcursor_{0};
    size_type plimit_{0};
    size_type reserved_{0};   // reserve() 给出、尚未 commit() 的数量

    // ---- consumer private (single-thread, no atomics needed) ----
    alignas(SPSC_SPATE_SEPARATION) size_type ccursor_{0};
    size_type cwindow_{0};
    size_type peeked_{0};     // peek() 给出、尚未 advance() 的数量
    size_type released_{0};   // 已发布给生产者的 head 值（避免重复 store）
};

} // namespace spsc
