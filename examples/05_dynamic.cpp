// 05 — 容量在运行期给定：spsc_ring<T>(n) 与工厂 frb::make_ring_pair<T>(n)。
//
// 什么时候用它：容量在编译期拿不到（读配置、按 CPU/内存预算算），
// 或者要把环放到堆上、在构造时才决定大小。数据区在构造时分配一次，
// 之后所有操作都不再分配。
//
// 移动语义：spsc_ring 只搬所有权（源变成 capacity()==0 的空壳）；
// std::move(ring).split() 交出存储后，环本身同样是空壳。
//
// 构建：g++ -std=c++23 -O2 -Wall -Wextra -I src examples/05_dynamic.cpp -o tools/_ex_05.exe

#include <frb/spsc_ring.hpp>

#include <cstdint>
#include <iostream>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>

int main() {
    // 容量就是构造参数：1000 就是 1000（任意容量，不取整，见 DESIGN.md §32）。
    auto [feed, drain] = frb::spsc_ring<std::uint64_t>::split(1000);
    std::cout << "请求 1000，实际容量 " << feed.capacity() << '\n';
    if (feed.capacity() != 1000) {
        return 1;
    }

    // 任意容量都精确生效（不取整）；槽位在构造时一次分配。
    std::thread producer([feed = std::move(feed)]() mutable {
        for (std::uint64_t i = 0; i < 100'000; ++i) {
            while (!feed.try_push(i)) {
                std::this_thread::yield();
            }
        }
    });
    std::uint64_t sum = 0;
    for (std::uint64_t got = 0; got < 100'000;) {
        std::uint64_t v = 0;
        if (drain.try_pop(v)) {
            sum += v;
            ++got;
        } else {
            std::this_thread::yield();
        }
    }
    producer.join();
    std::cout << "和 = " << sum << '\n';

    // 可移动、不可拷贝（移动的前提：两侧线程都闲着）。
    using ring_t = frb::spsc_ring<std::uint64_t>;
    static_assert(!std::is_copy_constructible_v<ring_t>);
    static_assert(std::is_nothrow_move_constructible_v<ring_t>);

    ring_t owned(64);
    ring_t moved = std::move(owned);
    std::cout << "移动后：源 capacity=" << owned.capacity()
              << "，目标 capacity=" << moved.capacity() << '\n';

    // std::move(ring).split()：交出存储后，环变成空壳（capacity()==0）。
    frb::spsc_ring<std::string> shell(3);
    auto [sf, sd] = std::move(shell).split();
    std::cout << "split 后：源 capacity=" << shell.capacity()
              << "，句柄 capacity=" << sf.capacity() << '\n';
    (void)sf.try_push("hello");
    std::string got;
    (void)sd.try_pop(got);
    std::cout << "split 出的 drain 读到：" << got << '\n';

    // 工厂函数：省掉写模板参数，一步拿到 feed/drain。
    auto [mf, md] = frb::make_ring_pair<std::string>(3); // 容量 3
    (void)mf.try_push("world");
    std::string got2;
    (void)md.try_pop(got2);
    std::cout << "make_ring_pair<string>(3)：容量 " << mf.capacity() << "，元素 "
              << got2 << '\n';
    return 0;
}
