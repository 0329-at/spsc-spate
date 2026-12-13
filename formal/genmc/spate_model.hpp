// SPDX-License-Identifier: MIT
// spate_model.hpp -- 从 include/spsc/spate.hpp 手工提取的「三游标批量协议」模型
//
// 忠实复刻 spate.hpp 的游标与内存序（不含 flags_/close/构造析构细节，
// 那些与本任务要验证的 6 条不变量无关）：
//
//   共享：head_(consumer 写 / producer 读)、tail_(producer 写 / consumer 读)
//   生产者私有：pcursor_(下一写位置)、plimit_(可写上界 = head + cap)
//   消费者私有：ccursor_(下一读位置)、cwindow_(可读上界 = prefetch 的 tail 快照)
//
//   push      : pcursor==plimit 时 refill()（acquire 读 head；pcursor-head>=cap 则满）；
//               否则写 buf[pcursor & mask]，++pcursor。          —— 0 个原子操作
//   flush     : tail.store(pcursor, release)
//   prefetch  : cwindow = tail.load(acquire)
//   pop       : ccursor==cwindow 返回 false；否则读 buf[ccursor & mask]，++ccursor。
//                                                               —— 0 个原子操作
//   release   : head.store(ccursor, release)
//
// buf_ 用普通 int 数组模拟（真实代码是普通 T*，pop 时 destroy_at）；
// 元素值是「逻辑序号 + 1」，0 表示该槽从未被写入过的哨兵值。
//
// 反例开关（默认全关 = 正确协议）：
//   -DSPATE_BUG_RELAXED_FLUSH    : flush 用 relaxed store（丢掉发布语义）
//   -DSPATE_BUG_NOFLUSH          : flush 完全不做（tail 永不前进）
//   -DSPATE_BUG_RELAXED_PREFETCH : prefetch 用 relaxed load（丢掉 acquire）
//   -DSPATE_BUG_RELAXED_REFILL   : refill 用 relaxed load（丢掉 acquire）
#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <pthread.h>

#ifndef CAP
#define CAP 2
#endif
#ifndef ROUNDS
#define ROUNDS 2
#endif
#ifndef BATCH
#define BATCH 1
#endif

namespace spate_model {

using size_type = std::size_t;

constexpr size_type cap  = CAP;
constexpr size_type mask = CAP - 1;

static_assert(CAP >= 2, "spsc::spate requires capacity >= 2");
static_assert((CAP & (CAP - 1)) == 0, "spsc::spate requires a power-of-two capacity");

// ---- 共享状态（head_ / tail_）----
inline std::atomic<size_type> head_{0};   // consumer 写 / producer 读
inline std::atomic<size_type> tail_{0};   // producer 写 / consumer 读

// ---- 环形缓冲：普通内存（对应 buf_），0 = 从未写入的哨兵 ----
inline int buf_[CAP];

// ===================== producer role =====================
struct producer {
    size_type pcursor_ = 0;   // 下一写位置
    size_type plimit_  = 0;   // 可写上界 = refill 时的 head + cap
    int       next_value_ = 1;
    size_type written_ = 0;

    // 对应 spate.hpp 的 refill()
    bool refill() noexcept {
#if defined(SPATE_BUG_RELAXED_REFILL)
        const size_type head = head_.load(std::memory_order_relaxed);
#else
        const size_type head = head_.load(std::memory_order_acquire);
#endif
        // head 只能落后于 pcursor（head 是 ccursor 的快照，ccursor <= tail <= pcursor）
        assert(head <= pcursor_ && "head advanced past the producer cursor");
        if (pcursor_ - head >= cap) return false;   // 环满
        plimit_ = head + cap;
        return pcursor_ != plimit_;
    }

    // 对应 spate.hpp 的 push()（单元素快路径）
    bool push() noexcept {
        if (pcursor_ == plimit_ && !refill()) return false;
        assert(pcursor_ < plimit_ && "push past plimit");
        buf_[pcursor_ & mask] = next_value_;   // construct_at
        ++next_value_;
        ++pcursor_;
        ++written_;
        return true;
    }

    // 对应 spate.hpp 的 flush()
    void flush() noexcept {
#if defined(SPATE_BUG_NOFLUSH)
        // 反例 B：完全不发布（tail 永不前进）
#elif defined(SPATE_BUG_RELAXED_FLUSH)
        tail_.store(pcursor_, std::memory_order_relaxed);   // 反例 A：丢掉 release
#else
        tail_.store(pcursor_, std::memory_order_release);
#endif
    }

    // 对应 spate.hpp 的 pending()
    size_type pending() const noexcept {
        return pcursor_ - tail_.load(std::memory_order_relaxed);
    }
};

// ===================== consumer role =====================
struct consumer {
    size_type ccursor_ = 0;   // 下一读位置
    size_type cwindow_ = 0;   // 可读上界 = 本次 prefetch 的 tail 快照
    int       last_value_ = 0;
    size_type popped_ = 0;

    // 对应 spate.hpp 的 prefetch()
    size_type prefetch() noexcept {
#if defined(SPATE_BUG_RELAXED_PREFETCH)
        cwindow_ = tail_.load(std::memory_order_relaxed);   // 反例 C：丢掉 acquire
#else
        cwindow_ = tail_.load(std::memory_order_acquire);
#endif
        assert(cwindow_ >= ccursor_ && "window regressed behind ccursor");
        return cwindow_ - ccursor_;
    }

    // 对应 spate.hpp 的 pop()
    bool pop(int& out) noexcept {
        if (ccursor_ == cwindow_) return false;
        // 不变量 2：只在本次窗口内读取
        assert(ccursor_ < cwindow_ && "pop outside the prefetched window");
        const int v = buf_[ccursor_ & mask];
        // 不变量 1：读到的必须是生产者真正写过的元素（0 = 从未写入的哨兵）
        assert(v >= 1 && "consumer read a slot the producer never wrote");
        // 不变量 2：绝不能越过 prefetch 打开的快照
        assert(static_cast<size_type>(v) <= cwindow_ &&
               "consumer read past the prefetched window");
        // 不变量 3/5：FIFO、不重不漏、未覆盖（值 = 序号+1，严格递增）
        assert(v == last_value_ + 1 &&
               "FIFO order violated / element lost / slot overwritten");
        last_value_ = v;
        ++ccursor_;
        ++popped_;
        out = v;
        return true;
    }

    // 对应 spate.hpp 的 release()
    void release() noexcept {
        head_.store(ccursor_, std::memory_order_release);
    }
};

inline producer prod;
inline consumer cons;

inline void init() {
    head_.store(0, std::memory_order_relaxed);
    tail_.store(0, std::memory_order_relaxed);
    for (size_type i = 0; i < cap; ++i) buf_[i] = 0;
    prod = producer{};
    cons = consumer{};
}

} // namespace spate_model
