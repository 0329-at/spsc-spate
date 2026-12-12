// Multi-dimensional cross-library SPSC benchmark.
//
// Scenarios (all CSV rows: scenario,lib,x,rep,metric,value):
//   capacity  x = queue capacity, metric = ns/op and failed attempts
//   bulk      x = batch size,     metric = ns per element
//   topology  x = diff|smt|same,  metric = ns/op
//   tail      x = 0,              metric = p50/p90/p99/p999/max inter-pop gap (ns)
//   msg       x = payload bytes,  metric = ns/op
//
// The benchmark is deliberately self-contained: no gtest/gbench dependency,
// output is CSV so the Python analyzer can plot it directly.
#include <spsc/spate.hpp>

#include <rigtorp/SPSCQueue.h>
#include <readerwriterqueue.h>
#include <ring.hpp> // LFQueue-master/include/ring.hpp

#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <type_traits>
#include <vector>

namespace {

using u64 = std::uint64_t;
using clock_type = std::chrono::steady_clock;

constexpr int kReps = 3;

int g_prod_core = 0;
int g_cons_core = 1;
int g_main_core = 0;
int g_smt_a = -1;
int g_smt_b = -1;
bool g_has_smt = false;

void cpu_pause() noexcept { YieldProcessor(); }

void pin_this_thread(int core) {
    if (core < 0 || core >= 64) {
        return;
    }
    SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(1) << core);
}

int first_bit(DWORD_PTR mask) {
    for (int bit = 0; bit < 64; ++bit) {
        if (mask & (static_cast<DWORD_PTR>(1) << bit)) {
            return bit;
        }
    }
    return 0;
}

std::vector<int> mask_bits(DWORD_PTR mask) {
    std::vector<int> bits;
    for (int bit = 0; bit < 64; ++bit) {
        if (mask & (static_cast<DWORD_PTR>(1) << bit)) {
            bits.push_back(bit);
        }
    }
    return bits;
}

struct core_info {
    DWORD_PTR mask;
    BYTE efficiency;
};

void init_cores() {
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (len == 0) {
        return;
    }
    std::vector<unsigned char> raw(len);
    auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(raw.data());
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore, info, &len)) {
        return;
    }

    std::vector<core_info> cores;
    for (DWORD off = 0; off < len;) {
        auto* p = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(raw.data() + off);
        if (p->Relationship == RelationProcessorCore) {
            cores.push_back({p->Processor.GroupMask[0].Mask, p->Processor.EfficiencyClass});
        }
        off += p->Size;
    }
    if (cores.empty()) {
        return;
    }

    // Prefer cores of the highest efficiency class (performance cores on
    // hybrid CPUs).  Fall back to every core if only one class is present.
    BYTE best = 0;
    for (const auto& c : cores) {
        if (c.efficiency > best) {
            best = c.efficiency;
        }
    }
    std::vector<core_info> chosen;
    for (const auto& c : cores) {
        if (c.efficiency == best) {
            chosen.push_back(c);
        }
    }
    if (chosen.size() < 2) {
        chosen = cores;
    }

    if (chosen.size() >= 3) {
        // Keep the main thread on the first core (usually the noisiest one) and
        // let the two workers use the remaining cores, matching the comparator.
        g_main_core = first_bit(chosen[0].mask);
        g_prod_core = first_bit(chosen[1].mask);
        g_cons_core = first_bit(chosen[2].mask);
    } else if (chosen.size() == 2) {
        g_main_core = first_bit(chosen[0].mask);
        g_prod_core = first_bit(chosen[0].mask);
        g_cons_core = first_bit(chosen[1].mask);
    } else {
        const auto bits = mask_bits(chosen[0].mask);
        g_prod_core = g_cons_core = g_main_core = bits.front();
    }

    // SMT siblings of the producer core.
    for (const auto& c : chosen) {
        const auto bits = mask_bits(c.mask);
        if (bits.size() >= 2) {
            g_smt_a = bits[0];
            g_smt_b = bits[1];
            g_has_smt = true;
            break;
        }
    }

    std::fprintf(stderr,
                 "[cores] prod=%d cons=%d main=%d smt=%d/%d efficiency=%u cores=%zu\n",
                 g_prod_core, g_cons_core, g_main_core, g_smt_a, g_smt_b,
                 static_cast<unsigned>(best), cores.size());
}

// --- value helpers --------------------------------------------------------

