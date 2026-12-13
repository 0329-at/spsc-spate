// SPDX-License-Identifier: MIT
// spate_bulk_model.hpp -- spsc::spate 的「批量 + 零拷贝」路径模型
//
// 补上 spate_model.hpp 未覆盖的部分：
//   write()/read()/drain()、reserve()/commit()、peek()/advance()、fill()
//
// 两个建模要点：
// 1. 批量搬运的索引用 `(cursor + i) & mask` 表达，这与实现里
//    「两段拷贝：先 [idx, cap) 再 [0, rest)」等价，能验证回绕索引是否正确。
// 2. 零拷贝路径必须验证「返回区间不跨缓冲区末尾」以及「commit/advance
//    只推进游标、不发布/不释放」这两条语义。
#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <pthread.h>

#ifndef CAP
#define CAP 4
#endif
#ifndef ROUNDS
#define ROUNDS 2
#endif
#ifndef BATCH
#define BATCH 2
#endif

namespace spate_bulk_model {

using size_type = std::size_t;
constexpr size_type cap  = CAP;
constexpr size_type mask = CAP - 1;
static_assert(CAP >= 2 && (CAP & (CAP - 1)) == 0, "capacity must be pow2 >= 2");

inline std::atomic<size_type> head_{0};
inline std::atomic<size_type> tail_{0};
inline int buf_[CAP];

struct producer {
    size_type pcursor_ = 0;
    size_type plimit_  = 0;
    int       next_value_ = 1;
    size_type written_ = 0;

    bool refill() noexcept {
        const size_type head = head_.load(std::memory_order_acquire);
        if (pcursor_ - head >= cap) return false;
        plimit_ = head + cap;
        return pcursor_ != plimit_;
    }

    bool push_one() noexcept {
        if (pcursor_ == plimit_ && !refill()) return false;
        assert(pcursor_ < plimit_);
        buf_[pcursor_ & mask] = next_value_++;
        ++pcursor_; ++written_;
        return true;
    }

    // 对应 write(src, n)：两段搬运，索引等价于 (pcursor_ + i) & mask
    size_type write(size_type n) noexcept {
        size_type done = 0;
        while (done < n) {
            if (pcursor_ == plimit_ && !refill()) break;
            const size_type room = plimit_ - pcursor_;
            const size_type k = (n - done) < room ? (n - done) : room;
            const size_type idx = pcursor_ & mask;
            const size_type first = (cap - idx) < k ? (cap - idx) : k;
            for (size_type i = 0; i < first; ++i) buf_[idx + i] = next_value_++;
            for (size_type i = 0; i < k - first; ++i) buf_[i] = next_value_++;
            pcursor_ += k; done += k; written_ += k;
        }
        return done;
    }

    size_type fill(size_type n) noexcept {
        const size_type k = write(n);
        if (k) flush();
        return k;
    }

    // 对应 reserve(n, out_n)：返回不跨末尾的连续段
    int* reserve(size_type n, size_type& out_n) noexcept {
        if (pcursor_ == plimit_ && !refill()) { out_n = 0; return nullptr; }
        size_type room = plimit_ - pcursor_;
        if (n > room) n = room;
        const size_type idx = pcursor_ & mask;
        const size_type contig = cap - idx;
#if !defined(SPATE_BUG_NO_TRUNCATE)
        if (n > contig) n = contig;   // 正确：不跨缓冲区末尾
#endif
        out_n = n;
        return n ? &buf_[idx] : nullptr;
    }

    // commit 只推进游标，不发布：未 flush 前对消费者不可见
    void commit(size_type k) noexcept {
        assert(k <= cap);
        pcursor_ += k; written_ += k;
    }

    void flush() noexcept { tail_.store(pcursor_, std::memory_order_release); }
};

struct consumer {
    size_type ccursor_ = 0;
    size_type cwindow_ = 0;
    int       last_value_ = 0;
    size_type popped_ = 0;

    void check(int v) noexcept {
        assert(v >= 1 && "read a slot the producer never wrote");
        assert(v == last_value_ + 1 && "FIFO violated / lost / overwritten");
        last_value_ = v;
    }

    size_type prefetch() noexcept {
        cwindow_ = tail_.load(std::memory_order_acquire);
        assert(cwindow_ >= ccursor_ && "window regressed");
        return cwindow_ - ccursor_;
    }

    // 对应 read(dst, n)：只在已开窗口内读
    size_type read(size_type n) noexcept {
        const size_type avail = cwindow_ - ccursor_;
        const size_type k = n < avail ? n : avail;
        const size_type idx = ccursor_ & mask;
        const size_type first = (cap - idx) < k ? (cap - idx) : k;
        for (size_type i = 0; i < first; ++i) { check(buf_[idx + i]); ++popped_; }
        for (size_type i = 0; i < k - first; ++i) { check(buf_[i]); ++popped_; }
        ccursor_ += k;
        return k;
    }

    // 对应 peek(out_n)：开窗 + 返回不跨末尾的连续段
    const int* peek(size_type& out_n) noexcept {
        if (ccursor_ == cwindow_) {
            cwindow_ = tail_.load(std::memory_order_acquire);
            if (ccursor_ == cwindow_) { out_n = 0; return nullptr; }
        }
        size_type avail = cwindow_ - ccursor_;
        const size_type idx = ccursor_ & mask;
        const size_type contig = cap - idx;
#if !defined(SPATE_BUG_NO_TRUNCATE)
        if (avail > contig) avail = contig;   // 正确：不跨缓冲区末尾
#endif
        out_n = avail;
        return avail ? &buf_[idx] : nullptr;
    }

    // advance 只推进游标，不释放；release 才归还空间
    void advance(size_type k) noexcept {
        assert(k <= cwindow_ - ccursor_ && "advance past the window");
        for (size_type i = 0; i < k; ++i) { check(buf_[(ccursor_ + i) & mask]); ++popped_; }
        ccursor_ += k;
    }

    // drain(n) = prefetch + read + release
    size_type drain(size_type n) noexcept {
        prefetch();
        const size_type k = read(n);
        head_.store(ccursor_, std::memory_order_release);
        return k;
    }

    void release() noexcept { head_.store(ccursor_, std::memory_order_release); }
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

} // namespace spate_bulk_model