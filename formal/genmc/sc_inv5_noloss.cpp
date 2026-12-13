// SPDX-License-Identifier: MIT
// 不变量 5：已 flush 的数据，消费者最终一定能 prefetch 到（无丢失）。
//
// 顺序化 write+flush 然后立即 prefetch：每批 flush 之后，累计可见元素数
// 必须精确等于累计 flush 的元素数。任何丢失都会让 prefetch 返回值偏小。
// 要求 ROUNDS*BATCH <= CAP，否则生产者会因环满而失败（本场景不测容量压力）。
//
// genmc --v2 -- -DCAP=<2|4> -DROUNDS=<1..CAP> -DBATCH=1 sc_inv5_noloss.cpp
#include "spate_model.hpp"

using namespace spate_model;

static_assert(static_cast<size_type>(ROUNDS) * static_cast<size_type>(BATCH) <= cap,
              "this scenario needs ROUNDS*BATCH <= CAP");

int main() {
    init();
    size_type flushed = 0;
    int expected = 0;

    for (int r = 0; r < ROUNDS; ++r) {
        for (int i = 0; i < BATCH; ++i) {
            assert(prod.push());
        }
        prod.flush();
        flushed += BATCH;

        // 立即 prefetch：必须看到全部已 flush 的元素
        assert(cons.prefetch() == flushed - cons.ccursor_ &&
               "flushed data was lost: prefetch did not see it");
        int v = 0;
        while (cons.pop(v)) {
            ++expected;
            assert(v == expected);
        }
        cons.release();
    }

    assert(cons.popped_ == flushed);
    assert(cons.last_value_ == static_cast<int>(flushed));
    assert(head_.load(std::memory_order_relaxed) == flushed);
    return 0;
}
