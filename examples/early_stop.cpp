// SPDX-License-Identifier: MIT
// 提前停止：消费者处理到业务上限后发信号，不排空队列。
// g++ -std=c++23 -O2 -pthread -Iinclude examples/early_stop.cpp -o early_stop
#include <spsc/spate.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <iostream>
#include <latch>
#include <thread>

namespace {

struct Work {
    std::size_t sequence;
    std::size_t& destroyed;

    Work(std::size_t seq, std::size_t& count) noexcept : sequence(seq), destroyed(count) {}
    Work(const Work&) = delete;
    Work(Work&&) = delete;
    ~Work() noexcept { ++destroyed; }
};

} // namespace

int main() {
    constexpr std::size_t capacity = 256;
    constexpr std::size_t batch = 64;
    constexpr std::size_t budget = 173;   // 最后一批只处理 45 个
    constexpr std::size_t planned = 1'000'003;

    std::size_t produced = 0, consumed = 0, destroyed = 0;
    bool ordered = true, saw_backpressure = false, stopped = false;
    {
        spsc::spate<Work, capacity> queue;
        std::latch first_full{1};
        std::thread consumer([&] {
            // 仅为演示确定性的背压：先等生产者遇到一次满环。
            first_full.wait();
            while (consumed < budget) {
                // 有数据就处理；10ms 内没有新数据则返回 0，重新检查是否已结束。
                const auto n = queue.wait_read_time(
                    [&](const Work& item) noexcept {
                        if (item.sequence != consumed) ordered = false;
                        ++consumed;
                    },
                    std::min(batch, budget - consumed),
                    std::chrono::milliseconds(10));
                if (n != 0) continue;
                if (queue.finished()) break;
            }
            queue.request_stop();
            // 不再 read。已发布的剩余对象并未被撤回。
        });

        while (produced < planned) {
            // 即使队列一直满，也必须每轮检查，否则两端无法收尾。
            if (queue.stop_requested()) {
                stopped = true;
                break;
            }
            const auto n = queue.write(
                [&](std::size_t i) noexcept { return Work{produced + i, destroyed}; },
                std::min(batch, planned - produced));
            produced += n;
            queue.flush();     // 让消费者能看到本批
            if (n == 0) {
                if (!saw_backpressure) {
                    saw_backpressure = true;
                    first_full.count_down();
                }
                std::this_thread::yield();
            }
        }
        queue.close();
        if (!saw_backpressure) first_full.count_down();
        consumer.join();
        // 现在没有线程再访问队列，析构将清理未消费的对象。
    }

    std::cout << "produced = " << produced << ", consumed = " << consumed
              << ", destroyed = " << destroyed << '\n';
    return saw_backpressure && stopped && ordered && consumed == budget &&
           produced > consumed && produced < planned && destroyed == produced ? 0 : 1;
}
