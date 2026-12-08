// 10_stage_pipeline.cpp —— 三阶段流水线：生成 → 解码/变换 → 聚合
//
// 四条线程、两段环，每段环都用 split() 拆成单向句柄：
//
//   generator ──(raw 环)──> transformer ──(event 环)──> aggregator
//
// 顺带演示：
//   * 两段都用 `spsc_ring<T>::split(容量)` 一步拿到 feed/drain；
//   * 变换阶段用 `try_pop()` 的 optional 形态（没有默认构造也能收）；
//   * 聚合阶段用 `read` + `pop_front` 零拷贝批量扫；
//   * 关闭时用"总条数"而不是 sentinel，避免把控制消息混进数据流。
//
// 编译：g++ -std=c++23 -O2 -Wall -Wextra -I src examples/10_stage_pipeline.cpp -o tools/_ex_10.exe

#include <frb/spsc_ring.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <utility>

namespace {

struct raw {
    std::uint64_t seq;
    std::uint32_t kind;     // 0 / 1 / 2
    std::uint64_t payload;
};

struct event {
    std::uint64_t seq;
    std::uint64_t value;
};

constexpr std::uint64_t kTotal = 300'000;

} // namespace

int main() {
    auto [in_feed, in_drain]   = frb::spsc_ring<raw>::split(4096);  // 数据区一次分配
    auto [out_feed, out_drain] = frb::spsc_ring<event>::split(1000); // 运行期容量，就是 1000

    const auto egress_capacity = out_drain.capacity(); // 句柄 move 进线程前先记下

    std::atomic<std::uint64_t> transformed{0};
    std::atomic<std::uint64_t> aggregated{0};
    std::uint64_t              checksum = 0;

    const auto t0 = std::chrono::steady_clock::now();

    std::thread generator([in_feed = std::move(in_feed)]() mutable {
        for (std::uint64_t seq = 0; seq < kTotal; ++seq) {
            const raw r{seq, static_cast<std::uint32_t>(seq % 3), seq * 7 + 3};
            while (!in_feed.try_push(r)) {   // 第一段：满了就重试（无损）
                std::this_thread::yield();
            }
        }
    });

    std::thread transformer([in_drain = std::move(in_drain), out_feed = std::move(out_feed),
                             &transformed]() mutable {
        std::uint64_t got = 0;
        while (got < kTotal) {
            auto r = in_drain.try_pop();   // optional<raw>：没有默认构造也照收
            if (!r) {
                std::this_thread::yield();
                continue;
            }
            std::uint64_t v = 0;
            switch (r->kind) {
            case 0: v = r->payload * 2; break;
            case 1: v = r->payload + 11; break;
            default: v = r->payload ^ 0x5adULL; break;
            }
            while (!out_feed.try_push(event{r->seq, v})) {   // 第二段同样无损
                std::this_thread::yield();
            }
            ++got;
        }
        transformed.store(got, std::memory_order_release);
    });

    std::thread aggregator([out_drain = std::move(out_drain), &checksum, &aggregated]() mutable {
        std::uint64_t got = 0;
        while (got < kTotal) {
            auto run = out_drain.read(64);
            if (run.empty()) {
                std::this_thread::yield();
                continue;
            }
            for (const event& e : run) {
                checksum += e.value;
                ++got;
            }
            out_drain.pop_front(run.size());
        }
        aggregated.store(got, std::memory_order_release);
    });

    generator.join();
    transformer.join();
    aggregator.join();

    const double elapsed_s =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("transformed  : %zu\n", static_cast<std::size_t>(transformed.load()));
    std::printf("aggregated   : %zu\n", static_cast<std::size_t>(aggregated.load()));
    std::printf("checksum     : %zu\n", static_cast<std::size_t>(checksum));
    std::printf("throughput   : %.1f M 条/s（端到端，两段环）\n",
                static_cast<double>(kTotal) / elapsed_s / 1e6);
    std::printf("egress 容量  : %zu（请求 1000）\n",
                static_cast<std::size_t>(egress_capacity));
    return aggregated.load() == kTotal ? 0 : 1;
}
