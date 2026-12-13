// SPDX-License-Identifier: MIT
// 不变量 6：无数据竞争，且 head_/tail_ 的 release/acquire 配对正确。
//
// 并发跑正常协议；GenMC 在 RC11 下自动检测数据竞争（默认开启，
// 可用 --disable-race-detection 关闭）。本用例要求输出中既不出现
// "Data race"，也不出现断言失败。
//
// 配对语义的判据由数据流承担：
//   * tail_ 的 release store / acquire load 保证「写 buf_ 在前、读 buf_ 在后」的 HB，
//     因此 pop 内绝不会读到生产者的半写状态（值必须严格递增）。
//   * head_ 的 release store / acquire load 保证「消费者读 buf_ / destroy 在前、
//     生产者重写同一槽在后」的 HB，因此第 2 轮起的重写槽位不发生竞争。
// 反例见 run_all.sh 里的 -DSPATE_BUG_RELAXED_FLUSH / -DSPATE_BUG_RELAXED_REFILL。
//
// genmc --v2 -- -DCAP=<2|4> -DROUNDS=<2..4> -DBATCH=<1|2> sc_inv6_sync.cpp
#include "spate_model.hpp"

using namespace spate_model;

static void* producer_main(void*) {
    for (int r = 0; r < ROUNDS; ++r) {
        for (int i = 0; i < BATCH; ++i) {
            int spins = 0;
            while (!prod.push()) {
                if (++spins > 4 * CAP * ROUNDS) return nullptr;
            }
        }
        prod.flush();
    }
    return nullptr;
}

static void* consumer_main(void*) {
    const int total = ROUNDS * BATCH;
    int spins = 0;
    while (static_cast<int>(cons.popped_) < total) {
        cons.prefetch();
        int v = 0;
        while (cons.pop(v)) { /* pop 内断言覆盖 1/2/3/5 */ }
        cons.release();
        if (++spins > 4 * CAP * ROUNDS) return nullptr;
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
    return 0;
}
