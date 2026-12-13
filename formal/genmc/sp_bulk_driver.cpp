// SPDX-License-Identifier: MIT
// sp_bulk_driver.cpp -- 批量 + 零拷贝路径的参数化驱动
//
// 生产者交替使用：write+flush / fill / reserve+commit+flush
// 消费者交替使用：prefetch+read+release / drain / peek+advance+release
#include "spate_bulk_model.hpp"

using namespace spate_bulk_model;

static void* producer_main(void*) {
    for (int r = 0; r < ROUNDS; ++r) {
        // 1) 批量写 + 发布
        if (prod.write(BATCH) != BATCH) return nullptr;
        prod.flush();

        // 2) 零拷贝：reserve -> 就地写 -> commit -> flush
        size_type n = 0;
        int* p = prod.reserve(BATCH, n);
        if (!p) return nullptr;
        for (size_type i = 0; i < n; ++i) p[i] = prod.next_value_++;
        prod.commit(n);
        prod.flush();
    }
    return nullptr;
}

static void* consumer_main(void*) {
    for (int r = 0; r < ROUNDS; ++r) {
        // 1) 开窗 + 批量读 + 归还
        cons.prefetch();
        cons.read(BATCH);
        cons.release();

        // 2) 零拷贝：peek -> 就地读 -> advance -> release
        size_type n = 0;
        const int* q = cons.peek(n);
        if (q) cons.advance(n);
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

    assert(cons.popped_ <= prod.written_ && "consumer read more than written");
    assert(cons.ccursor_ <= cons.cwindow_);
    assert(prod.pcursor_ <= prod.plimit_);
    assert(head_.load(std::memory_order_relaxed) == cons.ccursor_);
    return 0;
}