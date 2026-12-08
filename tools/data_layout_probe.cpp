// 数据区摆放对吞吐的影响：内联 / 内联+页对齐 / 单独对齐分配。
// 同一套算法（单调游标 + 掩码 + 双侧缓存索引），只改数据区的位置与对齐。
// 编译：g++ -std=c++26 -O3 -march=native -pthread tools/data_layout_probe.cpp
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#if defined(_WIN32)
#    include <windows.h>
static void pin_to(int cpu) noexcept {
    SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << cpu);
}
static void pin_main(int cpu) noexcept {
    SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << cpu);
}
#else
#    include <sched.h>
#    include <pthread.h>
static void pin_to(int cpu) noexcept {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
}
static void pin_main(int cpu) noexcept { pin_to(cpu); }
#endif

namespace {

constexpr std::size_t kCapacity = 1024;
constexpr std::size_t kSpacing   = 128;
constexpr std::uint64_t kMessages = 5'000'000;

struct alignas(64) inline_slot {
    std::byte raw[64];
};

template <class Self, class Data>
struct layout_base {
    alignas(kSpacing) std::atomic<std::uint64_t> head_{0};
    alignas(kSpacing) std::atomic<std::uint64_t> tail_{0};
    alignas(kSpacing) std::atomic<bool>          has_waiter_{false};
    alignas(kSpacing) std::uint64_t              prod_head_cache_{0};
    alignas(kSpacing) std::uint64_t              cons_tail_cache_{0};
};

// A：数据区内联在对象里（对齐到 kSpacing），与元数据同处一个分配单元。
struct layout_inline : layout_base<layout_inline, void> {
    alignas(kSpacing) inline_slot data_[kCapacity];
    inline_slot* data() noexcept { return data_; }
};

// B：数据区内联，但整体按 4096 对齐：数据区起点总是页边界。
struct alignas(4096) layout_inline_page : layout_base<layout_inline_page, void> {
    alignas(kSpacing) inline_slot data_[kCapacity];
    inline_slot* data() noexcept { return data_; }
};

// C：数据区单独按 kSpacing 对齐分配，元数据在对象里。
struct layout_separate : layout_base<layout_separate, void> {
    inline_slot* data_{nullptr};
    explicit layout_separate(std::size_t n) {
        data_ = static_cast<inline_slot*>(::operator new(n * sizeof(inline_slot), std::align_val_t{kSpacing}));
    }
 ~layout_separate() { ::operator delete(data_, std::align_val_t{kSpacing}); }
    inline_slot* data() noexcept { return data_; }
};

// C2：单独分配且按 4096 对齐。
struct layout_separate_page : layout_base<layout_separate_page, void> {
    inline_slot* data_{nullptr};
    explicit layout_separate_page(std::size_t n) {
        data_ = static_cast<inline_slot*>(::operator new(n * sizeof(inline_slot), std::align_val_t{4096}));
    }
 ~layout_separate_page() { ::operator delete(data_, std::align_val_t{4096}); }
    inline_slot* data() noexcept { return data_; }
};

template <class Layout>
std::uint64_t* slot_of(Layout& l, std::uint64_t i) noexcept {
    return reinterpret_cast<std::uint64_t*>(l.data()[i & (kCapacity - 1)].raw);
}

template <class Layout>
void produce(Layout& l) {
    std::uint64_t head = 0;
    std::uint64_t cache = 0;
    for (std::uint64_t i = 0; i < kMessages;) {
        if (head - cache == kCapacity) {
            cache = l.tail_.load(std::memory_order_acquire);
        }
        if (head - cache != kCapacity) {
            *slot_of(l, head) = i;
            const auto next = head + 1;
            l.head_.store(next, std::memory_order_release);
            head = next;
            ++i;
        }
    }
}

template <class Layout>
std::uint64_t consume(Layout& l) {
    std::uint64_t tail = 0;
    std::uint64_t cache = 0;
    std::uint64_t sum = 0;
    for (std::uint64_t i = 0; i < kMessages;) {
        if (tail == cache) {
            cache = l.head_.load(std::memory_order_acquire);
        }
        if (tail != cache) {
            sum += *slot_of(l, tail);
            const auto next = tail + 1;
            l.tail_.store(next, std::memory_order_release);
            tail = next;
            ++i;
        }
    }
    return sum;
}

template <class Make>
double run_once(Make make) {
    auto* l = make();
    std::atomic<bool> go{false};
    std::thread producer([&] {
        pin_to(0);
        while (!go.load(std::memory_order_acquire)) {
        }
        produce(*l);
    });
    std::thread consumer([&] {
        pin_to(2);
        while (!go.load(std::memory_order_acquire)) {
        }
        consume(*l);
    });
    const auto t0 = std::chrono::steady_clock::now();
    go.store(true, std::memory_order_release);
    producer.join();
    consumer.join();
    const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    delete l;
    return static_cast<double>(kMessages) / sec / 1e6;
}

template <class Make>
double best_of(Make make, int rounds = 3) {
    double best = 0;
    for (int i = 0; i < rounds; ++i) {
        const double m = run_once(make);
        if (m > best) best = m;
    }
    return best;
}

} // namespace

int main() {
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    pin_main(0);

    const double inline_ = best_of([] { return new layout_inline(); });
    const double inline_page = best_of([] { return new layout_inline_page(); });
    const double separate = best_of([] { return new layout_separate(kCapacity); });
    const double separate_page = best_of([] { return new layout_separate_page(kCapacity); });

    std::printf("%-28s %8.1f Mops/s\n", "内联（128B 间距）", inline_);
    std::printf("%-28s %8.1f Mops/s  (%.2fx)\n", "内联 + 页对齐 4096", inline_page, inline_page / inline_);
    std::printf("%-28s %8.1f Mops/s  (%.2fx)\n", "单独分配 128B 对齐", separate, separate / inline_);
    std::printf("%-28s %8.1f Mops/s  (%.2fx)\n", "单独分配 + 页对齐", separate_page, separate_page / inline_);
    return 0;
}