template <std::size_t N>
struct payload {
    static_assert(N % 8 == 0, "payload must be a multiple of 8 bytes");
    u64 v[N / 8];
};

template <class T>
T make_value_t(std::size_t i) {
    if constexpr (std::is_same_v<T, u64>) {
        return i;
    } else {
        T p{};
        p.v[0] = i;
        return p;
    }
}

template <class T>
bool check_value_t(const T& v, std::size_t i) {
    if constexpr (std::is_same_v<T, u64>) {
        return v == i;
    } else {
        return v.v[0] == i;
    }
}

// --- adapters -------------------------------------------------------------

// spsc::spate 的批次大小：生产者攒够 kAdaptiveBatch 个才 flush 一次，消费者攒够
// （或把本次窗口读空）才 release 一次。一次发布/归还要跨核搬一整条缓存行，成本
// 固定；逐元素发布等于把这笔固定成本按元素支付，零原子快路径就白做了。
// 取 64：容量 1024 时约占 1/16 环深，摊销充分又不会把可用深度吃光。
constexpr std::size_t kAdaptiveBatch = 64;

template <class T>
struct ours_adapter {
    spsc::spate<T> q;
    std::size_t pending_ = 0;     // 已写入但还没 flush 的元素数
    std::size_t unreleased_ = 0;  // 已消费但还没 release 的元素数

    explicit ours_adapter(std::size_t cap) : q(cap) {}

    bool push(const T& v) {
        if (!q.push(v)) {
            q.flush();              // 私有窗口写满：先发布，让消费者腾空间
            pending_ = 0;
            return false;
        }
        if (++pending_ >= kAdaptiveBatch) {
            q.flush();              // 批次攒满，一次 release store 结算
            pending_ = 0;
        } else if (pending_ == 1 && q.size_approx() == 0) {
            // 消费者已把已发布的数据取光，正在等下一批：立即发布，避免
            // 「一次只有一个元素在飞」的场景两端互相等死。
            q.flush();
            pending_ = 0;
        }
        return true;
    }

    bool pop(T& v) {
        if (!q.pop(v)) {
            if (unreleased_ != 0) {
                q.release();        // 先把消费进度还给生产者
                unreleased_ = 0;
            }
            if (q.prefetch() == 0) {
                return false;
            }
            if (!q.pop(v)) {
                return false;
            }
        }
        if (++unreleased_ >= kAdaptiveBatch || q.empty()) {
            q.release();            // 攒够一批，或本次窗口已读到底：交还位置
            unreleased_ = 0;
        }
        return true;
    }

    std::size_t push_bulk(const T* src, std::size_t n) {
        const std::size_t got = q.write(src, n);
        q.flush();
        pending_ = 0;
        return got;
    }

    std::size_t pop_bulk(T* dst, std::size_t n) {
        if (unreleased_ != 0) {
            q.release();
            unreleased_ = 0;
        }
        q.prefetch();               // 只扩大可读窗口，不推进消费位置
        const std::size_t got = q.read(dst, n);
        q.release();
        return got;
    }

    // 生产者收尾：发布最后一批不足 kAdaptiveBatch 的写入（其他库为空操作）。
    void finish() noexcept {
        q.flush();
        pending_ = 0;
    }
};

template <class T>
struct ours_elem_adapter : ours_adapter<T> {
    using base = ours_adapter<T>;
    using base::base;
    std::size_t push_bulk(const T* src, std::size_t n) {
        std::size_t k = 0;
        while (k < n && this->push(src[k])) {
            ++k;
        }
        return k;
    }
    std::size_t pop_bulk(T* dst, std::size_t n) {
        std::size_t k = 0;
        while (k < n && this->pop(dst[k])) {
            ++k;
        }
        return k;
    }
};

template <class T>
struct rigtorp_adapter {
    rigtorp::SPSCQueue<T> q;
    explicit rigtorp_adapter(std::size_t cap) : q(cap) {}
    bool push(const T& v) { return q.try_push(v); }
    bool pop(T& v) { return q.try_pop(v); }
    std::size_t push_bulk(const T* src, std::size_t n) {
        std::size_t k = 0;
        while (k < n && q.try_push(src[k])) {
            ++k;
        }
        return k;
    }
    std::size_t pop_bulk(T* dst, std::size_t n) {
        std::size_t k = 0;
        while (k < n && q.try_pop(dst[k])) {
            ++k;
        }
        return k;
    }
    void finish() noexcept {}   // 逐元素即时可见，无需收尾发布
};

