// spsc_ring_bench.cpp — spsc::ring_buffer 的吞吐 / 时延基准，对照 rigtorp 与 moodycamel。
//
// 形态与 2024 版不同：新库只有“最小核心”接口（try_push / try_pop / push / pop），
// 没有批量、零拷贝、认领、阻塞等待，因此这里只保留三件事：
//   1. 单条吞吐（8/16/32/64 字节载荷）；
//   2. 容量扫描（64 / 1024 / 65536）；
//   3. 一条在途的往返时延分布（p50 / p90 / p99 / p99.9）。
//
// 线程绑定在 0 号与 2 号逻辑核（互不共享物理核的 SMT 兄弟），
// 每项先跑 10 万条预热再计时；吞吐单位 Mops/s，时延单位 ns。

#include <frb/spsc_ring.hpp>

#include <rigtorp/SPSCQueue.h>
#include <readerwriterqueue.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#if defined(_WIN32)
#    include <windows.h>
#elif defined(__linux__)
#    include <pthread.h>
#    include <sched.h>
#    include <unistd.h>
#endif

namespace {

using clock_type = std::chrono::steady_clock;

int available_cores() {
#if defined(_WIN32)
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    return static_cast<int>(si.dwNumberOfProcessors);
#elif defined(__linux__)
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? static_cast<int>(n) : 1;
#else
    return 1;
#endif
}

void pin_to_core(int core) {
#if defined(_WIN32)
    SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(1) << core);
#elif defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
#else
    (void)core;
#endif
}

// CI 上核数不一定 ≥ 3（GitHub 免费 runner 常见 2–4 核）。
// 生产者固定用 0 号核，消费者优先用 2 号核（避开 SMT 兄弟），核不够时退到最后一个核。
int consumer_core() {
    const int n = available_cores();
    return n > 2 ? 2 : (n > 1 ? n - 1 : 0);
}

