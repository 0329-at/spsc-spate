// SPDX-License-Identifier: MIT
// 不变量 4：消费者 release 之后，生产者必须能重新写入这些槽位。
//
// 三阶段顺序执行（无并发）以精确控制「release 在前、重写在後」的因果关系：
//   阶段 1：生产者写满 cap 个并 flush
//   阶段 2：消费者读满并 release（head_ = cap）
//   阶段 3：生产者必须能重新写满 cap 个（复用已 release 的槽位）
// 若 release() 没有真正更新 head_，阶段 3 的 push 会恒返回 false，断言失败。
//
// genmc --v2 -- -DCAP=<2|4> -DROUNDS=<2..4> sc_inv4_reuse.cpp
#include "spate_model.hpp"

using namespace spate_model;

int main() {
    init();

    // ---- 阶段 1：写满并 flush ----
    for (size_type i = 0; i < cap; ++i) {
        assert(prod.push());
    }
    prod.flush();
    assert(cons.prefetch() == cap);

    // ---- 阶段 2：读满并 release ----
    int v = 0;
    for (size_type i = 0; i < cap; ++i) {
        assert(cons.pop(v));
        assert(v == static_cast<int>(i + 1));
    }
    assert(!cons.pop(v));
    cons.release();
    assert(head_.load(std::memory_order_relaxed) == cap);

    // ---- 阶段 3：release 之后必须能重新写入 ----
    for (size_type i = 0; i < cap; ++i) {
        assert(prod.push() && "producer could not reuse released slots");
    }
    prod.flush();
    assert(cons.prefetch() == cap);
    for (size_type i = 0; i < cap; ++i) {
        assert(cons.pop(v));
        assert(v == static_cast<int>(cap + i + 1));
    }
    assert(!cons.pop(v));
    assert(cons.popped_ == 2 * cap);
    cons.release();
    return 0;
}
