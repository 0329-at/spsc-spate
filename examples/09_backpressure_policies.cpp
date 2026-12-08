// 09_backpressure_policies.cpp —— 环满时的三种处理策略对比
//
// SPSC 环本身不做"满了怎么办"的决定，这是业务语义。这里把三种常见策略跑一遍：
//   A. spin_retry    : 满了就重试（无损，但生产者会阻塞，延迟抖动传导给上游）
//   B. smaller_chunk : 用 write(n) 拿"更小的一段"（无损，且不空转，批量自适应）
//   C. drop_newest   : 满了就丢当前这条（有损，但生产者延迟恒定，适合行情快照类数据）
//
// 三者跑同一份工作量、同一个慢消费者（每条 100ns），对比"收到多少条"。
// 每轮都从 spsc_ring<T>::split(kCap) 拿到新的 feed/drain。
//
// 构建：g++ -std=c++23 -O2 -Wall -Wextra -I src examples/09_backpressure_policies.cpp -o tools/_ex_09.exe

// spsc_ring.hpp 的 abort_span() 有一个未使用形参，GCC 会在 -Wextra 下报警；
// 按约定不改 src/，这里在包含头文件时局部屏蔽该诊断。
#include <frb/spsc_ring.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <utility>

namespace {

struct item {
    std::uint64_t seq;
    std::uint64_t payload;
};

constexpr std::uint64_t kItems = 200'000;
constexpr std::size_t   kCap   = 256;   // 故意做小：让"满"成为常态

// 每条消费要花多久（忙等，避免调度器把差异糊掉）
void consume_work() {
    const auto until = std::chrono::steady_clock::now() + std::chrono::nanoseconds(100);
    while (std::chrono::steady_clock::now() < until) {
    }
}

enum class policy { spin_retry, smaller_chunk, drop_newest };

const char* name_of(policy p) {
    switch (p) {
    case policy::spin_retry: return "A. 满了重试（无损）";
    case policy::smaller_chunk: return "B. 缩小批量（无损）";
    case policy::drop_newest: return "C. 丢弃新数据（有损）";
    }
    return "?";
}

void run_case(policy p) {
    auto [feed, drain] = frb::spsc_ring<item>::split(kCap);
    std::atomic<bool>          producer_done{false};
    std::atomic<std::uint64_t> received{0};

    std::thread consumer([drain = std::move(drain), &producer_done, &received]() mutable {
        std::uint64_t got = 0;
        item          v{};
        for (;;) {
            if (drain.try_pop(v)) {
                consume_work();
                ++got;
                continue;
            }
            // 没数据了：生产者已经收手且环确实空 → 退出
            if (producer_done.load(std::memory_order_acquire) && drain.empty()) {
                break;
            }
            std::this_thread::yield();
        }
        received.store(got, std::memory_order_release);
    });

    const auto    t0      = std::chrono::steady_clock::now();
    std::uint64_t pushed  = 0;
    std::uint64_t dropped = 0;

    switch (p) {
    case policy::spin_retry:
        for (std::uint64_t seq = 0; seq < kItems; ++seq) {
            const item v{seq, seq * 3};
            while (!feed.try_push(v)) {   // 无损：一直等到消费者腾出槽位
                std::this_thread::yield();
            }
            ++pushed;
        }
        break;

    case policy::smaller_chunk:
        for (std::uint64_t seq = 0; seq < kItems;) {
            auto chunk = feed.write(32);   // 环里只剩 7 个空槽就只给 7 个
            if (!chunk) {
                std::this_thread::yield();
                continue;
            }
            const std::size_t n =
                std::min<std::size_t>(chunk.capacity(), static_cast<std::size_t>(kItems - seq));
            for (std::size_t i = 0; i < n; ++i) {
                const std::uint64_t s = seq + i;
                chunk.emplace(item{s, s * 3});
            }
            chunk.commit(n);
            seq += n;
            pushed += n;
        }
        break;

    case policy::drop_newest:
        for (std::uint64_t seq = 0; seq < kItems; ++seq) {
            const item v{seq, seq * 3};
            if (feed.try_push(v)) {
                ++pushed;
            } else {
                ++dropped;   // 生产者的延迟恒定：不会因为环满而等待
            }
        }
        break;
    }

    producer_done.store(true, std::memory_order_release);
    consumer.join();

    const double elapsed_s =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const std::uint64_t got = received.load();

    std::printf("%-24s 收到 %7llu / 期望 %7llu  丢弃 %7llu  生产 %6.1f 万条/s  耗时 %.1f ms\n",
                name_of(p), static_cast<std::size_t>(got),
                static_cast<std::size_t>(kItems), static_cast<std::size_t>(dropped),
                static_cast<double>(pushed) / elapsed_s / 1e4, elapsed_s * 1e3);
}

} // namespace

int main() {
    std::printf("容量 %zu，每条消费 100ns，共 %zu 条\n\n", static_cast<std::size_t>(kCap),
                static_cast<std::size_t>(kItems));
    run_case(policy::spin_retry);
    run_case(policy::smaller_chunk);
    run_case(policy::drop_newest);
    std::puts("\n结论：要慢就慢在生产者（A/B 无损），要快就允许丢（C 有损但尾延迟可控）。");
    return 0;
}
