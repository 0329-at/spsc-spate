// 04 — 阻塞等待：wait_pop（没数据就睡，有数据立刻返回）。
//
// 注意：wait_pop 在 Linux 上走 futex（唤醒 1~3µs），在 Windows/MinGW 上走 libstdc++ 的
// mutex+condvar 代理（等待期间不占 CPU，唤醒约 200µs）；语义一致，成本不同。
//
// 关闭长跑消费者用"哨兵值"：生产者最后塞一条 kStop，消费者收到就退出。
// （带超时的 wait_pop_for 属于非核心接口，已从库中移除。）
//
// 构建：g++ -std=c++23 -O2 -Wall -Wextra -I src examples/04_blocking.cpp -o tools/_ex_04.exe

#include <frb/spsc_ring.hpp>

#include <chrono>
#include <cstdint>
#include <iostream>
#include <thread>
#include <utility>

namespace {
constexpr int kStop = -1;
} // namespace

int main() {
    auto [feed, drain] = frb::spsc_ring<int>::split(256);
    std::uint64_t sum  = 0;

    std::thread consumer([drain = std::move(drain), &sum]() mutable {
        for (;;) {
            int v = 0;
            drain.wait_pop(v); // 没数据就睡，有数据立刻返回
            if (v == kStop) {
                break;
            }
            sum += static_cast<std::uint64_t>(v);
        }
    });

    for (int i = 1; i <= 1000; ++i) {
        while (!feed.try_push(i)) {
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    }
    while (!feed.try_push(kStop)) {
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    consumer.join();
    std::cout << "[wait_pop] 收到 1..1000，和 = " << sum << "（期望 500500）\n";
    if (sum != 500500) {
        return 1;
    }

    std::cout << "ok\n";
    return 0;
}
