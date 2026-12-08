// probe_pingpong.cpp —— 单条 ping-pong 吞吐/延迟的对照探针。
//
// 做什么：同一进程内，让"本库 spsc_ring / rigtorp::SPSCQueue / 手写内联环"跑同一个
//        逐条自旋循环（生产者绑核 0、消费者绑核 2），排除机器噪声与编译器差异。
// 为什么留着：它是"布局不变式"的回归探针 —— 曾经数据区句柄 slots_ 与消费者的
//        read_phys_ 挤在同一缓存行，单条吞吐从 174 掉到 52 Mops/s；修法见 spsc_ring 的
//        `alignas(detail::separation_size) detail::slot_storage`，以及测试
//        SpscRingStorage.DataHandleSitsOnItsOwnCacheLine。
//
// 测量口径：每轮三路各跑一次，共 9 轮，取**每路的最好一次**（min 时间）。
//        环境有别的进程在抢核时，最好值比中位数更能反映实现本身。
//
// 构建（Windows / MinGW）：
//   g++ -std=c++23 -O3 -march=native -I src -I third_party/SPSCQueue-master/include ^
//       tools/probe_pingpong.cpp -o probe_pingpong.exe -pthread
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>

#include <frb/spsc_ring.hpp>
#include <rigtorp/SPSCQueue.h>

#if defined(_WIN32)
#    include <windows.h>
static void pin_to(unsigned cpu) {
    SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << cpu);
}
#else
#    include <pthread.h>
static void pin_to(unsigned cpu) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
}
#endif

constexpr std::size_t kCap  = 1024;
constexpr std::size_t kIter = 5'000'000;

struct rigtorp_adapter {
    rigtorp::SPSCQueue<std::uint64_t> q{static_cast<int>(kCap)};
    bool push(std::uint64_t v) { return q.try_push(v); }
    bool pop(std::uint64_t& out) {
        const std::uint64_t* p = q.front();
        if (p == nullptr) return false;
        out = *p;
        q.pop();
        return true;
    }
};

struct legacy_inline {
    alignas(128) std::atomic<std::uint64_t> head_{0};
    alignas(128) std::atomic<std::uint64_t> tail_{0};
    alignas(128) std::uint64_t              tail_cache_{0};
    alignas(128) std::uint64_t              head_cache_{0};
    alignas(128) std::uint64_t              slots_[kCap]{};

    bool push(std::uint64_t v) {
        const auto head = head_.load(std::memory_order_relaxed);
        if (head - tail_cache_ == kCap) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (head - tail_cache_ == kCap) return false;
        }
        slots_[head & (kCap - 1)] = v;
        head_.store(head + 1, std::memory_order_release);
        return true;
    }
    bool pop(std::uint64_t& out) {
        const auto tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_cache_) {
            head_cache_ = head_.load(std::memory_order_acquire);
            if (tail == head_cache_) return false;
        }
        out = slots_[tail & (kCap - 1)];
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }
};

// 返回 Mops/s（越大越快）
template <class Ring>
double run(Ring& ring) {
    std::atomic<bool> go{false};
    std::thread       consumer([&] {
        pin_to(2);
        while (!go.load(std::memory_order_acquire)) {
        }
        std::uint64_t sink = 0, v = 0;
        for (std::size_t i = 0; i < kIter;) {
            if (ring.pop(v)) {
                sink += v;
                ++i;
            } else {
                _mm_pause();
            }
        }
        if (sink == 12345) std::puts("?");
    });
    pin_to(0);
    go.store(true, std::memory_order_release);
    const auto t0 = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < kIter;) {
        if (ring.push(i)) {
            ++i;
        } else {
            _mm_pause();
        }
    }
    const auto t1 = std::chrono::steady_clock::now();
    consumer.join();
    return static_cast<double>(kIter) / std::chrono::duration<double>(t1 - t0).count() / 1e6;
}

int main() {
    double best_inline = 0, best_rigtorp = 0, best_ours = 0;
    for (int round = 0; round < 9; ++round) {
        legacy_inline                 legacy;
        rigtorp_adapter               rigtorp;
        frb::spsc_ring<std::uint64_t> ours{kCap};
        const double                  a = run(legacy);
        const double                  b = run(rigtorp);
        const double                  c = run(ours);
        if (a > best_inline) best_inline = a;
        if (b > best_rigtorp) best_rigtorp = b;
        if (c > best_ours) best_ours = c;
        std::printf("round %d  inline %6.1f | rigtorp %6.1f | 本库 %6.1f Mops/s\n", round, a, b, c);
    }
    std::printf("best      inline %6.1f | rigtorp %6.1f | 本库 %6.1f Mops/s  (本库/rigtorp = %.2fx)\n",
                best_inline, best_rigtorp, best_ours, best_ours / best_rigtorp);
}