template <class T>
struct moodycamel_adapter {
    moodycamel::ReaderWriterQueue<T> q;
    explicit moodycamel_adapter(std::size_t cap) : q(cap) {}
    bool push(const T& v) { return q.try_enqueue(v); }
    bool pop(T& v) { return q.try_dequeue(v); }
    std::size_t push_bulk(const T* src, std::size_t n) {
        std::size_t k = 0;
        while (k < n && q.try_enqueue(src[k])) {
            ++k;
        }
        return k;
    }
    std::size_t pop_bulk(T* dst, std::size_t n) {
        std::size_t k = 0;
        while (k < n && q.try_dequeue(dst[k])) {
            ++k;
        }
        return k;
    }
    void finish() noexcept {}   // 逐元素即时可见，无需收尾发布
};

template <class T>
struct lfqueue_adapter {
    lockfree::SPSCQueue<T> q;
    explicit lfqueue_adapter(std::size_t cap) : q(cap) {}
    bool push(const T& v) { return q.enqueue(v); }
    bool pop(T& v) { return q.dequeue(v); }
    std::size_t push_bulk(const T* src, std::size_t n) {
        std::size_t k = 0;
        while (k < n && q.enqueue(src[k])) {
            ++k;
        }
        return k;
    }
    std::size_t pop_bulk(T* dst, std::size_t n) {
        std::size_t k = 0;
        while (k < n && q.dequeue(dst[k])) {
            ++k;
        }
        return k;
    }
    void finish() noexcept {}   // 逐元素即时可见，无需收尾发布
};

template <class T>
struct lfqueue_batch_adapter {
    lockfree::SPSCQueueBatch<T> q;
    explicit lfqueue_batch_adapter(std::size_t cap) : q(cap, 1) {}
    bool push(const T& v) { return q.enqueue(v); }
    bool pop(T& v) { return q.dequeue(v); }
    std::size_t push_bulk(const T* src, std::size_t n) { return q.enqueue_batch(src, n); }
    std::size_t pop_bulk(T* dst, std::size_t n) { return q.dequeue_batch(dst, n); }
    void finish() noexcept {}   // 批量接口即时可见，无需收尾发布
};

// --- measurement ----------------------------------------------------------

struct ping_result {
    double ns = 0.0;
    u64 fails = 0;
    bool ok = true;
};

template <class T, class Q>
ping_result measure_ping(std::size_t cap, std::size_t n, int prod_core, int cons_core) {
    Q q(cap);
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<u64> fails_p{0}, fails_c{0};
    std::atomic<int> bad{0};

    T value = make_value_t<T>(0);
    (void)value;

    std::thread producer([&] {
        pin_this_thread(prod_core);
        u64 fails = 0;
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            cpu_pause();
        }
        for (std::size_t i = 0; i < n; ++i) {
            T v = make_value_t<T>(i);
            while (!q.push(v)) {
                ++fails;
                cpu_pause();
            }
        }
        q.finish();   // 生产者收尾：发布最后一批不足批次的写入
        fails_p.store(fails, std::memory_order_relaxed);
    });

    std::thread consumer([&] {
        pin_this_thread(cons_core);
        u64 fails = 0;
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            cpu_pause();
        }
        for (std::size_t i = 0; i < n; ++i) {
            T v{};
            while (!q.pop(v)) {
                ++fails;
                cpu_pause();
            }
            if (!check_value_t(v, i)) {
                bad.store(1, std::memory_order_relaxed);
            }
        }
        fails_c.store(fails, std::memory_order_relaxed);
    });

    while (ready.load(std::memory_order_acquire) != 2) {
        cpu_pause();
    }
    const auto t0 = clock_type::now();
    go.store(true, std::memory_order_release);
    producer.join();
    consumer.join();
    const auto t1 = clock_type::now();

    ping_result r;
    r.ns = std::chrono::duration<double, std::nano>(t1 - t0).count() / static_cast<double>(n);
    r.fails = fails_p.load(std::memory_order_relaxed) + fails_c.load(std::memory_order_relaxed);
    r.ok = bad.load(std::memory_order_relaxed) == 0;
    (void)value;
    return r;
}