inline void cpu_relax() {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

template <std::size_t N>
struct payload {
    std::uint64_t v[N];
};

// 按位宽填充：T 可以是 uint64_t，也可以是 N 个 uint64_t 的 payload。
template <class T>
T make_value(std::uint64_t i) noexcept {
    static_assert(sizeof(T) % sizeof(std::uint64_t) == 0);
    T p{};
    auto* w = reinterpret_cast<std::uint64_t*>(&p);
    for (std::size_t k = 0; k < sizeof(T) / sizeof(std::uint64_t); ++k) {
        w[k] = i + k;
    }
    return p;
}

// ---------------------------------------------------------------- 吞吐

// 单生产者单消费者：生产者 try_push 自旋、消费者 try_pop 自旋，统计 N 条的耗时。

// --- FRB
template <class T>
double throughput_frb(std::size_t capacity, std::size_t items, std::size_t warmup) {
    auto pair = spsc::ring_buffer<T>::split(capacity);
    auto feed = std::move(pair.first);
    auto drain = std::move(pair.second);

    const std::size_t total = items + warmup;

    auto t0 = clock_type::now();
    std::thread consumer([&] {
        pin_to_core(consumer_core());
        T out{};
        std::size_t got = 0;
        while (got < total) {
            if (drain.try_pop(out)) {
                ++got;
            } else {
                cpu_relax();
            }
        }
    });
    pin_to_core(0);
    for (std::size_t i = 0; i < total; ++i) {
        T p = make_value<T>(i);
        while (!feed.try_push(p)) {
            cpu_relax();
        }
    }
    consumer.join();
    auto t1 = clock_type::now();
    const double sec = std::chrono::duration<double>(t1 - t0).count();
    return static_cast<double>(total) / sec / 1e6;
}

// --- rigtorp
template <class T>
double throughput_rigtorp(std::size_t capacity, std::size_t items, std::size_t warmup) {
    rigtorp::SPSCQueue<T> q(capacity);
    const std::size_t total = items + warmup;

    auto t0 = clock_type::now();
    std::thread consumer([&] {
        pin_to_core(consumer_core());
        T out{};
        std::size_t got = 0;
        while (got < total) {
            if (q.try_pop(out)) {
                ++got;
            } else {
                cpu_relax();
            }
        }
    });
    pin_to_core(0);
    for (std::size_t i = 0; i < total; ++i) {
        T p = make_value<T>(i);
        while (!q.try_push(p)) {
            cpu_relax();
        }
    }
    consumer.join();
    auto t1 = clock_type::now();
    const double sec = std::chrono::duration<double>(t1 - t0).count();
    return static_cast<double>(total) / sec / 1e6;
}

// --- moodycamel
template <class T>
double throughput_moodycamel(std::size_t capacity, std::size_t items, std::size_t warmup) {
    moodycamel::ReaderWriterQueue<T> q(capacity);
    const std::size_t total = items + warmup;

    auto t0 = clock_type::now();
    std::thread consumer([&] {
        pin_to_core(consumer_core());
        std::size_t got = 0;
        T out{};
        while (got < total) {
            if (q.try_dequeue(out)) {
                ++got;
            } else {
                cpu_relax();
            }
        }
    });
    pin_to_core(0);
    for (std::size_t i = 0; i < total; ++i) {
        T p = make_value<T>(i);
        while (!q.try_enqueue(p)) {
            cpu_relax();
        }
    }
    consumer.join();
    auto t1 = clock_type::now();
    const double sec = std::chrono::duration<double>(t1 - t0).count();
    return static_cast<double>(total) / sec / 1e6;
}

// ---------------------------------------------------------------- 时延

template <class T, class Push, class TryPop>
std::vector<std::uint64_t> measure_latency(std::size_t samples, Push push, TryPop try_pop) {
    std::vector<std::uint64_t> ns;
    ns.reserve(samples);
    std::atomic<std::size_t> consumed{0};

    constexpr std::size_t kLatencyWarmup = 10'000;
    std::thread consumer([&] {
        pin_to_core(consumer_core());
        T out{};
        std::size_t got = 0;
        while (got < samples + kLatencyWarmup) {
            if (try_pop(out)) {
                ++got;
                consumed.store(got, std::memory_order_release);
            } else {
                cpu_relax();
            }
        }
    });
    pin_to_core(0);

    // 预热
    for (std::size_t i = 0; i < kLatencyWarmup; ++i) {
        T p = make_value<T>(i);
        push(p);
        while (consumed.load(std::memory_order_acquire) < i + 1) {
            cpu_relax();
        }
    }

    for (std::size_t i = 0; i < samples; ++i) {
        T p = make_value<T>(i);
        auto t0 = clock_type::now();
        push(p);
        while (consumed.load(std::memory_order_acquire) < i + 1) {
            cpu_relax();
        }
        auto t1 = clock_type::now();
        ns.push_back(static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()));
    }
    consumer.join();
    return ns;
}

std::uint64_t pct(const std::vector<std::uint64_t>& sorted, double p) {
    if (sorted.empty()) return 0;
    std::size_t idx = static_cast<std::size_t>(p * static_cast<double>(sorted.size() - 1));
    return sorted[idx];
}

void print_latency(const char* name, std::vector<std::uint64_t> v) {
    std::sort(v.begin(), v.end());
    std::printf("  %-22s p50 %6llu  p90 %6llu  p99 %6llu  p99.9 %7llu ns\n", name,
                static_cast<unsigned long long>(pct(v, 0.50)),
                static_cast<unsigned long long>(pct(v, 0.90)),
                static_cast<unsigned long long>(pct(v, 0.99)),
                static_cast<unsigned long long>(pct(v, 0.999)));
}

// 同一配置跑三轮取中位数，抵消冷启动和调度抖动。
template <class F>
double median3(F f) {
    double v[3] = {f(), f(), f()};
    std::sort(v, v + 3);
    return v[1];
}

template <class F>
void report(const char* name, F f) {
    std::printf("  %-22s %8.1f Mops/s\n", name, median3(f));
}

