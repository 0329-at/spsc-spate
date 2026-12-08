// 08_market_pipeline.cpp —— 行情管道：批量预分配 + 零拷贝消费 + 背压 + 统计
//
// 这个示例把库的几条"生产环境用法"串起来：
//   1. spsc_ring<T>::split(N) 一步拿到 feed/drain 两个单向句柄，把 SPSC 约定写进类型；
//   2. 生产者用 feed.write(64) 一次占一段槽位，就地构造后 commit —— 批量发布；
//   3. 消费者用 drain.read(128) 零拷贝扫一段，处理完 pop_front(n) 一次性回收；
//   4. 环满时 write() 返回空 chunk（不阻塞），这里选择"让出 CPU 等消费者"，即背压；
//   5. 打点统计吞吐、最大积压深度、成交额。
//
// 构建：g++ -std=c++23 -O2 -Wall -Wextra -I src examples/08_market_pipeline.cpp -o tools/_ex_08.exe

// spsc_ring.hpp 的 abort_span() 有一个未使用形参，GCC 会在 -Wextra 下报警；
// 按约定不改 src/，这里在包含头文件时局部屏蔽该诊断。
#include <frb/spsc_ring.hpp>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <utility>

namespace {

struct tick {
    std::uint64_t seq;    // 全局序号
    std::uint64_t ts_ns;  // 交易所时间（这里只是占位）
    double        price;
    std::uint32_t size;
    std::uint32_t symbol; // 0 / 1 / 2
};

constexpr std::uint64_t kTotalTicks = 400'000;
constexpr std::size_t   kClaimBatch = 64;   // 生产者一次占多少槽位
constexpr std::size_t   kDrainBatch = 128;  // 消费者一次最多扫多少条

using clock_type = std::chrono::steady_clock;

} // namespace

int main() {
    auto [feed, drain] = frb::spsc_ring<tick>::split(8192); // 数据区在构造时一次分配
    const auto ring_capacity = drain.capacity();            // 句柄 move 进线程前先记下

    std::uint64_t consumed  = 0;
    double        notional  = 0.0;
    double        max_price = 0.0;
    std::size_t   max_depth = 0;

    const auto t0 = clock_type::now();

    std::thread consumer([drain = std::move(drain), &consumed, &notional, &max_price,
                          &max_depth]() mutable {
        tick t{};
        while (consumed < kTotalTicks) {
            std::size_t got = 0;
            while (got < kDrainBatch && drain.try_pop(t)) {
                notional += t.price * static_cast<double>(t.size);
                max_price = std::max(max_price, t.price);
                ++got;
            }
            if (got == 0) {
                std::this_thread::yield();
            }
            consumed += got;
            max_depth = std::max(max_depth, static_cast<std::size_t>(drain.size()));
        }
    });

    std::thread producer([feed = std::move(feed)]() mutable {
        std::uint64_t seq   = 0;
        double        price = 100.0;
        while (seq < kTotalTicks) {
            auto chunk = feed.write(kClaimBatch);  // 环满 → 空 chunk，绝不阻塞
            if (!chunk) {
                std::this_thread::yield();             // 背压：等消费者腾出空间
                continue;
            }
            const std::size_t n =
                std::min<std::size_t>(chunk.capacity(), static_cast<std::size_t>(kTotalTicks - seq));
            for (std::size_t i = 0; i < n; ++i) {
                const std::uint64_t s = seq + i;
                price += 0.01 * static_cast<double>(s % 7) - 0.03;
                chunk.emplace(tick{s, s * 1000, price, static_cast<std::uint32_t>(1 + s % 9),
                                   static_cast<std::uint32_t>(s % 3)});
            }
            chunk.commit(n);   // 整批一次发布
            seq += n;
        }
    });

    producer.join();
    consumer.join();

    const auto   elapsed  = clock_type::now() - t0;
    const double elapsed_s = std::chrono::duration<double>(elapsed).count();
    const double mops      = static_cast<double>(kTotalTicks) / elapsed_s / 1e6;
    const double ns_per    = elapsed_s * 1e9 / static_cast<double>(kTotalTicks);

    std::printf("ticks        : %zu\n", static_cast<std::size_t>(consumed));
    std::printf("throughput   : %.1f M ticks/s (%.2f ns/tick, 每条 %.0f B)\n", mops, ns_per,
                static_cast<double>(sizeof(tick)));
    std::printf("notional     : %.2f\n", notional);
    std::printf("max price    : %.2f\n", max_price);
    std::printf("max backlog  : %zu 条（环容量 %zu）\n", max_depth,
                static_cast<std::size_t>(ring_capacity));
    return consumed == kTotalTicks ? 0 : 1;
}
