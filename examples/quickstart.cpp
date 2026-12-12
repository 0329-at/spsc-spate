// examples/quickstart.cpp — 最小可运行示例：生产 100 万个 u64，消费者只统计数量。
//
// 编译运行：
//   xmake run spate_quickstart
// 或不用构建系统：
//   g++ -std=c++23 -O2 -Iinclude examples/quickstart.cpp -o quickstart && ./quickstart
#include <spsc/spate.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

int main() {
    constexpr std::size_t kCap = 4096;   // 自动规整到 2 的幂；建议 >= 4 * batch
    constexpr std::size_t kBatch = 256;
    constexpr std::uint64_t kTotal = 1'000'000;

    spsc::spate<std::uint64_t> q(kCap);
    std::uint64_t received = 0;

    std::thread consumer([&] {
        std::vector<std::uint64_t> buf(kBatch);
        for (;;) {
            if (q.prefetch() == 0) {              // 一次 acquire load 打开窗口
                if (q.producer_closed()) break;   // close() 内含 flush，此时数据必已可见
                std::this_thread::yield();
                continue;
            }
            const std::size_t k = q.read(buf.data(), kBatch);
            received += k;
            q.release();                          // 归还 k 个槽位
        }
    });

    std::vector<std::uint64_t> buf(kBatch);
    std::uint64_t next = 0;
    while (next < kTotal) {
        const std::size_t n = std::min(kBatch, static_cast<std::size_t>(kTotal - next));
        for (std::size_t i = 0; i < n; ++i) buf[i] = next + i;
        const std::size_t k = q.fill(buf.data(), n);   // write + flush：每批一次发布
        next += k;
        if (k == 0) std::this_thread::yield();         // 环满：让消费者跑，不要重复 flush
    }
    q.close();                                         // 必须在生产者线程调用
    consumer.join();

    std::printf("received = %llu\n", static_cast<unsigned long long>(received));
    return received == kTotal ? 0 : 1;
}