double median_of(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// 三方对照交错执行：每轮换一次顺序，取 5 轮中位数。
// 顺序固定会让“先跑的那个”承担前面遗留的降频/调度噪声，交错能消掉这个偏差。
template <class F1, class F2, class F3>
void report3(F1 a, F2 b, F3 c) {
    std::vector<double> va, vb, vc;
    for (int r = 0; r < 5; ++r) {
        if ((r & 1) == 0) {
            va.push_back(a());
            vb.push_back(b());
            vc.push_back(c());
        } else {
            vc.push_back(c());
            vb.push_back(b());
            va.push_back(a());
        }
    }
    std::printf("  %-22s %8.1f Mops/s\n", "frb try_push/try_pop", median_of(va));
    std::printf("  %-22s %8.1f Mops/s\n", "rigtorp SPSCQueue", median_of(vb));
    std::printf("  %-22s %8.1f Mops/s\n", "moodycamel RWQ", median_of(vc));
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
#if defined(_WIN32)
    // 这台开发机后台有浏览器/IDE 抢核，不提升优先级时单轮方差可达 2 倍以上。
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
#endif
    constexpr std::size_t kItems = 10'000'000;
    constexpr std::size_t kWarmup = 100'000;

    std::printf("== spsc::ring_buffer 基准（1 producer / 1 consumer）==\n");
    std::printf("在线核数 %d，生产者绑核 0，消费者绑核 %d\n", available_cores(), consumer_core());
    std::printf("sizeof(spsc::ring_buffer<uint64_t>) = %zu\n\n",
                sizeof(spsc::ring_buffer<std::uint64_t>));

    std::printf("-- 吞吐：容量 1024，载荷 8B（5 轮交错，取中位数）--\n");
    report3([&] { return throughput_frb<std::uint64_t>(1024, kItems, kWarmup); },
            [&] { return throughput_rigtorp<std::uint64_t>(1024, kItems, kWarmup); },
            [&] { return throughput_moodycamel<std::uint64_t>(1024, kItems, kWarmup); });

    std::printf("\n-- 吞吐：载荷大小（容量 1024）--\n");
    report("8B  (uint64_t)", [&] { return throughput_frb<std::uint64_t>(1024, kItems, kWarmup); });
    report("16B (2 x u64)", [&] { return throughput_frb<payload<2>>(1024, kItems, kWarmup); });
    report("32B (4 x u64)", [&] { return throughput_frb<payload<4>>(1024, kItems, kWarmup); });
    report("64B (8 x u64)", [&] { return throughput_frb<payload<8>>(1024, kItems, kWarmup); });
    report("64B rigtorp", [&] { return throughput_rigtorp<payload<8>>(1024, kItems, kWarmup); });
    report("64B moodycamel", [&] { return throughput_moodycamel<payload<8>>(1024, kItems, kWarmup); });

    std::printf("\n-- 吞吐：容量扫描（载荷 8B）--\n");
    report("capacity 64", [&] { return throughput_frb<std::uint64_t>(64, kItems, kWarmup); });
    report("capacity 1024", [&] { return throughput_frb<std::uint64_t>(1024, kItems, kWarmup); });
    report("capacity 65536", [&] { return throughput_frb<std::uint64_t>(65536, kItems, kWarmup); });

    std::printf("\n-- 单条在途往返时延（10 万样本）--\n");
    {
        auto pair = spsc::ring_buffer<std::uint64_t>::split(1024);
        auto feed = std::move(pair.first);
        auto drain = std::move(pair.second);
        auto v = measure_latency<std::uint64_t>(
            100'000, [&](std::uint64_t x) {
                while (!feed.try_push(x)) cpu_relax();
            },
            [&](std::uint64_t& out) { return drain.try_pop(out); });
        print_latency("frb", std::move(v));
    }
    {
        rigtorp::SPSCQueue<std::uint64_t> q(1024);
        auto v = measure_latency<std::uint64_t>(
            100'000, [&](std::uint64_t x) {
                while (!q.try_push(x)) cpu_relax();
            },
            [&](std::uint64_t& out) { return q.try_pop(out); });
        print_latency("rigtorp", std::move(v));
    }

    return 0;
}



