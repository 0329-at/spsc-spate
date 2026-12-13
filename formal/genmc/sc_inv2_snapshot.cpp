// SPDX-License-Identifier: MIT
// 不变量 2：prefetch 打开窗口后，生产者继续 flush 的新数据在本窗口内不可见。
//
// 生产者分两批各写 1 个、各自 flush（tail 1 -> 2）。
// 消费者反复 prefetch + 读尽窗口。pop 内的 `v <= cwindow_` 断言就是判据：
// 一旦 pop 越过本次 prefetch 的快照，读到的值必然 > cwindow_，断言失败。
//
// genmc --v2 -- -DCAP=<2|4> -DROUNDS=<2..4> sc_inv2_snapshot.cpp
#include "spate_model.hpp"

using namespace spate_model;

static void* producer_main(void*) {
    assert(prod.push());          // #1
    prod.flush();                 // tail_ = 1
    assert(prod.push());          // #2
    prod.flush();                 // tail_ = 2
    return nullptr;
}

static void* consumer_main(void*) {
    for (int r = 0; r < ROUNDS + 2; ++r) {
        const size_type avail = cons.prefetch();
        assert(avail == cons.cwindow_ - cons.ccursor_);
        int v = 0;
        size_type got = 0;
        while (cons.pop(v)) ++got;
        assert(got <= avail && "pop went past the prefetched window");
        assert(cons.ccursor_ == cons.cwindow_ && "window not drained");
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

    assert(tail_.load(std::memory_order_relaxed) == 2);
    assert(cons.popped_ <= 2);
    assert(cons.last_value_ == static_cast<int>(cons.popped_) &&
           "consumer saw a value outside the snapshotted window");
    return 0;
}
