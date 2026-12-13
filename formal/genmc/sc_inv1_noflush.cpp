// SPDX-License-Identifier: MIT
// 不变量 1：生产者写了但没 flush 的数据，消费者绝不能读到。
//
// 生产者写满 cap 个元素但一次 flush 都不做；消费者反复 prefetch/pop/release。
// tail_ 从未前进 => 任何 prefetch 窗口都必须是空的。
//
// genmc --v2 -- -DCAP=<2|4> -DROUNDS=<2..4> sc_inv1_noflush.cpp
#include "spate_model.hpp"

using namespace spate_model;

static void* producer_main(void*) {
    for (size_type i = 0; i < cap; ++i) {
        assert(prod.push() && "producer must be able to write into a fresh ring");
    }
    // 关键：故意不调用 flush()
    return nullptr;
}

static void* consumer_main(void*) {
    for (int r = 0; r < 2 * ROUNDS; ++r) {
        // tail_ 从未前进，所以窗口必须是空的
        assert(cons.prefetch() == 0 && "unflushed data became visible via prefetch");
        int v = -1;
        assert(!cons.pop(v) && "consumer popped data that was never flushed");
        cons.release();
    }
    return nullptr;
}

int main() {
    init();
    pthread_t tp, tc;
    pthread_create(&tp, nullptr, producer_main, nullptr);
    pthread_create(&tc, nullptr, consumer_main, nullptr);
    pthread_join(tp, nullptr);
    pthread_join(tc, nullptr);

    assert(prod.written_ == cap);
    assert(prod.pending() == cap && "unflushed writes must stay pending");
    assert(cons.popped_ == 0 && "unflushed data must never be consumed");
    assert(tail_.load(std::memory_order_relaxed) == 0 &&
           "tail_ must never advance without flush");
    return 0;
}
