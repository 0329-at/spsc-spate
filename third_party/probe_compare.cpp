// 诊断专用：不依赖 Google Benchmark 的最小对比程序。
// 目的：确认"我们的 ring 与 rigtorp master 差 2×"到底是实现差异，还是基准外框的假象。
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <thread>

#include <windows.h>

#include "frb/spsc_ring.hpp"
#include <rigtorp/SPSCQueue.h>

namespace {

constexpr std::size_t kCap = 1024;
constexpr std::size_t kN   = 20'000'000;

void pin(int core) {
    SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << core);
}

inline void pause() { _mm_pause(); }

template <class Push, class Pop>
double run(Push&& push, Pop&& pop) {
    std::atomic<int>  ready{0};
    std::atomic<bool> go{false};

    std::atomic<std::uint64_t> fail_p{0}, fail_c{0};
    std::thread producer([&] {
        pin(0);
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            pause();
        }
        for (std::size_t i = 0; i < kN;) {
            if (push(static_cast<std::uint64_t>(i))) {
                ++i;
            } else {
                fail_p.fetch_add(1, std::memory_order_relaxed);
                pause();
            }
        }
    });
    std::thread consumer([&] {
        pin(2);
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            pause();
        }
        std::uint64_t sink = 0;
        for (std::size_t i = 0; i < kN;) {
            std::uint64_t v = 0;
            if (pop(v)) {
                sink += v;
                ++i;
            } else {
                fail_c.fetch_add(1, std::memory_order_relaxed);
                pause();
            }
        }
        if (sink == 0xdeadbeef) {
            std::printf("impossible\n");
        }
    });

    while (ready.load(std::memory_order_acquire) != 2) {
        pause();
    }
    const auto t0 = std::chrono::steady_clock::now();
    go.store(true, std::memory_order_release);
    producer.join();
    consumer.join();
    const auto t1 = std::chrono::steady_clock::now();
    std::printf("   fails: producer %llu, consumer %llu\n",
                static_cast<unsigned long long>(fail_p.load()),
                static_cast<unsigned long long>(fail_c.load()));
    return static_cast<double>(kN) /
           std::chrono::duration<double>(t1 - t0).count() / 1e6;
}

} // namespace

int main() {
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    for (int round = 0; round < 3; ++round) {
        frb::spsc_ring<std::uint64_t, kCap> ours;
        rigtorp::SPSCQueue<std::uint64_t>   theirs{kCap};

        const double a = run(
            [&](std::uint64_t v) { return ours.try_push(v); },
            [&](std::uint64_t& out) { return ours.try_pop(out); });

        const double b = run(
            [&](std::uint64_t v) { return theirs.try_emplace(v); },
            [&](std::uint64_t& out) {
                const std::uint64_t* p = theirs.front();
                if (p == nullptr) {
                    return false;
                }
                out = *p;
                theirs.pop();
                return true;
            });

        std::printf("round %d: ours %.1f M/s   rigtorp %.1f M/s\n", round, a, b);
    }
    return 0;
}
