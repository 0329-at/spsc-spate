// 03 — 两阶段发布：write / emplace / commit / abort。
//
// 适用场景：消息构造昂贵，或者希望"先占位、再原地填充"（例如反序列化直接写进槽位、
// 或者解析网络包时先拿到位置再决定要不要提交）。
//
// 构建：g++ -std=c++23 -O2 -Wall -Wextra -I src examples/03_zero_copy.cpp -o tools/_ex_03.exe

#include <frb/spsc_ring.hpp>

#include <cstdint>
#include <iostream>
#include <string>
#include <thread>
#include <utility>

namespace {

// 故意不给默认构造：环里的元素是就地构造的，不需要 T 可默认构造。
struct order {
    std::uint64_t id;
    std::uint32_t qty;
    std::string   symbol;

    order(std::uint64_t i, std::uint32_t q, std::string s)
        : id(i), qty(q), symbol(std::move(s)) {}
};

void publish(frb::producer<order>& feed, std::uint64_t id, std::uint32_t qty, const char* symbol) {
    auto w = feed.write(1);
    if (!w) {
        return;
    }
    order* o = w.emplace(id, qty, symbol);
    o->qty += 0; // 提交前可以随便改（这条还不是共享数据）
    w.commit();
}

} // namespace

int main() {
    auto [feed, drain] = frb::spsc_ring<order>::split(64);

    std::thread consumer([drain = std::move(drain)]() mutable {
        std::uint64_t seen = 0;
        std::uint64_t lots = 0;
        while (seen < 4) {
            order o{0, 0, {}};
            if (drain.try_pop(o)) {
                lots += o.qty;
                ++seen;
                std::cout << "  消费 #" << o.id << ' ' << o.symbol << " x" << o.qty << '\n';
            } else {
                std::this_thread::yield();
            }
        }
        std::cout << "  合计 qty = " << lots << '\n';
    });

    // 零拷贝写：write(1) 拿一个可写槽位，在槽内就地构造；commit 才让消费者看见。
    {
        auto w = feed.write(1);
        order* o = w.emplace(1, 100, "AAPL");
        o->qty += 50; // 提交前可以随便改
        w.commit();
    }
    // abort：占到了槽位但决定不提交 —— 元素被销毁，游标不推进，槽位回到可用状态。
    {
        auto w = feed.write(1);
        w.emplace(2, 0, "CANCELLED");
        w.abort();
    }
    publish(feed, 3, 200, "MSFT");
    publish(feed, 4, 300, "NVDA");
    publish(feed, 5, 400, "TSLA");
    consumer.join();

    // 逐条取空积压：try_pop 一遍就是最朴素的消费循环。
    auto [num_feed, num_drain] = frb::spsc_ring<int>::split(128);
    for (int i = 1; i <= 10; ++i) {
        (void)num_feed.try_push(i * i);
    }
    int           v   = 0;
    std::uint64_t sum = 0;
    std::uint64_t n   = 0;
    while (num_drain.try_pop(v)) {
        sum += static_cast<std::uint64_t>(v);
        ++n;
    }
    std::cout << "[try_pop] 处理 " << n << " 条，平方和 " << sum << "（期望 385）\n";
    return sum == 385 ? 0 : 1;
}
