// SPDX-License-Identifier: MIT
// sp_driver.cpp -- 三游标批量协议的主参数化驱动（有界、非自旋）
//
// 生产者：ROUNDS 轮，每轮 push BATCH 个再 flush；桥满则停。
// 消费者：ROUNDS 轮，每轮 prefetch + 读尽本次窗口 + release。
// 这样每个 prefetch 窗口都被完整消费，覆盖窗口快照语义。
//
// 命令行：genmc --v2 -- -DCAP=<2|4> -DROUNDS=<2..4> -DBATCH=<1|2> sp_driver.cpp
#include "spate_model.hpp"

using namespace spate_model;

static void* producer_main(void*) {
    for (int r = 0; r < ROUNDS; ++r) {
        for (int i = 0; i < BATCH; ++i) {
            if (!prod.push()) return nullptr;   // 环满：有界驱动直接停
        }
        prod.flush();
    }
    return nullptr;
}

static void* consumer_main(void*) {
    for (int r = 0; r < ROUNDS; ++r) {
        cons.prefetch();
        int v = 0;
        while (cons.pop(v)) { /* pop 内断言已覆盖不变量 1/2/3/5 */ }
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

    // 结束后的一致性（跨线程同步已完成，无竞争）
    assert(cons.popped_ <= prod.written_ && "consumer read more than was written");
    assert(cons.last_value_ == static_cast<int>(cons.popped_));
    assert(cons.ccursor_ <= cons.cwindow_);
    assert(prod.pcursor_ <= prod.plimit_);
    assert(head_.load(std::memory_order_relaxed) == cons.ccursor_ &&
           "head_ does not match the last released ccursor");
    return 0;
}
