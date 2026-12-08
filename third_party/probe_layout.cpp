// 诊断专用 #2：同一套算法，只改"数据区与元数据是否在同一个对象里"。
//   A = 元数据 + 数据在同一对象（我们的布局）
//   B = 元数据在对象里，数据区单独堆分配（rigtorp master 的布局）
// 其它一切（缓存行间距、内存序、索引缓存、发布时机）完全相同。
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <thread>

#include <windows.h>

namespace {

constexpr std::size_t kCap  = 1024;
constexpr std::size_t kMask = kCap - 1;
constexpr std::size_t kLine = 128;
constexpr std::size_t kN    = 20'000'000;

void pin(int core) { SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << core); }
inline void pause() { _mm_pause(); }

template <bool kSlotsOutside>
struct ring {
    alignas(kLine) std::atomic<std::size_t> head{0};
    alignas(kLine) std::atomic<std::size_t> tail{0};
    alignas(kLine) std::size_t              prod_tail_cache = 0;
    alignas(kLine) std::size_t              cons_head_cache = 0;
    alignas(kLine) std::uint64_t            inline_slots[kSlotsOutside ? 1 : kCap] = {};
    std::unique_ptr<std::uint64_t[]>        heap_slots;

    ring() {
        if constexpr (kSlotsOutside) {
            heap_slots = std::make_unique<std::uint64_t[]>(kCap);
        }
    }

    std::uint64_t* slots() {
        if constexpr (kSlotsOutside) {
            return heap_slots.get();
        } else {
            return inline_slots;
        }
    }

    bool push(std::uint64_t v) {
        const std::size_t h = head.load(std::memory_order_relaxed);
        if (h - prod_tail_cache == kCap) [[unlikely]] {
            prod_tail_cache = tail.load(std::memory_order_acquire);
            if (h - prod_tail_cache == kCap) [[unlikely]] {
                return false;
            }
        }
        slots()[h & kMask] = v;
        head.store(h + 1, std::memory_order_release);
        return true;
    }

    bool pop(std::uint64_t& out) {
        const std::size_t t = tail.load(std::memory_order_relaxed);
        if (t == cons_head_cache) [[unlikely]] {
            cons_head_cache = head.load(std::memory_order_acquire);
            if (t == cons_head_cache) [[unlikely]] {
                return false;
            }
        }
        out = slots()[t & kMask];
        tail.store(t + 1, std::memory_order_release);
        return true;
    }
};

template <class R>
double run(R& r) {
    std::atomic<int>  ready{0};
    std::atomic<bool> go{false};

    std::thread producer([&] {
        pin(0);
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            pause();
        }
        for (std::size_t i = 0; i < kN;) {
            if (r.push(static_cast<std::uint64_t>(i))) {
                ++i;
            } else {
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
            if (r.pop(v)) {
                sink += v;
                ++i;
            } else {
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
    return static_cast<double>(kN) / std::chrono::duration<double>(t1 - t0).count() / 1e6;
}

} // namespace

int main() {
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    for (int round = 0; round < 3; ++round) {
        ring<false> a;                                   // 内联数据区，对象在栈上
        auto        c = std::make_unique<ring<false>>(); // 内联数据区，对象在堆上
        ring<true>  b;                                   // 数据区单独分配
        const double ta = run(a);
        const double tc = run(*c);
        const double tb = run(b);
        std::printf("round %d: inline+stack %.1f | inline+heap %.1f | separate-heap %.1f M/s\n", round, ta, tc, tb);
    }
    return 0;
}
