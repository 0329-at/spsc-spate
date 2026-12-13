// SPDX-License-Identifier: MIT
// 不变量 3：生产者不能覆盖消费者尚未 release 的槽位。
//
// 顺序化三阶段以精确建立「消费者已 pop 但未 release」的状态：
//   阶段 1：生产者写满 cap 个并 flush
//   阶段 2：消费者 pop 一个，但绝不 release（head_ 恒为 0）
//   阶段 3：生产者再尝试 push 必须失败
// 此时 pcursor - head = cap >= cap => refill 判定环满。若 push 成功，
// 就说明它覆盖了消费者尚未 release 的槽位（head_ 未前进却重用被占槽）。
//
// genmc --v2 -- -DCAP=<2|4> -DROUNDS=<1..> sc_inv3_nooverwrite.cpp
#include "spate_model.hpp"

using namespace spate_model;

int main() {
    init();

    // ---- 阶段 1：生产者写满并 flush ----
    for (size_type i = 0; i < cap; ++i) {
        assert(prod.push() && "producer must be able to fill a fresh ring");
    }
    prod.flush();

    // ---- 阶段 2：消费者只 pop 一个，且不 release ----
    assert(cons.prefetch() == cap);
    int v = 0;
    assert(cons.pop(v));
    assert(v == 1);
    assert(head_.load(std::memory_order_relaxed) == 0 &&
           "consumer must not release in this scenario");

    // ---- 阶段 3：生产者再 push 必须失败 ----
    const bool extra_ok = prod.push();
    assert(!extra_ok &&
           "producer overwrote a slot the consumer had not released");
    assert(prod.written_ == cap);
    return 0;
}
