// SPDX-License-Identifier: MIT
// 原位传递：构造、处理和析构都直接在环内执行，元素不必可移动。
// xmake run spate_patterns
#include <spsc/spate.hpp>

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <thread>

namespace {

struct Task {
    const std::size_t id;
    std::size_t& destroyed;

    Task(std::size_t id, std::size_t& destroyed) noexcept : id(id), destroyed(destroyed) {}
    Task(const Task&) = delete;
    Task(Task&&) = delete;
    ~Task() noexcept { ++destroyed; }
};

} // namespace

int main() {
    constexpr std::size_t total = 20'003;
    std::size_t destroyed = 0;
    spsc::spate<Task, 64> queue;
    std::size_t processed = 0;
    bool ordered = true;

    std::thread consumer([&] {
        for (;;) {
            if (queue.prefetch() == 0) {
                if (queue.finished()) break;
                std::this_thread::yield();
                continue;
            }
            const auto consumed = queue.read([&](const Task& task) noexcept {
                if (task.id != processed) ordered = false;
                ++processed;
                // 引用只在回调期间有效，之后队列负责析构。
            }, 17);
            (void)consumed;
            queue.release();   // 归还本窗口已消费的槽位
        }
    });

    // 工厂只会为实际接收的槽位调用，直接构造不可移动的 Task。
    for (std::size_t next = 0; next < total;) {
        const auto requested = std::min<std::size_t>(19, total - next);
        const auto produced = queue.write([&](std::size_t i) noexcept {
            return Task{next + i, destroyed};
        }, requested);
        next += produced;
        queue.flush();         // 一次发布本批
        if (produced == 0) std::this_thread::yield();
    }
    queue.close();
    consumer.join();

    std::cout << "processed = " << processed << ", destroyed = " << destroyed
              << ", ordered = " << std::boolalpha << ordered << '\n';
    return ordered && processed == total && destroyed == total ? 0 : 1;
}
