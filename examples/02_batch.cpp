// 02 — 批量收发：用 try_push(span) / try_pop(span) 摊销跨核往返；用 read / pop_front 零拷贝扫描。
//
// 为什么批量更快：单条路径每条都要"发布游标 + 对方 acquire 读"，批量时这些成本被一条消息摊薄，
// 而且连续槽位可以一次 memcpy（trivially copyable 类型）而不是逐条拷贝。
//
// 构建：g++ -std=c++23 -O2 -Wall -Wextra -I src examples/02_batch.cpp -o tools/_ex_02.exe

#include <frb/spsc_ring.hpp>

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr std::uint64_t kTotal = 1'000'000;
constexpr std::size_t   kBatch = 64;

} // namespace

int main() {
    auto [feed, drain] = frb::spsc_ring<std::uint64_t>::split(8192);

    std::thread producer([feed = std::move(feed)]() mutable {
        std::vector<std::uint64_t> outbox(kBatch);
        std::uint64_t              produced = 0;
        while (produced < kTotal) {
            const auto n = static_cast<std::size_t>(
                std::min<std::uint64_t>(kBatch, kTotal - produced));
            for (std::size_t i = 0; i < n; ++i) {
                outbox[i] = produced + i;
            }
            // 左值 vector 直接传：形参是 std::span<const T>，隐式转换即可（右值会被拒绝）。
            const auto written = feed.try_push(outbox);
            produced += written;
            if (written < n) {
                std::this_thread::yield(); // 只写进去一部分（环快满了），下一轮继续
            }
        }
    });

    std::vector<std::uint64_t> inbox(kBatch);
    std::uint64_t              received = 0;
    std::uint64_t              checksum = 0;
    while (received < kTotal) {
        const auto got = drain.try_pop(inbox);
        if (got == 0) {
            std::this_thread::yield();
            continue;
        }
        for (std::size_t i = 0; i < got; ++i) {
            checksum += inbox[i];
        }
        received += got;
    }
    producer.join();

    std::cout << "[bulk] 收到 " << received << " 条，校验和 " << checksum << '\n';
    if (received != kTotal) {
        return 1;
    }

    // ---- 零拷贝扫描：read(n) 给出一段连续可读内存，处理完用 pop_front(n) 一次性释放 ----
    auto [scan_feed, scan_drain] = frb::spsc_ring<std::uint64_t>::split(256);
    for (std::uint64_t i = 0; i < 100; ++i) {
        (void)scan_feed.try_push(i);
    }
    std::uint64_t total = 0;
    for (auto run = scan_drain.read(32); !run.empty(); run = scan_drain.read(32)) {
        for (const auto v : run) {
            total += v;
        }
        scan_drain.pop_front(run.size()); // 一次发布 tail，而不是 32 次
    }
    std::cout << "[read/pop_front] 合计 " << total << "（期望 4950）\n";
    return total == 4950 ? 0 : 1;
}
