// 01 — 最小可用示例：一个生产者线程 + 一个消费者线程，100 万条消息。
//
// 演示：split() 把环拆成 feed（只写）/ drain（只读）两半；try_push / try_pop 的
// "可能失败"语义，以及环满/环空时如何退让（yield）。
//
// 构建：g++ -std=c++23 -O2 -Wall -Wextra -I src examples/01_basic.cpp -o tools/_ex_01.exe

#include <frb/spsc_ring.hpp>

#include <cstdint>
#include <iostream>
#include <thread>
#include <utility>

namespace {

constexpr std::uint64_t kCount = 1'000'000;

struct message {
    std::uint64_t seq;
    std::uint64_t payload;
};

} // namespace

int main() {
    // 容量 1024 条：满时 try_push 返回 false，不会阻塞、不会覆盖。
    // 环本身没有 try_push/try_pop，先 split 出两个单向句柄。
    auto [feed, drain] = frb::spsc_ring<message>::split(1024);

    // producer 是 move-only：把 feed 移进生产者线程，主线程只剩 drain。
    std::thread producer([feed = std::move(feed)]() mutable {
        for (std::uint64_t i = 0; i < kCount;) {
            if (feed.try_push(message{.seq = i, .payload = i * 3})) {
                ++i; // 成功才推进序号
            } else {
                std::this_thread::yield(); // 环满：让出 CPU，等消费者腾位置
            }
        }
    });

    std::uint64_t next = 0;
    std::uint64_t sum  = 0;
    while (next < kCount) {
        message m{};
        if (drain.try_pop(m)) {
            if (m.seq != next) {
                std::cerr << "顺序错乱：期望 " << next << "，实际 " << m.seq << '\n';
                return 1;
            }
            sum += m.payload;
            ++next;
        } else {
            std::this_thread::yield(); // 环空：让出 CPU
        }
    }
    producer.join();

    std::cout << "收到 " << next << " 条，校验和 " << sum << "（期望 " << kCount * (kCount - 1) / 2 * 3
              << "）\n";
    return sum == kCount * (kCount - 1) / 2 * 3 ? 0 : 1;
}
