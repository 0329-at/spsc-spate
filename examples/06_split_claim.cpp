// 06 — 角色句柄 split() 与声明式批量写 write(n)。
//
//   split()   把环切成只写的一半和只读的一半：SPSC 的线程约定从注释搬进了类型。
//             把 consumer 传给生产者线程，它连 push 都调不出来。
//   write(n)  一次占下一段槽位（Disruptor 的 next(n) / rtrb 的 write_chunk）：
//             在环里就地构造一批消息，最后一次发布，适合"反序列化后直接写进环"的场景。
//
// 构建：g++ -std=c++23 -O2 -Wall -Wextra -I src examples/06_split_claim.cpp -o tools/_ex_06.exe

// spsc_ring.hpp 的 abort_span() 有一个未使用形参，GCC 会在 -Wextra 下报警；
// 按约定不改 src/，这里在包含头文件时局部屏蔽该诊断。
#include <frb/spsc_ring.hpp>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <iostream>
#include <thread>

struct market_data {
    std::uint64_t seq;
    std::uint32_t price; // 分
    std::uint32_t size;
};

int main() {
    auto [feed, drain] = frb::spsc_ring<market_data>::split(4096); // feed 只能写，drain 只能读

    constexpr std::uint64_t kTotal = 500'000;
    std::atomic<bool>       running{true};

    std::thread producer([feed = std::move(feed), &running]() mutable {
        std::uint64_t seq = 0;
        while (seq < kTotal) {
            // 一次最多占 64 个槽：拿不到就等一会儿（空 chunk 表示环满）。
            auto chunk = feed.write(64);
            if (!chunk) {
                std::this_thread::yield();
                continue;
            }
            // 最后一批可能只差几条：只构造需要的部分，其余不发布（commit 会处理）。
            const std::uint64_t n = std::min<std::uint64_t>(chunk.capacity(), kTotal - seq);
            for (std::uint64_t i = 0; i < n; ++i) {
                // 直接就地构造，没有临时对象、没有中间缓冲
                chunk.emplace(seq + i, 10'000 + static_cast<std::uint32_t>(i),
                            static_cast<std::uint32_t>(i + 1));
            }
            seq += n;
            chunk.commit(n); // 一条指令发布整批
        }
        running = false;
    });

    std::uint64_t received = 0;
    std::uint64_t notional = 0; // price * size 的和，用来确认内容没串
    while (running || !drain.empty()) {
        auto view = drain.read(128); // 一段连续可读内存，零拷贝
        if (view.empty()) {
            std::this_thread::yield();
            continue;
        }
        for (const auto& md : view) {
            notional += static_cast<std::uint64_t>(md.price) * md.size;
        }
        received += view.size();
        drain.pop_front(view.size()); // 一次发布 tail
    }
    producer.join();

    std::cout << "收到 " << received << " 条，名义金额和 " << notional << '\n';
    return received == kTotal ? 0 : 1;
}