template <class T, class Q>
double measure_bulk(std::size_t cap, std::size_t batch, std::size_t n,
                    int prod_core, int cons_core, u64& fails_out, bool& ok_out) {
    Q q(cap);
    std::vector<T> src(batch);
    std::vector<T> dst(batch);
    for (std::size_t i = 0; i < batch; ++i) {
        src[i] = make_value_t<T>(i);
    }

    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<u64> fails_p{0}, fails_c{0};
    std::atomic<int> bad{0};

    std::thread producer([&] {
        pin_this_thread(prod_core);
        u64 fails = 0;
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            cpu_pause();
        }
        std::size_t sent = 0;
        while (sent < n) {
            const std::size_t k = std::min(batch, n - sent);
            std::size_t off = 0;
            while (off < k) {
                const std::size_t got = q.push_bulk(src.data() + off, k - off);
                if (got == 0) {
                    ++fails;
                    cpu_pause();
                } else {
                    off += got;
                }
            }
            sent += k;
        }
        q.finish();   // 生产者收尾：发布最后一批不足批次的写入
        fails_p.store(fails, std::memory_order_relaxed);
    });

    std::thread consumer([&] {
        pin_this_thread(cons_core);
        u64 fails = 0;
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            cpu_pause();
        }
        std::size_t received = 0;
        while (received < n) {
            const std::size_t k = std::min(batch, n - received);
            std::size_t off = 0;
            while (off < k) {
                const std::size_t got = q.pop_bulk(dst.data() + off, k - off);
                if (got == 0) {
                    ++fails;
                    cpu_pause();
                } else {
                    off += got;
                }
            }
            if (!check_value_t(dst[0], received)) {
                bad.store(1, std::memory_order_relaxed);
            }
            received += k;
        }
        fails_c.store(fails, std::memory_order_relaxed);
    });

    while (ready.load(std::memory_order_acquire) != 2) {
        cpu_pause();
    }
    const auto t0 = clock_type::now();
    go.store(true, std::memory_order_release);
    producer.join();
    consumer.join();
    const auto t1 = clock_type::now();

    fails_out = fails_p.load(std::memory_order_relaxed) + fails_c.load(std::memory_order_relaxed);
    ok_out = bad.load(std::memory_order_relaxed) == 0;
    return std::chrono::duration<double, std::nano>(t1 - t0).count() /
           static_cast<double>(n * 2);
}

// --- tail latency ---------------------------------------------------------

double g_tsc_hz = 1.0;
u64 g_rdtsc_overhead = 0;

double calibrate_tsc() {
    const auto t0 = clock_type::now();
    const u64 c0 = __rdtsc();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const u64 c1 = __rdtsc();
    const auto t1 = clock_type::now();
    const double sec = std::chrono::duration<double>(t1 - t0).count();
    return static_cast<double>(c1 - c0) / sec;
}

u64 rdtsc_overhead() {
    u64 best = ~u64{0};
    for (int i = 0; i < 1'000'000; ++i) {
        const u64 a = __rdtsc();
        const u64 b = __rdtsc();
        best = std::min(best, b - a);
    }
    return best;
}

struct tail_result {
    double p50 = 0, p90 = 0, p99 = 0, p999 = 0, max = 0;
};

template <class T, class Q>
tail_result measure_tail(std::size_t cap, std::size_t n, int prod_core, int cons_core,
                         bool& ok_out) {
    Q q(cap);
    std::vector<u64> gaps;
    gaps.reserve(n);

    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<int> bad{0};

    std::thread producer([&] {
        pin_this_thread(prod_core);
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            cpu_pause();
        }
        for (std::size_t i = 0; i < n; ++i) {
            T v = make_value_t<T>(i);
            while (!q.push(v)) {
                cpu_pause();
            }
        }
        q.finish();   // 生产者收尾：发布最后一批不足批次的写入
    });

    std::thread consumer([&] {
        pin_this_thread(cons_core);
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            cpu_pause();
        }
        u64 last = __rdtsc();
        bool first = true;
        for (std::size_t i = 0; i < n; ++i) {
            T v{};
            while (!q.pop(v)) {
                cpu_pause();
            }
            if (!check_value_t(v, i)) {
                bad.store(1, std::memory_order_relaxed);
            }
            const u64 now = __rdtsc();
            if (!first) {
                gaps.push_back(now - last);
            }
            first = false;
            last = now;
        }
    });

    while (ready.load(std::memory_order_acquire) != 2) {
        cpu_pause();
    }
    go.store(true, std::memory_order_release);
    producer.join();
    consumer.join();

    ok_out = bad.load(std::memory_order_relaxed) == 0;
    std::sort(gaps.begin(), gaps.end());
    auto pct = [&](double p) -> double {
        if (gaps.empty()) {
            return 0.0;
        }
        std::size_t idx = static_cast<std::size_t>(p * static_cast<double>(gaps.size() - 1));
        const u64 cycles = gaps[idx] > g_rdtsc_overhead ? gaps[idx] - g_rdtsc_overhead : 0;
        return static_cast<double>(cycles) * 1e9 / g_tsc_hz;
    };
    tail_result r;
    r.p50 = pct(0.50);
    r.p90 = pct(0.90);
    r.p99 = pct(0.99);
    r.p999 = pct(0.999);
    r.max = pct(1.0);
    return r;
}

