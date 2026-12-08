// 07_api_tour.cpp —— 把新 API 的每个接口都跑一遍，输出 PASS/FAIL 计数。
//
// 巡览顺序：
//   环（构造 / 容量 / 移动 / 空环）→ split 得到 feed/drain →
//   写侧（try_push / push / write）→ 读侧（try_pop / pop / read / pop_front /
//   consume / clear / wait_pop）→ 观测五件套 → 分配器（get_allocator）→
//   零拷贝（write_span）→ 阻塞。
//
// 这是文档的"可执行版本"：docs/API.md 的示例片段都取自这里（稍作裁剪）。
// 构建：g++ -std=c++23 -O2 -Wall -Wextra -I src examples/07_api_tour.cpp -o tools/_ex_07.exe

// spsc_ring.hpp 的 abort_span() 有一个未使用形参，GCC 会在 -Wextra 下报警；
// 按约定不改 src/，这里在包含头文件时局部屏蔽该诊断。
#include "frb/spsc_ring.hpp"
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;

#define REQUIRE(cond)                                                              \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::printf("  FAIL  %s:%d  %s\n", __FILE__, __LINE__, #cond);         \
            ++g_failures;                                                          \
        }                                                                          \
    } while (false)

void banner(const char* title) { std::printf("[%s]\n", title); }

// 无默认构造、带 std::string 的载荷：API 文档里「载荷要求」一节的例子
struct order {
    std::uint64_t id{0};
    std::uint32_t qty{0};
    std::string   symbol;

    order(std::uint64_t i, std::uint32_t q, std::string s)
        : id(i), qty(q), symbol(std::move(s)) {}
};

// 统计析构次数：验证"环析构会销毁没取走的元素"
struct counted {
    static inline int live = 0;
    int               v{0};
    counted() { ++live; }
    explicit counted(int x) : v(x) { ++live; }
    counted(counted&& o) noexcept : v(o.v) { ++live; }
    counted& operator=(counted&& o) noexcept {
        v = o.v;
        return *this;
    }
    ~counted() { --live; }
};

// 用 concept 检查能力：环本身没有 push/pop/write/read，只有句柄有。
template <class Ring>
concept can_try_push = requires(Ring& r) { r.try_push(1); };
template <class Ring>
concept can_try_pop = requires(Ring& r) { r.try_pop(std::declval<int&>()); };
template <class Ring>
concept can_write = requires(Ring& r) { r.write(1); };
template <class Ring>
concept can_read = requires(Ring& r) { r.read(1); };

