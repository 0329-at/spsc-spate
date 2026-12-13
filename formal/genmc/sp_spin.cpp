// SPDX-License-Identifier: MIT
// sp_spin.cpp -- 三游标批量协议的自旋驱动（强制探索更多 push/flush 与 prefetch/pop 交错）
//
// 生产者自旋到全部 BATCH*ROUNDS 个 push 成功再 flush 每一轮；
// 消费者自旋到全部元素被 pop 完。自旋次数有硬上限，避免 GenMC 不终止。
//
// 命令行：genmc --v2 -- -DCAP=<2|4> -DROUNDS=<2..4> -DBATCH=<1|2> sp_spin.cpp
#include "spate_model.hpp"

using namespace spate_model;

#ifndef SPIN_MAX
#define SPIN_MAX (8 * CAP * ROUNDS)
#endif

static constexpr int total = ROUNDS * BATCH;
static constexpr int spin_max = SPIN_MAX;

static void* producer_main(void*) {
    for (int r = 0; r < ROUNDS; ++r) {
        for (int i = 0; i < BATCH; ++i) {
            int spins = 0;
            while (!prod.push()) {
                if (++spins > spin_max) return nullptr;   // 安全阀
            }
        }
        prod.flush();
    }
    return nullptr;
}

static void* consumer_main(void*) {
    int spins = 0;
    while (static_cast<int>(cons.popped_) < total) {
        cons.prefetch();
        int v = 0;
        while (cons.pop(v)) { /* pop 内断言已覆盖不变量 */ }
        cons.release();
        if (++spins > spin_max) return nullptr;   // 安全阀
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

    assert(cons.popped_ <= prod.written_);
    assert(cons.last_value_ == static_cast<int>(cons.popped_));
    // 自旋驱动下若两者都跑完，必须「不重不漏」恰好 total 个
    assert(!(prod.written_ == static_cast<size_type>(total) &&
             cons.popped_ == static_cast<size_type>(total) &&
             cons.last_value_ != total) &&
           "all elements written and popped but the last value is wrong");
    return 0;
}