// --- CSV ------------------------------------------------------------------

void emit(const char* scenario, const char* lib, const char* x, int rep,
          const char* metric, double value) {
    std::printf("%s,%s,%s,%d,%s,%.4f\n", scenario, lib, x, rep, metric, value);
}

void emit_num(const char* scenario, const char* lib, double x, int rep,
              const char* metric, double value) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.0f", x);
    emit(scenario, lib, buf, rep, metric, value);
}

// --- scenarios ------------------------------------------------------------

template <class T, class Q>
void run_capacity_lib(const char* lib, std::size_t n, int prod, int cons) {
    const std::size_t caps[] = {2, 4, 8, 16, 64, 256, 1024, 4096, 16384};
    for (std::size_t cap : caps) {
        for (int rep = 0; rep < kReps; ++rep) {
            const auto r = measure_ping<T, Q>(cap, n, prod, cons);
            emit_num("capacity", lib, static_cast<double>(cap), rep, "ns", r.ns);
            emit_num("capacity", lib, static_cast<double>(cap), rep, "fails",
                     static_cast<double>(r.fails));
        }
    }
}

void run_capacity() {
    constexpr std::size_t n = 1'000'000;
    run_capacity_lib<u64, ours_adapter<u64>>("spsc", n, g_prod_core, g_cons_core);
    run_capacity_lib<u64, rigtorp_adapter<u64>>("rigtorp", n, g_prod_core, g_cons_core);
    run_capacity_lib<u64, moodycamel_adapter<u64>>("moodycamel", n, g_prod_core, g_cons_core);
    run_capacity_lib<u64, lfqueue_adapter<u64>>("LFQueue", n, g_prod_core, g_cons_core);
}

template <class T, class Q>
void run_bulk_lib(const char* lib, std::size_t n, int prod, int cons) {
    const std::size_t batches[] = {1, 2, 4, 8, 16, 32, 64, 128};
    for (std::size_t batch : batches) {
        for (int rep = 0; rep < kReps; ++rep) {
            u64 fails = 0;
            bool ok = true;
            const double ns = measure_bulk<T, Q>(1024, batch, n, prod, cons, fails, ok);
            emit_num("bulk", lib, static_cast<double>(batch), rep, "ns_per_elem", ns);
            emit_num("bulk", lib, static_cast<double>(batch), rep, "fails",
                     static_cast<double>(fails));
            emit_num("bulk", lib, static_cast<double>(batch), rep, "ok", ok ? 1.0 : 0.0);
        }
    }
}

void run_bulk() {
    constexpr std::size_t n = 2'000'000;
    run_bulk_lib<u64, ours_adapter<u64>>("spsc", n, g_prod_core, g_cons_core);
    run_bulk_lib<u64, ours_elem_adapter<u64>>("spsc_elem", n, g_prod_core, g_cons_core);
    run_bulk_lib<u64, rigtorp_adapter<u64>>("rigtorp", n, g_prod_core, g_cons_core);
    run_bulk_lib<u64, moodycamel_adapter<u64>>("moodycamel", n, g_prod_core, g_cons_core);
    run_bulk_lib<u64, lfqueue_adapter<u64>>("LFQueue", n, g_prod_core, g_cons_core);
    run_bulk_lib<u64, lfqueue_batch_adapter<u64>>("LFQueue_batch", n, g_prod_core, g_cons_core);
}

template <class T, class Q>
void run_topology_lib(const char* lib, int prod, int cons) {
    struct scenario {
        const char* name;
        int a;
        int b;
    };
    std::vector<scenario> scenarios;
    scenarios.push_back({"diff_physical", prod, cons});
    if (g_has_smt) {
        scenarios.push_back({"smt_siblings", g_smt_a, g_smt_b});
    }
    scenarios.push_back({"same_logical", prod, prod});

    for (const auto& s : scenarios) {
        const std::size_t n = std::strcmp(s.name, "same_logical") == 0 ? 200'000 : 1'000'000;
        for (int rep = 0; rep < kReps; ++rep) {
            const auto r = measure_ping<T, Q>(1024, n, s.a, s.b);
            emit("topology", lib, s.name, rep, "ns", r.ns);
        }
    }
}