void section_ring() {
    banner("1. 环：构造、容量、移动、空环");

    frb::spsc_ring<std::uint64_t> ring(1000); // 容量就是 1000
    REQUIRE(ring.capacity() == 1000);
    REQUIRE(ring.capacity() == 1000u);
    REQUIRE(ring.get_allocator() == std::allocator<std::uint64_t>{});

    frb::spsc_ring<std::uint64_t> dyn{1000};
    REQUIRE(dyn.capacity() == 1000);

    frb::spsc_ring<int> zero{0}; // 容量 0：永远为空
    REQUIRE(zero.capacity() == 0);

    // 环本身没有读写方法：读写能力只存在于 split() 出来的句柄上。
    static_assert(!can_try_push<frb::spsc_ring<int>>);
    static_assert(!can_try_pop<frb::spsc_ring<int>>);
    static_assert(!can_write<frb::spsc_ring<int>>);
    static_assert(!can_read<frb::spsc_ring<int>>);
    static_assert(can_try_push<frb::producer<int>>);
    static_assert(can_try_pop<frb::consumer<int>>);
    static_assert(can_write<frb::producer<int>>);
    static_assert(can_read<frb::consumer<int>>);

    using ring_t = frb::spsc_ring<std::uint64_t>;
    static_assert(!std::is_copy_constructible_v<ring_t>);
    static_assert(std::is_nothrow_move_constructible_v<ring_t>);

    // 移动只搬所有权：源变成 capacity()==0 的空壳。
    ring_t src(64);
    ring_t moved = std::move(src);
    REQUIRE(moved.capacity() == 64);
    REQUIRE(src.capacity() == 0);

    bool threw = false;
    try {
        frb::spsc_ring<int> too_big{std::size_t{1} << 63};
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    REQUIRE(threw);
}

void section_split() {
    banner("2. split()：静态一步、右值交出存储、工厂");

    auto [feed, drain] = frb::spsc_ring<std::uint64_t>::split(16); // 一步到位
    REQUIRE(feed.capacity() == 16);
    REQUIRE(drain.capacity() == 16);
    REQUIRE(feed.empty());
    REQUIRE(drain.empty());
    REQUIRE(feed.remaining_capacity() == 16);

    frb::spsc_ring<std::uint64_t> shell(8);
    auto [sf, sd] = std::move(shell).split(); // 交出存储后 shell 是空壳
    REQUIRE(sf.capacity() == 8);
    REQUIRE(sd.capacity() == 8);
    REQUIRE(shell.capacity() == 0);

    auto [ff, dd] = frb::make_ring_pair<std::uint64_t>(4); // 工厂
    REQUIRE(ff.capacity() == 4);
    REQUIRE(dd.capacity() == 4);
    REQUIRE(ff.try_push(std::uint64_t{1}));
    std::uint64_t v = 0;
    REQUIRE(dd.try_pop(v));
    REQUIRE(v == 1);
}

void section_write() {
    banner("3. 写侧：try_push / push / try_push(span) / write");

    auto [feed, drain] = frb::spsc_ring<std::uint64_t>::split(128);

    REQUIRE(feed.try_push(42));               // 就地构造
    REQUIRE(feed.try_push(std::uint64_t{9})); // 移动
    const std::uint64_t x = 10;
    feed.push(x);                             // push：满时自旋，这里一定成功
    REQUIRE(feed.size() == 3);

    std::vector<std::uint64_t> src(64);
    for (std::size_t i = 0; i < src.size(); ++i) {
        src[i] = i;
    }
    REQUIRE(feed.try_push(src) == 64); // 左值 vector 隐式转成 span<const T>
    REQUIRE(feed.size() == 67);

    auto w = feed.write(4); // 一次占 4 个槽位
    REQUIRE(static_cast<bool>(w));
    REQUIRE(w.capacity() == 4);
    for (std::size_t i = 0; i < 4; ++i) {
        REQUIRE(w.emplace(1000 + i) != nullptr);
    }
    REQUIRE(w.size() == 4);
    w.commit(); // 发布全部已构造的
    REQUIRE(feed.size() == 71);
    REQUIRE(drain.size() == 71); // 两半读到的是同一个控制块

    while (feed.remaining_capacity() != 0) {
        REQUIRE(feed.try_push(std::uint64_t{0}));
    }
    REQUIRE(feed.full());
    REQUIRE(!feed.try_push(std::uint64_t{99})); // 满了返回 false，不阻塞
}

void section_read() {
    banner("4. 读侧：try_pop / pop / read / pop_front / consume / clear");

    auto [feed, drain] = frb::spsc_ring<std::uint64_t>::split(32);
    for (std::uint64_t i = 1; i <= 10; ++i) {
        REQUIRE(feed.try_push(i));
    }

    std::uint64_t v = 0;
    REQUIRE(drain.try_pop(v)); // 引用版
    REQUIRE(v == 1);

    drain.pop(v); // 自旋版：有数据立即返回
    REQUIRE(v == 2);

    std::optional<std::uint64_t> got = drain.try_pop(); // optional 版
    REQUIRE(got.has_value());
    REQUIRE(*got == 3);

    std::vector<std::uint64_t> dst(3);
    REQUIRE(drain.try_pop(dst) == 3); // 批量
    REQUIRE(dst[0] == 4 && dst[2] == 6);

    REQUIRE(drain.front() != nullptr); // 零拷贝看队首
    REQUIRE(*drain.front() == 7);
    drain.pop_front(); // 释放 1 条
    REQUIRE(*drain.front() == 8);

    const std::span<const std::uint64_t> view = drain.read(2); // 连续一段
    REQUIRE(view.size() == 2);
    REQUIRE(view[0] == 8 && view[1] == 9);
    drain.pop_front(view.size());
    REQUIRE(*drain.front() == 10);

    std::uint64_t sum = 0;
    REQUIRE(drain.consume([&sum](const std::uint64_t& n) { sum += n; }) == 1);
    REQUIRE(sum == 10);
    REQUIRE(drain.empty());

    for (std::uint64_t i = 1; i <= 6; ++i) {
        REQUIRE(feed.try_push(i));
    }
    std::uint64_t first = 0;
    REQUIRE(drain.consume(3, [&first](const std::uint64_t& n) { first += n; }) == 3);
    REQUIRE(first == 6); // 1+2+3
    REQUIRE(drain.size() == 3);
    drain.clear(); // 丢弃剩余 3 条
    REQUIRE(drain.empty());

    // 元素生命周期：clear() 与句柄析构都会销毁没取走的元素。
    {
        auto [cf, cd] = frb::spsc_ring<counted>::split(8);
        REQUIRE(cf.try_push(1));
        REQUIRE(cf.try_push(2));
        REQUIRE(counted::live == 2);
        cd.clear();
        REQUIRE(counted::live == 0);
        REQUIRE(cf.try_push(3));
        REQUIRE(counted::live == 1);
    }
    REQUIRE(counted::live == 0);
}

void section_observation() {
    banner("5. 观测五件套：size / empty / full / remaining_capacity / capacity");

    auto [feed, drain] = frb::spsc_ring<std::uint64_t>::split(8);
    REQUIRE(feed.capacity() == 8 && drain.capacity() == 8);
    REQUIRE(feed.empty() && drain.empty());
    REQUIRE(!feed.full() && !drain.full());
    REQUIRE(feed.size() == 0 && drain.size() == 0);
    REQUIRE(feed.remaining_capacity() == 8 && drain.remaining_capacity() == 8);

    for (int i = 0; i < 8; ++i) {
        REQUIRE(feed.try_push(static_cast<std::uint64_t>(i)));
    }
    REQUIRE(feed.full() && drain.full());
    REQUIRE(feed.size() == 8 && drain.size() == 8);
    REQUIRE(feed.remaining_capacity() == 0 && drain.remaining_capacity() == 0);
}

void section_allocator() {
    banner("6. 分配器：get_allocator");

    std::allocator<std::uint64_t> alloc;
    frb::spsc_ring<std::uint64_t> ring(64, alloc);
    REQUIRE(ring.get_allocator() == alloc);

    auto [feed, drain] = std::move(ring).split();
    REQUIRE(feed.get_allocator() == alloc);
    REQUIRE(drain.get_allocator() == alloc);
    REQUIRE(feed.capacity() == 64);
    REQUIRE(ring.capacity() == 0); // 交出存储后是空壳

    frb::spsc_ring<std::uint64_t> empty_ring(0);
    REQUIRE(empty_ring.get_allocator() == std::allocator<std::uint64_t>{});
}

void section_zero_copy() {
    banner("7. 零拷贝写：write_span 的 emplace / at / commit / abort");

    auto [feed, drain] = frb::spsc_ring<order>::split(8);

    auto   w    = feed.write(1);
    REQUIRE(static_cast<bool>(w));
    REQUIRE(w.capacity() == 1);
    order* slot = w.try_emplace(1, 100, "MSFT");
    REQUIRE(slot != nullptr);
    REQUIRE(w.size() == 1);
    REQUIRE(w.at(0) == slot); // at(i)：第 i 条已构造对象
    slot->qty = 250;          // 提交前可以原地改
    REQUIRE(feed.size() == 0); // 还没 commit：消费者看不到
    w.commit();
    REQUIRE(feed.size() == 1);

    auto w2 = feed.write(1);
    REQUIRE(w2.try_emplace(2, 1, "CANCEL") != nullptr);
    w2.abort(); // 销毁并归还槽位
    REQUIRE(feed.size() == 1);

    // 未收尾的 write() 会挡住后续写
    auto w3 = feed.write(1);
    REQUIRE(w3.try_emplace(3, 1, "PENDING") != nullptr);
    REQUIRE(!feed.try_push(4, 1, "BLOCKED"));
    REQUIRE(feed.try_push(std::span<const order>()) == 0);
    w3.abort();
    REQUIRE(feed.try_push(4, 1, "OK"));
    REQUIRE(feed.size() == 2);

    // commit(n)：只发布前 n 条，其余构造了就销毁
    auto batch = feed.write(4);
    REQUIRE(batch.capacity() == 4);
    for (int i = 0; i < 4; ++i) {
        REQUIRE(batch.emplace(10 + i, 1, "BATCH") != nullptr);
    }
    REQUIRE(batch.size() == 4);
    batch.commit(2);
    REQUIRE(feed.size() == 4);

    auto first = drain.try_pop<order>(); // 第 1 条：提交前原地改过的值应被保留
    REQUIRE(first.has_value());
    REQUIRE(first->id == 1);
    REQUIRE(first->qty == 250);
    REQUIRE(first->symbol == "MSFT");
    REQUIRE(drain.try_pop<order>()->id == 4);   // w3 写、abort 后又重新 push 的
    REQUIRE(drain.try_pop<order>()->id == 10);  // commit(n) 只发布了前 2 条
    REQUIRE(drain.try_pop<order>()->id == 11);
    REQUIRE(drain.empty());
}

void section_blocking() {
    banner("8. 阻塞等待 wait_pop / wait_pop_for / wait_pop_until");

    // 一直等：生产者把 100 条放进环。
    {
        auto [feed, drain] = frb::spsc_ring<int>::split(8);
        std::thread producer([feed = std::move(feed)]() mutable {
            for (int i = 0; i < 100; ++i) {
                while (!feed.try_push(i)) {
                    std::this_thread::yield();
                }
            }
        });

        int sum = 0;
        for (int i = 0; i < 100; ++i) {
            int v = -1;
            drain.wait_pop(v); // 无数据时阻塞（Linux futex / Windows condvar 代理）
            sum += v;
        }
        producer.join();
        REQUIRE(sum == 4950);
    }

    // 超时版：空环上等待 2ms 返回 false；有数据时立即返回。
    {
        auto [feed, drain] = frb::spsc_ring<int>::split(8);
        int nothing = 0;
        const auto t0 = std::chrono::steady_clock::now();
        REQUIRE(!drain.wait_pop_for(nothing, std::chrono::milliseconds(2)));
        const auto elapsed = std::chrono::steady_clock::now() - t0;
        REQUIRE(elapsed >= std::chrono::milliseconds(1));

        REQUIRE(feed.try_push(123));
        std::optional<int> got = drain.wait_pop_for(std::chrono::milliseconds(5));
        REQUIRE(got.has_value() && *got == 123);
    }

    // 绝对超时版：数据在 deadline 之前到达；deadline 已过则立即返回 false。
    {
        auto [feed, drain] = frb::spsc_ring<int>::split(8);
        std::thread late_producer([feed = std::move(feed)]() mutable {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            while (!feed.try_push(321)) {
                std::this_thread::yield();
            }
        });
        int until_value = 0;
        REQUIRE(drain.wait_pop_until(until_value,
                                     std::chrono::steady_clock::now() + std::chrono::seconds(2)));
        REQUIRE(until_value == 321);
        late_producer.join();

        REQUIRE(!drain.wait_pop_until(
            until_value, std::chrono::steady_clock::now() - std::chrono::milliseconds(1)));
    }
}

} // namespace

int main() {
    section_ring();
    section_split();
    section_write();
    section_read();
    section_observation();
    section_allocator();
    section_zero_copy();
    section_blocking();

    if (g_failures == 0) {
        std::printf("\n所有 API 演示通过。\n");
        return 0;
    }
    std::printf("\n%d 处失败。\n", g_failures);
    return 1;
}