void run_topology() {
    run_topology_lib<u64, ours_adapter<u64>>("spsc", g_prod_core, g_cons_core);
    run_topology_lib<u64, rigtorp_adapter<u64>>("rigtorp", g_prod_core, g_cons_core);
    run_topology_lib<u64, moodycamel_adapter<u64>>("moodycamel", g_prod_core, g_cons_core);
    run_topology_lib<u64, lfqueue_adapter<u64>>("LFQueue", g_prod_core, g_cons_core);
}

template <class T, class Q>
void run_tail_lib(const char* lib) {
    constexpr std::size_t n = 2'000'000;
    for (int rep = 0; rep < kReps; ++rep) {
        bool ok = true;
        const tail_result r = measure_tail<T, Q>(1024, n, g_prod_core, g_cons_core, ok);
        emit_num("tail", lib, 0.0, rep, "p50", r.p50);
        emit_num("tail", lib, 0.0, rep, "p90", r.p90);
        emit_num("tail", lib, 0.0, rep, "p99", r.p99);
        emit_num("tail", lib, 0.0, rep, "p999", r.p999);
        emit_num("tail", lib, 0.0, rep, "max", r.max);
        emit_num("tail", lib, 0.0, rep, "ok", ok ? 1.0 : 0.0);
    }
}

void run_tail() {
    run_tail_lib<u64, ours_adapter<u64>>("spsc");
    run_tail_lib<u64, rigtorp_adapter<u64>>("rigtorp");
    run_tail_lib<u64, moodycamel_adapter<u64>>("moodycamel");
    run_tail_lib<u64, lfqueue_adapter<u64>>("LFQueue");
}

template <std::size_t N>
void run_msg_size() {
    using T = payload<N>;
    constexpr std::size_t n = 1'000'000;
    const int reps = kReps;
    for (int rep = 0; rep < reps; ++rep) {
        const auto a = measure_ping<T, ours_adapter<T>>(1024, n, g_prod_core, g_cons_core);
        emit_num("msg", "spsc", static_cast<double>(sizeof(T)), rep, "ns", a.ns);
        const auto b = measure_ping<T, rigtorp_adapter<T>>(1024, n, g_prod_core, g_cons_core);
        emit_num("msg", "rigtorp", static_cast<double>(sizeof(T)), rep, "ns", b.ns);
        const auto c = measure_ping<T, moodycamel_adapter<T>>(1024, n, g_prod_core, g_cons_core);
        emit_num("msg", "moodycamel", static_cast<double>(sizeof(T)), rep, "ns", c.ns);
        const auto d = measure_ping<T, lfqueue_adapter<T>>(1024, n, g_prod_core, g_cons_core);
        emit_num("msg", "LFQueue", static_cast<double>(sizeof(T)), rep, "ns", d.ns);
    }
}

void run_msg() {
    run_msg_size<8>();
    run_msg_size<16>();
    run_msg_size<32>();
    run_msg_size<64>();
    run_msg_size<128>();
    run_msg_size<256>();
}

} // namespace

int main(int argc, char** argv) {
    SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS);
    init_cores();
    pin_this_thread(g_main_core);
    g_tsc_hz = calibrate_tsc();
    g_rdtsc_overhead = rdtsc_overhead();

    std::printf("scenario,lib,x,rep,metric,value\n");
    std::fflush(stdout);

    bool selected = false;
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (std::strcmp(arg, "capacity") == 0) {
            run_capacity();
            selected = true;
        } else if (std::strcmp(arg, "bulk") == 0) {
            run_bulk();
            selected = true;
        } else if (std::strcmp(arg, "topology") == 0) {
            run_topology();
            selected = true;
        } else if (std::strcmp(arg, "tail") == 0) {
            run_tail();
            selected = true;
        } else if (std::strcmp(arg, "msg") == 0) {
            run_msg();
            selected = true;
        }
    }
    if (!selected) {
        run_capacity();
        run_bulk();
        run_topology();
        run_tail();
        run_msg();
    }
    std::fflush(stdout);
    return 0;
}
