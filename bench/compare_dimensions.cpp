// bench/compare_dimensions.cpp
// 额外维度的 SPSC 交叉对比基准（与 bench/compare_bench.cpp、bench/compare_matrix.cpp 互补）。
//
// 覆盖的新维度：
//   elemsize        元素大小 1/8/32/64/128 字节：每元素成本与有效带宽 GB/s
//   elemsize_bulk   同一组元素大小，但走 16 元素批量，观察大元素下流式拷贝的收益
//   bulk            批量大小 1..512 扫描（固定容量 1024），找批量收益拐点
//   capacity        容量 2..65536 宽扫描（u64），观察缓存效应与容量断崖
//   mismatch_pfast  生产者快/消费者慢：队列满时的背压、失败率、忙等 CPU 占用
//   mismatch_cfast  消费者快/生产者慢：队列空时的饥饿、空转 CPU 占用
//   latency         往返 ping-pong 延迟分位数 p50/p90/p99/p99.9/max
//   affinity        同逻辑核 / 超线程兄弟 / 不同物理核 / 不绑定 的跨核成本
//   stability       同一队列连续 16 窗口 vs 每窗口重建队列的稳定性与漂移
//
// 方法学（与既有 bench 一致的部分不再重复）：
//   * 每个 case 先跑 warmup 轮再跑 rounds 轮测量；库之间逐轮轮转顺序（rotating order），
//     以抵消机器漂移与频率变化；报告跨轮中位数，并给出样本标准差与变异系数 CV%；
//   * 生产者/消费者线程默认绑定到不同物理核，主线程单独绑核；亲和性维度显式指定；
//   * 忙等默认用 YieldProcessor()；同逻辑核场景改用 SwitchToThread()，否则调度量子
//     （Windows 默认 10-15ms 级）会被原样计入延迟，测量失去意义（见 affinity 段注释）；
//   * 延迟样本用 __rdtsc() 采集，并对每个样本扣除实测的 rdtsc 成对开销；
//   * CPU 占用用 QueryThreadCycleTime 采集（比 GetThreadTimes 的 15.6ms 粒度细），
//     并按实测的「满载核心周期速率」归一，因此 100% 表示吃满一个逻辑核；
//   * 输出：stdout 摘要表 + results_dimensions.csv（聚合）+ results_dimensions_raw.csv（逐轮）。

#include <spsc/yring.hpp>

#include <rigtorp/SPSCQueue.h>
#include <readerwriterqueue.h>
#include <ring.hpp> // LFQueue-master/include/ring.hpp

#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using u64 = std::uint64_t;
using clock_type = std::chrono::steady_clock;

// ---------------------------------------------------------------- 环境 -----

int g_main_core = 0;
int g_prod_core = 1;
int g_cons_core = 2;
int g_smt_a = -1;   // 同一物理核的一对逻辑 CPU：a
int g_smt_b = -1;   // 同一物理核的一对逻辑 CPU：b
bool g_has_smt = false;
double g_tsc_hz = 1.0;
u64 g_rdtsc_overhead = 0;
double g_cycle_rate = 1.0;   // 满载逻辑核上 QueryThreadCycleTime 每秒计数

void cpu_pause() noexcept { YieldProcessor(); }

template <bool YIELD>
inline void relax() noexcept {
    if constexpr (YIELD) {
        SwitchToThread();
    } else {
        YieldProcessor();
    }
}

// core < 0 表示取消绑定（恢复全部逻辑核），用于 no_affinity 对照。
void pin_this_thread(int core) {
    if (core < 0) {
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        const DWORD_PTR all = si.dwNumberOfProcessors >= 64
                                  ? ~static_cast<DWORD_PTR>(0)
                                  : (static_cast<DWORD_PTR>(1) << si.dwNumberOfProcessors) - 1;
        SetThreadAffinityMask(GetCurrentThread(), all);
        return;
    }
    if (core >= 64) {
        return;
    }
    SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(1) << core);
}

u64 thread_cycles(HANDLE h) {
    u64 c = 0;
    if (!QueryThreadCycleTime(h, &c)) {
        return 0;
    }
    return c;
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

int first_bit(DWORD_PTR mask) {
    for (int bit = 0; bit < 64; ++bit) {
        if (mask & (static_cast<DWORD_PTR>(1) << bit)) {
            return bit;
        }
    }
    return 0;
}

struct core_info {
    DWORD_PTR mask;
    BYTE efficiency;
};

// 与 compare_matrix.cpp 相同的选核策略：优先最高能效等级（混合架构 P 核），
// 主线程用第一个核，两个工作线程用其余核。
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

    // 取一个带 2 个逻辑 CPU 的物理核作为超线程兄弟对。
    for (const auto& c : chosen) {
        const auto bits = mask_bits(c.mask);
        if (bits.size() >= 2) {
            g_smt_a = bits[0];
            g_smt_b = bits[1];
            g_has_smt = true;
            break;
        }
    }
}

double calibrate_tsc() {
    const auto t0 = clock_type::now();
    const u64 c0 = __rdtsc();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const u64 c1 = __rdtsc();
    const auto t1 = clock_type::now();
    const double sec = std::chrono::duration<double>(t1 - t0).count();
    return static_cast<double>(c1 - c0) / sec;
}

// 背靠背两次 rdtsc 的最小差值 == 一个成对测量本身的固定开销。
u64 rdtsc_overhead() {
    u64 best = ~u64{0};
    for (int i = 0; i < 1'000'000; ++i) {
        const u64 a = __rdtsc();
        const u64 b = __rdtsc();
        const u64 d = b - a;
        if (d < best) {
            best = d;
        }
    }
    return best;
}

// QueryThreadCycleTime 在多数机器上等价于 TSC（可能受睿频影响），
// 因此先实测「吃满一个逻辑核 1 秒能计多少周期」，再用它归一 CPU 占用。
double calibrate_cycle_rate() {
    volatile u64 sink = 0;
    const auto t0 = clock_type::now();
    const u64 c0 = thread_cycles(GetCurrentThread());
    while (std::chrono::duration<double>(clock_type::now() - t0).count() < 0.05) {
        sink += __rdtsc();
    }
    const u64 c1 = thread_cycles(GetCurrentThread());
    const auto t1 = clock_type::now();
    const double sec = std::chrono::duration<double>(t1 - t0).count();
    (void)sink;
    if (sec <= 0.0 || c1 <= c0) {
        return 1.0;
    }
    return static_cast<double>(c1 - c0) / sec;
}

// ---------------------------------------------------------------- 统计 -----

struct stats {
    double median = 0.0;
    double mean = 0.0;
    double sd = 0.0;
    double cv = 0.0;   // 变异系数 %
    double min = 0.0;
    double max = 0.0;
};

stats compute_stats(const std::vector<double>& v) {
    stats s;
    if (v.empty()) {
        return s;
    }
    std::vector<double> sorted = v;
    std::sort(sorted.begin(), sorted.end());
    s.min = sorted.front();
    s.max = sorted.back();
    s.median = sorted[sorted.size() / 2];
    double sum = 0.0;
    for (double x : v) {
        sum += x;
    }
    s.mean = sum / static_cast<double>(v.size());
    if (v.size() > 1) {
        double acc = 0.0;
        for (double x : v) {
            const double d = x - s.mean;
            acc += d * d;
        }
        s.sd = std::sqrt(acc / static_cast<double>(v.size() - 1));
    }
    s.cv = (s.mean > 0.0) ? (100.0 * s.sd / s.mean) : 0.0;
    return s;
}

// ------------------------------------------------------ 逐轮记录与聚合 ----

struct measurement {
    std::map<std::string, double> m;
    bool ok = true;
};

struct bench_case {
    std::string dim;
    std::string lib;
    std::string x;
    std::string primary;   // 摘要表里展示的指标
    std::function<measurement()> run;
};

struct entry {
    std::string dim;
    std::string lib;
    std::string x;
    std::map<std::string, std::vector<double>> series;
    bool ok = true;
};

struct collector {
    std::vector<entry> rows;
    std::map<std::string, std::size_t> index;
    FILE* raw = nullptr;

    entry& get(const std::string& dim, const std::string& lib, const std::string& x) {
        const std::string key = dim + "\x1f" + lib + "\x1f" + x;
        const auto it = index.find(key);
        if (it != index.end()) {
            return rows[it->second];
        }
        rows.push_back(entry{dim, lib, x, {}, true});
        index[key] = rows.size() - 1;
        return rows.back();
    }

    void add(const bench_case& c, const measurement& m, int round) {
        entry& e = get(c.dim, c.lib, c.x);
        e.ok = e.ok && m.ok;
        e.series["ok"].push_back(m.ok ? 1.0 : 0.0);
        if (raw != nullptr) {
            std::fprintf(raw, "%s,%s,%s,ok,%d,%.0f\n", c.dim.c_str(), c.lib.c_str(),
                         c.x.c_str(), round, m.ok ? 1.0 : 0.0);
        }
        for (const auto& kv : m.m) {
            e.series[kv.first].push_back(kv.second);
            if (raw != nullptr) {
                std::fprintf(raw, "%s,%s,%s,%s,%d,%.6f\n", c.dim.c_str(), c.lib.c_str(),
                             c.x.c_str(), kv.first.c_str(), round, kv.second);
            }
        }
        if (raw != nullptr) {
            std::fflush(raw);
        }
    }
};

collector g_rows;
std::map<std::string, std::string> g_primary;   // dim -> 主指标名

void run_cases(const char* title, std::vector<bench_case>& cases, int warmup, int rounds) {
    const std::size_t nc = cases.size();
    if (nc == 0) {
        return;
    }
    g_primary[cases.front().dim] = cases.front().primary;

    std::printf("\n== %s: %zu cases, %d warmup + %d measured ==\n", title, nc, warmup, rounds);
    std::fflush(stdout);

    for (int round = 0; round < warmup + rounds; ++round) {
        for (std::size_t k = 0; k < nc; ++k) {
            const std::size_t idx = (k + static_cast<std::size_t>(round)) % nc;
            const bench_case& c = cases[idx];
            std::printf("  r%-2d %-13s %-13s x=%-6s ", round - warmup + 1,
                        c.dim.c_str(), c.lib.c_str(), c.x.c_str());
            std::fflush(stdout);
            const auto w0 = clock_type::now();
            const measurement m = c.run();
            const auto w1 = clock_type::now();
            const double ms = std::chrono::duration<double, std::milli>(w1 - w0).count();
            double pv = 0.0;
            const auto it = m.m.find(c.primary);
            if (it != m.m.end()) {
                pv = it->second;
            }
            std::printf("%s=%9.3f wall=%7.1fms %s\n", c.primary.c_str(), pv, ms,
                        m.ok ? "ok" : "CHECK-FAILED");
            std::fflush(stdout);
            if (round >= warmup) {
                g_rows.add(c, m, round - warmup);
            }
        }
    }
}

void write_aggregate(FILE* f) {
    std::fprintf(f, "dim,lib,x,metric,median,mean,sd,cv_pct,min,max,n\n");
    for (const auto& e : g_rows.rows) {
        for (const auto& kv : e.series) {
            const stats s = compute_stats(kv.second);
            std::fprintf(f, "%s,%s,%s,%s,%.6f,%.6f,%.6f,%.4f,%.6f,%.6f,%zu\n",
                         e.dim.c_str(), e.lib.c_str(), e.x.c_str(), kv.first.c_str(),
                         s.median, s.mean, s.sd, s.cv, s.min, s.max, kv.second.size());
        }
    }
    std::fflush(f);
}

void dump_summary(FILE* out) {
    std::string cur;
    for (const auto& e : g_rows.rows) {
        if (e.dim != cur) {
            cur = e.dim;
            const std::string& p = g_primary[cur];
            std::fprintf(out, "\n## dim=%s  primary=%s\n", cur.c_str(), p.c_str());
            std::fprintf(out, "%-14s %-11s %12s %9s %12s %5s\n",
                         "lib", "x", "median", "cv_pct", "min", "n");
        }
        const auto it = e.series.find(g_primary[cur]);
        if (it == e.series.end()) {
            continue;
        }
        const stats s = compute_stats(it->second);
        std::fprintf(out, "%-14s %-11s %12.3f %9.2f %12.3f %5zu%s\n",
                     e.lib.c_str(), e.x.c_str(), s.median, s.cv, s.min, it->second.size(),
                     e.ok ? "" : "  CHECK-FAILED");
    }
    std::fflush(out);
}

// --------------------------------------------------- 元素类型与适配器 ----

template <std::size_t N>
struct payload {
    static_assert(N % 8 == 0, "payload 大小必须是 8 的倍数");
    u64 v[N / 8];
};

template <class T>
T make_value(u64 i) {
    if constexpr (std::is_same_v<T, std::uint8_t>) {
        return static_cast<std::uint8_t>((i * 131u) & 0xFFu);
    } else if constexpr (std::is_integral_v<T>) {
        return static_cast<T>(i);
    } else {
        T p{};
        p.v[0] = i;
        return p;
    }
}

template <class T>
bool check_value(const T& v, u64 i) {
    if constexpr (std::is_same_v<T, std::uint8_t>) {
        return v == static_cast<std::uint8_t>((i * 131u) & 0xFFu);
    } else if constexpr (std::is_integral_v<T>) {
        return v == static_cast<T>(i);
    } else {
        return v.v[0] == i;
    }
}

// 每个适配器提供 push / pop / push_bulk / pop_bulk，语义相同。
// native_bulk 为 false 时 push_bulk 用逐元素循环模拟（与既有 bench 一致）。

// spsc::yring 的批次大小：生产者把写入先攒进自己的私有窗口，攒够
// kAdaptiveBatch 个才做一次 release store 让消费者看见；消费者同样攒够（或把
// 本次窗口读空）才做一次 release，把消费位置还给生产者。一次发布/归还要跨核搬
// 一整条缓存行，成本固定；逐元素发布等于把这笔固定成本按元素支付，yring 的零原子
// 写路径就白做了。
//
// 取 64：容量 1024 时 64 个元素约占 1/16 环深，既能把发布成本摊销到每元素零点几
// ns，又不会因为批次过大把可用深度吃光、拉高流水线气泡。取 8/16 时跨核发布开销
// 仍占可观比例；取 512 时消费者要等很久才能攒满一批，端到端延迟和启动爬坡变差。
constexpr std::size_t kAdaptiveBatch = 64;

template <class T>
struct lib_spsc {
    static constexpr bool native_bulk = true;
    spsc::yring<T> q;
    std::size_t pending_ = 0;     // 已写入但还没 flush 的元素数
    std::size_t unreleased_ = 0;  // 已消费但还没 release 的元素数

    explicit lib_spsc(std::size_t cap) : q(cap) {}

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
            // 「一次只有一个元素在飞」的往返场景两端互相等死。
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
struct lib_spsc_elem : lib_spsc<T> {   // 本库但逐元素循环：量化原生 bulk 的净收益
    static constexpr bool native_bulk = false;
    using base = lib_spsc<T>;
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
struct lib_rigtorp {
    static constexpr bool native_bulk = false;
    rigtorp::SPSCQueue<T> q;
    explicit lib_rigtorp(std::size_t cap) : q(cap) {}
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
struct lib_moodycamel {
    static constexpr bool native_bulk = false;
    moodycamel::ReaderWriterQueue<T> q;
    explicit lib_moodycamel(std::size_t cap) : q(cap) {}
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
struct lib_lfqueue {
    static constexpr bool native_bulk = false;
    lockfree::SPSCQueue<T> q;
    explicit lib_lfqueue(std::size_t cap) : q(cap) {}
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
struct lib_lfqueue_batch {   // LFQueue 的原生批量接口
    static constexpr bool native_bulk = true;
    lockfree::SPSCQueueBatch<T> q;
    explicit lib_lfqueue_batch(std::size_t cap) : q(cap, 1) {}
    bool push(const T& v) { return q.enqueue(v); }
    bool pop(T& v) { return q.dequeue(v); }
    std::size_t push_bulk(const T* src, std::size_t n) { return q.enqueue_batch(src, n); }
    std::size_t pop_bulk(T* dst, std::size_t n) { return q.dequeue_batch(dst, n); }
    void finish() noexcept {}   // 批量接口即时可见，无需收尾发布
};


// --------------------------------------------------------------- 内核 -----

// 单元素吞吐：生产 n 个、消费 n 个，报告每元素 ns 与两端 CPU 占用。
struct window_result {
    double ns_per_el = 0.0;
    double cpu_prod_pct = 0.0;
    double cpu_cons_pct = 0.0;
    u64 fails_p = 0;
    u64 fails_c = 0;
    bool ok = true;
};

// 在一个已存在的队列上跑一个窗口（stability 维度需要复用队列）。
template <class T, class L>
window_result measure_window(L& q, std::size_t n, int prod_core, int cons_core) {
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<u64> fails_p{0};
    std::atomic<u64> fails_c{0};
    std::atomic<int> bad{0};
    // 线程自己在窗口两端读周期计数；join 提供同步，普通变量即可。
    u64 cyc_p0 = 0;
    u64 cyc_p1 = 0;
    u64 cyc_c0 = 0;
    u64 cyc_c1 = 0;

    std::thread producer([&] {
        pin_this_thread(prod_core);
        u64 fails = 0;
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            cpu_pause();
        }
        cyc_p0 = thread_cycles(GetCurrentThread());
        for (std::size_t i = 0; i < n; ++i) {
            const T v = make_value<T>(static_cast<u64>(i));
            while (!q.push(v)) {
                ++fails;
                cpu_pause();
            }
        }
        cyc_p1 = thread_cycles(GetCurrentThread());
        q.finish();   // 生产者收尾：发布最后一批不足批次的写入（不计入生产侧 CPU 时间）
        fails_p.store(fails, std::memory_order_relaxed);
    });

    std::thread consumer([&] {
        pin_this_thread(cons_core);
        u64 fails = 0;
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            cpu_pause();
        }
        cyc_c0 = thread_cycles(GetCurrentThread());
        for (std::size_t i = 0; i < n; ++i) {
            T v{};
            while (!q.pop(v)) {
                ++fails;
                cpu_pause();
            }
            if (!check_value<T>(v, static_cast<u64>(i))) {
                bad.store(1, std::memory_order_relaxed);
            }
        }
        cyc_c1 = thread_cycles(GetCurrentThread());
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
    const u64 cp0 = cyc_p0;
    const u64 cp1 = cyc_p1;
    const u64 cc0 = cyc_c0;
    const u64 cc1 = cyc_c1;

    const double wall_ns = std::chrono::duration<double, std::nano>(t1 - t0).count();
    const double wall_s = wall_ns * 1e-9;
    window_result r;
    r.ns_per_el = wall_ns / static_cast<double>(n);
    if (wall_s > 0.0 && g_cycle_rate > 0.0) {
        r.cpu_prod_pct = 100.0 * static_cast<double>(cp1 - cp0) / (g_cycle_rate * wall_s);
        r.cpu_cons_pct = 100.0 * static_cast<double>(cc1 - cc0) / (g_cycle_rate * wall_s);
    }
    r.fails_p = fails_p.load(std::memory_order_relaxed);
    r.fails_c = fails_c.load(std::memory_order_relaxed);
    r.ok = bad.load(std::memory_order_relaxed) == 0;
    return r;
}

template <class T, class L>
window_result measure_throughput(std::size_t cap, std::size_t n, int prod_core, int cons_core) {
    L q(cap);
    return measure_window<T, L>(q, n, prod_core, cons_core);
}


// 往返延迟分位数：严格 1 个元素在飞行，生产者测 push 开始到收到 ack 的周期数。
struct rtt_result {
    double p50 = 0.0;
    double p90 = 0.0;
    double p99 = 0.0;
    double p999 = 0.0;
    double max = 0.0;
    double mean = 0.0;
    bool ok = true;
};

template <class T, class L, bool YIELD>
rtt_result measure_rtt(std::size_t cap, std::size_t n, int prod_core, int cons_core) {
    // 往返必须用两条单向队列：请求 qa（producer->consumer）与应答 qb（consumer->producer）。
    // 若只用一条队列、让消费者把 ack 写回同一条队列，则 producer 端点的 tail_ 会被两个
    // 线程同时推进（非原子），既违反 SPSC 契约也会真的丢更新并死锁。
    L qa(cap);
    L qb(cap);
    std::vector<u64> cyc(n, 0);
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<int> bad{0};

    std::thread producer([&] {
        pin_this_thread(prod_core);
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            relax<YIELD>();
        }
        for (std::size_t i = 0; i < n; ++i) {
            const T v = make_value<T>(static_cast<u64>(i));
            const u64 t0 = __rdtsc();
            while (!qa.push(v)) {
                relax<YIELD>();
            }
            T ack{};
            while (!qb.pop(ack)) {
                relax<YIELD>();
            }
            cyc[i] = __rdtsc() - t0;
            if (!check_value<T>(ack, static_cast<u64>(i))) {
                bad.store(1, std::memory_order_relaxed);
            }
        }
        qa.finish();   // 请求通道的生产者是本线程：收尾发布（逐元素路径已 flush，这里是保险）
    });

    std::thread consumer([&] {
        pin_this_thread(cons_core);
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            relax<YIELD>();
        }
        for (std::size_t i = 0; i < n; ++i) {
            T v{};
            while (!qa.pop(v)) {
                relax<YIELD>();
            }
            if (!check_value<T>(v, static_cast<u64>(i))) {
                bad.store(1, std::memory_order_relaxed);
            }
            const T ack = make_value<T>(static_cast<u64>(i));
            while (!qb.push(ack)) {
                relax<YIELD>();
            }
        }
        qb.finish();   // 应答通道的生产者是本线程：收尾发布
    });

    while (ready.load(std::memory_order_acquire) != 2) {
        relax<YIELD>();
    }
    go.store(true, std::memory_order_release);
    producer.join();
    consumer.join();

    std::sort(cyc.begin(), cyc.end());
    rtt_result r;
    r.ok = bad.load(std::memory_order_relaxed) == 0;
    if (cyc.empty()) {
        return r;
    }
    auto at = [&](double p) -> double {
        std::size_t idx = static_cast<std::size_t>(p * static_cast<double>(cyc.size() - 1));
        if (idx >= cyc.size()) {
            idx = cyc.size() - 1;
        }
        const u64 c = (cyc[idx] > g_rdtsc_overhead) ? (cyc[idx] - g_rdtsc_overhead) : 0;
        return static_cast<double>(c) * 1e9 / g_tsc_hz;
    };
    r.p50 = at(0.50);
    r.p90 = at(0.90);
    r.p99 = at(0.99);
    r.p999 = at(0.999);
    r.max = at(1.0);
    double sum = 0.0;
    for (u64 c : cyc) {
        sum += static_cast<double>((c > g_rdtsc_overhead) ? (c - g_rdtsc_overhead) : 0);
    }
    r.mean = (sum / static_cast<double>(cyc.size())) * 1e9 / g_tsc_hz;
    return r;
}


// 批量吞吐：两端都按 batch 为块推进，报告每元素 ns。
struct bulk_result {
    double ns_per_el = 0.0;
    u64 fails = 0;
    bool ok = true;
};

template <class T, class L>
bulk_result measure_bulk(L& q, std::size_t n, std::size_t batch, int prod_core, int cons_core) {
    std::vector<T> src(batch);
    std::vector<T> dst(batch);
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<u64> fails_p{0};
    std::atomic<u64> fails_c{0};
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
            for (std::size_t i = 0; i < k; ++i) {
                src[i] = make_value<T>(static_cast<u64>(sent + i));
            }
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
            // 每块只校验首元素（与 compare_bench.cpp 一致），避免校验成本污染吞吐。
            if (!check_value<T>(dst[0], static_cast<u64>(received))) {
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

    const double wall_ns = std::chrono::duration<double, std::nano>(t1 - t0).count();
    bulk_result r;
    r.ns_per_el = wall_ns / static_cast<double>(n);
    r.fails = fails_p.load(std::memory_order_relaxed) + fails_c.load(std::memory_order_relaxed);
    r.ok = bad.load(std::memory_order_relaxed) == 0;
    return r;
}


inline void spin_cycles(u64 cycles) noexcept {
    if (cycles == 0) {
        return;
    }
    const u64 t0 = __rdtsc();
    while (__rdtsc() - t0 < cycles) {
        YieldProcessor();
    }
}

// 生产/消费速率失配：一端每轮插入固定周期延迟，另一端忙等。
enum class slow_side { none, producer, consumer };

struct mismatch_result {
    double elems_per_s = 0.0;
    double prod_ok_ratio = 0.0;
    double cons_ok_ratio = 0.0;
    double prod_cpu_pct = 0.0;
    double cons_cpu_pct = 0.0;
    double occupancy = 0.0;
    bool ok = true;
};

template <class T, class L>
mismatch_result measure_mismatch(std::size_t cap, double window_s, u64 slow_cycles,
                                 slow_side side, int prod_core, int cons_core) {
    L q(cap);
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<bool> stop{false};
    std::atomic<u64> p_ok{0};
    std::atomic<u64> p_fail{0};
    std::atomic<u64> c_ok{0};
    std::atomic<u64> c_fail{0};
    std::atomic<int> bad{0};
    u64 cyc_p0 = 0;
    u64 cyc_p1 = 0;
    u64 cyc_c0 = 0;
    u64 cyc_c1 = 0;

    std::thread producer([&] {
        pin_this_thread(prod_core);
        u64 ok = 0;
        u64 fail = 0;
        u64 idx = 0;
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            cpu_pause();
        }
        cyc_p0 = thread_cycles(GetCurrentThread());
        while (!stop.load(std::memory_order_relaxed)) {
            if (side == slow_side::producer) {
                spin_cycles(slow_cycles);
            }
            const T v = make_value<T>(idx);
            if (q.push(v)) {
                ++ok;
                ++idx;
            } else {
                ++fail;
                cpu_pause();
            }
        }
        cyc_p1 = thread_cycles(GetCurrentThread());
        q.finish();   // 生产者收尾：让消费者能读完已写入但尚未发布的元素
        p_ok.store(ok, std::memory_order_relaxed);
        p_fail.store(fail, std::memory_order_relaxed);
    });

    std::thread consumer([&] {
        pin_this_thread(cons_core);
        u64 ok = 0;
        u64 fail = 0;
        u64 expected = 0;
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            cpu_pause();
        }
        cyc_c0 = thread_cycles(GetCurrentThread());
        while (!stop.load(std::memory_order_relaxed)) {
            if (side == slow_side::consumer) {
                spin_cycles(slow_cycles);
            }
            T v{};
            if (q.pop(v)) {
                ++ok;
                if (!check_value<T>(v, expected)) {
                    bad.store(1, std::memory_order_relaxed);
                }
                ++expected;
            } else {
                ++fail;
                cpu_pause();
            }
        }
        cyc_c1 = thread_cycles(GetCurrentThread());
        c_ok.store(ok, std::memory_order_relaxed);
        c_fail.store(fail, std::memory_order_relaxed);
    });

    while (ready.load(std::memory_order_acquire) != 2) {
        cpu_pause();
    }
    const auto t0 = clock_type::now();
    go.store(true, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::duration<double>(window_s));
    const auto t1 = clock_type::now();
    stop.store(true, std::memory_order_release);
    producer.join();
    consumer.join();
    const u64 cp0 = cyc_p0;
    const u64 cp1 = cyc_p1;
    const u64 cc0 = cyc_c0;
    const u64 cc1 = cyc_c1;

    const double wall_s = std::chrono::duration<double>(t1 - t0).count();
    const double pok = static_cast<double>(p_ok.load(std::memory_order_relaxed));
    const double pfail = static_cast<double>(p_fail.load(std::memory_order_relaxed));
    const double cok = static_cast<double>(c_ok.load(std::memory_order_relaxed));
    const double cfail = static_cast<double>(c_fail.load(std::memory_order_relaxed));

    mismatch_result r;
    if (wall_s > 0.0) {
        r.elems_per_s = cok / wall_s;
        r.prod_ok_ratio = (pok + pfail > 0.0) ? (pok / (pok + pfail)) : 0.0;
        r.cons_ok_ratio = (cok + cfail > 0.0) ? (cok / (cok + cfail)) : 0.0;
        if (g_cycle_rate > 0.0) {
            r.prod_cpu_pct = 100.0 * static_cast<double>(cp1 - cp0) / (g_cycle_rate * wall_s);
            r.cons_cpu_pct = 100.0 * static_cast<double>(cc1 - cc0) / (g_cycle_rate * wall_s);
        }
        const double occ = (pok - cok) / static_cast<double>(cap);
        r.occupancy = (occ < 0.0) ? 0.0 : occ;
    }
    r.ok = bad.load(std::memory_order_relaxed) == 0;
    return r;
}


// ------------------------------------------------------------ 维度构建 ----

constexpr std::size_t kCap = 1024;

template <class T, class L>
void add_tp_case(std::vector<bench_case>& cs, const char* dim, const char* lib, const std::string& x,
                 std::size_t cap, std::size_t n, int prod_core, int cons_core) {
    cs.push_back(bench_case{dim, lib, x, "ns_per_el", [cap, n, prod_core, cons_core]() {
        const window_result r = measure_throughput<T, L>(cap, n, prod_core, cons_core);
        measurement m;
        m.ok = r.ok;
        m.m["ns_per_el"] = r.ns_per_el;
        m.m["mops"] = 1000.0 / r.ns_per_el;
        m.m["gbps"] = static_cast<double>(sizeof(T)) / r.ns_per_el;
        m.m["cpu_prod_pct"] = r.cpu_prod_pct;
        m.m["cpu_cons_pct"] = r.cpu_cons_pct;
        m.m["fails_p"] = static_cast<double>(r.fails_p);
        m.m["fails_c"] = static_cast<double>(r.fails_c);
        return m;
    }});
}

template <class T, class L>
void add_bulk_case(std::vector<bench_case>& cs, const char* dim, const char* lib, const std::string& x,
                   std::size_t cap, std::size_t n, std::size_t batch, int p, int c) {
    cs.push_back(bench_case{dim, lib, x, "ns_per_el", [cap, n, batch, p, c]() {
        L q(cap);
        const bulk_result r = measure_bulk<T, L>(q, n, batch, p, c);
        measurement m;
        m.ok = r.ok;
        m.m["ns_per_el"] = r.ns_per_el;
        m.m["mops"] = 1000.0 / r.ns_per_el;
        m.m["gbps"] = static_cast<double>(sizeof(T)) / r.ns_per_el;
        m.m["fails"] = static_cast<double>(r.fails);
        return m;
    }});
}

template <class T>
void add_elemsize_cases(std::vector<bench_case>& cs, std::size_t cap, std::size_t n, int p, int c) {
    const std::string x = std::to_string(sizeof(T));
    add_tp_case<T, lib_spsc<T>>(cs, "elemsize", "spsc", x, cap, n, p, c);
    add_tp_case<T, lib_rigtorp<T>>(cs, "elemsize", "rigtorp", x, cap, n, p, c);
    add_tp_case<T, lib_moodycamel<T>>(cs, "elemsize", "moodycamel", x, cap, n, p, c);
    add_tp_case<T, lib_lfqueue<T>>(cs, "elemsize", "LFQueue", x, cap, n, p, c);
}

template <class T>
void add_elemsize_bulk_cases(std::vector<bench_case>& cs, std::size_t cap, std::size_t n,
                             std::size_t batch, int p, int c) {
    const std::string x = std::to_string(sizeof(T));
    add_bulk_case<T, lib_spsc<T>>(cs, "elemsize_bulk", "spsc", x, cap, n, batch, p, c);
    add_bulk_case<T, lib_spsc_elem<T>>(cs, "elemsize_bulk", "spsc_elem", x, cap, n, batch, p, c);
    add_bulk_case<T, lib_lfqueue_batch<T>>(cs, "elemsize_bulk", "LFQueue_batch", x, cap, n, batch, p, c);
}

template <class T, class L, bool YIELD>
void add_rtt_case(std::vector<bench_case>& cs, const char* dim, const char* lib, const std::string& x,
                  std::size_t cap, std::size_t n, int p, int c) {
    cs.push_back(bench_case{dim, lib, x, "p50_ns", [cap, n, p, c]() {
        const rtt_result r = measure_rtt<T, L, YIELD>(cap, n, p, c);
        measurement m;
        m.ok = r.ok;
        m.m["p50_ns"] = r.p50;
        m.m["p90_ns"] = r.p90;
        m.m["p99_ns"] = r.p99;
        m.m["p999_ns"] = r.p999;
        m.m["max_ns"] = r.max;
        m.m["mean_ns"] = r.mean;
        return m;
    }});
}

template <class L>
void add_rtt_all(std::vector<bench_case>& cs, const char* dim, const char* lib, const std::string& x,
                 std::size_t cap, std::size_t n, int p, int c, bool yield) {
    if (yield) {
        add_rtt_case<u64, L, true>(cs, dim, lib, x, cap, n, p, c);
    } else {
        add_rtt_case<u64, L, false>(cs, dim, lib, x, cap, n, p, c);
    }
}

template <class T, class L>
void add_mismatch_case(std::vector<bench_case>& cs, const char* dim, const char* lib,
                       const std::string& x, std::size_t cap, double window_s, u64 slow_cycles,
                       slow_side side, int p, int c) {
    cs.push_back(bench_case{dim, lib, x, "mops", [cap, window_s, slow_cycles, side, p, c]() {
        const mismatch_result r = measure_mismatch<T, L>(cap, window_s, slow_cycles, side, p, c);
        measurement m;
        m.ok = r.ok;
        m.m["mops"] = r.elems_per_s / 1e6;
        m.m["prod_ok_pct"] = 100.0 * r.prod_ok_ratio;
        m.m["cons_ok_pct"] = 100.0 * r.cons_ok_ratio;
        m.m["cpu_prod_pct"] = r.prod_cpu_pct;
        m.m["cpu_cons_pct"] = r.cons_cpu_pct;
        m.m["occupancy"] = r.occupancy;
        return m;
    }});
}

template <class T, class L>
void add_stability_case(std::vector<bench_case>& cs, const char* dim, const char* lib, const char* x,
                        std::size_t cap, std::size_t window_n, int windows, bool continuous,
                        int p, int c) {
    cs.push_back(bench_case{dim, lib, x, "ns_median", [cap, window_n, windows, continuous, p, c]() {
        std::vector<double> ns;
        ns.reserve(static_cast<std::size_t>(windows));
        if (continuous) {
            L q(cap);
            for (int w = 0; w < windows; ++w) {
                ns.push_back(measure_window<T, L>(q, window_n, p, c).ns_per_el);
            }
        } else {
            for (int w = 0; w < windows; ++w) {
                L q(cap);
                ns.push_back(measure_window<T, L>(q, window_n, p, c).ns_per_el);
            }
        }
        measurement m;
        char name[16];
        for (int w = 0; w < windows; ++w) {
            std::snprintf(name, sizeof(name), "w%02d", w);
            m.m[name] = ns[static_cast<std::size_t>(w)];
        }
        const stats s = compute_stats(ns);
        m.m["ns_median"] = s.median;
        m.m["cv_within_pct"] = s.cv;
        m.m["drift_pct"] = 100.0 * (ns.back() - ns.front()) / s.median;
        return m;
    }});
}

// ---------------------------------------------------------------- 维度 ----

void run_elemsize_dim(int p, int c, int warmup, int rounds) {
    std::vector<bench_case> cs;
    add_elemsize_cases<std::uint8_t>(cs, kCap, 500'000, p, c);
    add_elemsize_cases<u64>(cs, kCap, 500'000, p, c);
    add_elemsize_cases<payload<32>>(cs, kCap, 500'000, p, c);
    add_elemsize_cases<payload<64>>(cs, kCap, 500'000, p, c);
    add_elemsize_cases<payload<128>>(cs, kCap, 500'000, p, c);
    run_cases("elemsize: 单元素吞吐 vs 元素大小 (cap=1024)", cs, warmup, rounds);
}

void run_elemsize_bulk_dim(int p, int c, int warmup, int rounds) {
    std::vector<bench_case> cs;
    add_elemsize_bulk_cases<std::uint8_t>(cs, kCap, 200'000, 16, p, c);
    add_elemsize_bulk_cases<u64>(cs, kCap, 200'000, 16, p, c);
    add_elemsize_bulk_cases<payload<32>>(cs, kCap, 200'000, 16, p, c);
    add_elemsize_bulk_cases<payload<64>>(cs, kCap, 200'000, 16, p, c);
    add_elemsize_bulk_cases<payload<128>>(cs, kCap, 200'000, 16, p, c);
    run_cases("elemsize_bulk: batch=16 吞吐 vs 元素大小", cs, warmup, rounds);
}

void run_bulk_dim(int p, int c, int warmup, int rounds) {
    std::vector<bench_case> cs;
    const std::size_t n = 1'000'000;
    const std::size_t batches[] = {1, 2, 4, 8, 16, 32, 64, 128, 256, 512};
    for (std::size_t b : batches) {
        const std::string x = std::to_string(b);
        add_bulk_case<u64, lib_spsc<u64>>(cs, "bulk", "spsc", x, kCap, n, b, p, c);
        add_bulk_case<u64, lib_spsc_elem<u64>>(cs, "bulk", "spsc_elem", x, kCap, n, b, p, c);
        add_bulk_case<u64, lib_rigtorp<u64>>(cs, "bulk", "rigtorp", x, kCap, n, b, p, c);
        add_bulk_case<u64, lib_moodycamel<u64>>(cs, "bulk", "moodycamel", x, kCap, n, b, p, c);
        add_bulk_case<u64, lib_lfqueue<u64>>(cs, "bulk", "LFQueue", x, kCap, n, b, p, c);
        add_bulk_case<u64, lib_lfqueue_batch<u64>>(cs, "bulk", "LFQueue_batch", x, kCap, n, b, p, c);
    }
    run_cases("bulk: 批量大小扫描 (u64, cap=1024)", cs, warmup, rounds);
}

void run_capacity_dim(int p, int c, int warmup, int rounds) {
    std::vector<bench_case> cs;
    const std::size_t n = 500'000;
    const std::size_t caps[] = {2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 4096, 16384, 65536};
    for (std::size_t cap : caps) {
        const std::string x = std::to_string(cap);
        add_tp_case<u64, lib_spsc<u64>>(cs, "capacity", "spsc", x, cap, n, p, c);
        add_tp_case<u64, lib_rigtorp<u64>>(cs, "capacity", "rigtorp", x, cap, n, p, c);
        add_tp_case<u64, lib_moodycamel<u64>>(cs, "capacity", "moodycamel", x, cap, n, p, c);
        add_tp_case<u64, lib_lfqueue<u64>>(cs, "capacity", "LFQueue", x, cap, n, p, c);
    }
    run_cases("capacity: 容量宽扫描 (u64)", cs, warmup, rounds);
}

void run_latency_dim(int p, int c, int warmup, int rounds) {
    std::vector<bench_case> cs;
    const std::size_t n = 200'000;
    const std::size_t cap = 16;
    const std::string x = "cap16";
    add_rtt_all<lib_spsc<u64>>(cs, "latency", "spsc", x, cap, n, p, c, false);
    add_rtt_all<lib_rigtorp<u64>>(cs, "latency", "rigtorp", x, cap, n, p, c, false);
    add_rtt_all<lib_moodycamel<u64>>(cs, "latency", "moodycamel", x, cap, n, p, c, false);
    add_rtt_all<lib_lfqueue<u64>>(cs, "latency", "LFQueue", x, cap, n, p, c, false);
    run_cases("latency: 往返延迟分位数 (diff physical cores)", cs, warmup, rounds);
}

void run_affinity_dim(int warmup, int rounds) {
    struct topo {
        const char* name;
        int a;
        int b;
        bool yield;
        std::size_t n;
    };
    std::vector<topo> topos;
    topos.push_back(topo{"diff_physical", g_prod_core, g_cons_core, false, 100'000});
    if (g_has_smt) {
        topos.push_back(topo{"smt_siblings", g_smt_a, g_smt_b, false, 100'000});
    }
    // 同逻辑核：两个线程共用一个 CPU。若用 YieldProcessor 忙等，Windows 会让一个线程
    // 吃满 10-15ms 调度量子后才轮到另一个，往返延迟会被量子放大成毫秒级；这里改用
    // SwitchToThread 让出 CPU，测得的是「同核协作式切换」的成本，而非调度量子。
    topos.push_back(topo{"same_logical", g_prod_core, g_prod_core, true, 20'000});
    topos.push_back(topo{"no_affinity", -1, -1, false, 50'000});

    std::vector<bench_case> cs;
    for (const auto& t : topos) {
        const std::string x = t.name;
        add_rtt_all<lib_spsc<u64>>(cs, "affinity", "spsc", x, 16, t.n, t.a, t.b, t.yield);
        add_rtt_all<lib_rigtorp<u64>>(cs, "affinity", "rigtorp", x, 16, t.n, t.a, t.b, t.yield);
        add_rtt_all<lib_moodycamel<u64>>(cs, "affinity", "moodycamel", x, 16, t.n, t.a, t.b, t.yield);
        add_rtt_all<lib_lfqueue<u64>>(cs, "affinity", "LFQueue", x, 16, t.n, t.a, t.b, t.yield);
    }
    run_cases("affinity: 跨核拓扑下的往返延迟", cs, warmup, rounds);
}

void run_mismatch_dim(int p, int c, int warmup, int rounds) {
    const u64 delays[] = {0, 200, 1000, 5000, 20000};
    constexpr double window_s = 0.06;

    {
        std::vector<bench_case> cs;
        for (u64 d : delays) {
            const std::string x = std::to_string(d);
            add_mismatch_case<u64, lib_spsc<u64>>(cs, "mismatch_pfast", "spsc", x, kCap, window_s, d,
                                                 slow_side::consumer, p, c);
            add_mismatch_case<u64, lib_rigtorp<u64>>(cs, "mismatch_pfast", "rigtorp", x, kCap,
                                                     window_s, d, slow_side::consumer, p, c);
            add_mismatch_case<u64, lib_moodycamel<u64>>(cs, "mismatch_pfast", "moodycamel", x, kCap,
                                                        window_s, d, slow_side::consumer, p, c);
            add_mismatch_case<u64, lib_lfqueue<u64>>(cs, "mismatch_pfast", "LFQueue", x, kCap,
                                                     window_s, d, slow_side::consumer, p, c);
        }
        run_cases("mismatch_pfast: 生产者快 / 消费者慢（x = 消费者每轮延迟周期）", cs, warmup, rounds);
    }

    {
        std::vector<bench_case> cs;
        for (u64 d : delays) {
            const std::string x = std::to_string(d);
            add_mismatch_case<u64, lib_spsc<u64>>(cs, "mismatch_cfast", "spsc", x, kCap, window_s, d,
                                                 slow_side::producer, p, c);
            add_mismatch_case<u64, lib_rigtorp<u64>>(cs, "mismatch_cfast", "rigtorp", x, kCap,
                                                     window_s, d, slow_side::producer, p, c);
            add_mismatch_case<u64, lib_moodycamel<u64>>(cs, "mismatch_cfast", "moodycamel", x, kCap,
                                                        window_s, d, slow_side::producer, p, c);
            add_mismatch_case<u64, lib_lfqueue<u64>>(cs, "mismatch_cfast", "LFQueue", x, kCap,
                                                     window_s, d, slow_side::producer, p, c);
        }
        run_cases("mismatch_cfast: 消费者快 / 生产者慢（x = 生产者每轮延迟周期）", cs, warmup, rounds);
    }
}

void run_stability_dim(int p, int c, int warmup, int rounds) {
    std::vector<bench_case> cs;
    constexpr int windows = 16;
    const std::size_t window_n = 200'000;
    add_stability_case<u64, lib_spsc<u64>>(cs, "stability", "spsc", "continuous", kCap, window_n,
                                           windows, true, p, c);
    add_stability_case<u64, lib_rigtorp<u64>>(cs, "stability", "rigtorp", "continuous", kCap,
                                              window_n, windows, true, p, c);
    add_stability_case<u64, lib_moodycamel<u64>>(cs, "stability", "moodycamel", "continuous", kCap,
                                                 window_n, windows, true, p, c);
    add_stability_case<u64, lib_lfqueue<u64>>(cs, "stability", "LFQueue", "continuous", kCap,
                                              window_n, windows, true, p, c);
    add_stability_case<u64, lib_spsc<u64>>(cs, "stability", "spsc", "recreated", kCap, window_n,
                                           windows, false, p, c);
    add_stability_case<u64, lib_rigtorp<u64>>(cs, "stability", "rigtorp", "recreated", kCap,
                                              window_n, windows, false, p, c);
    add_stability_case<u64, lib_moodycamel<u64>>(cs, "stability", "moodycamel", "recreated", kCap,
                                                 window_n, windows, false, p, c);
    add_stability_case<u64, lib_lfqueue<u64>>(cs, "stability", "LFQueue", "recreated", kCap,
                                              window_n, windows, false, p, c);
    run_cases("stability: 连续 16 窗口 vs 每窗口重建队列", cs, warmup, rounds);
}

void print_environment(FILE* out) {
    std::fprintf(out, "# SPSC extra-dimension benchmark\n");
    std::fprintf(out, "# cores: main=%d prod=%d cons=%d smt_pair=%d/%d has_smt=%d\n",
                 g_main_core, g_prod_core, g_cons_core, g_smt_a, g_smt_b, g_has_smt ? 1 : 0);
    std::fprintf(out, "# tsc_hz=%.0f rdtsc_pair_overhead=%llu cycles (%.2f ns) cycle_rate=%.0f\n",
                 g_tsc_hz, static_cast<unsigned long long>(g_rdtsc_overhead),
                 static_cast<double>(g_rdtsc_overhead) * 1e9 / g_tsc_hz, g_cycle_rate);
    std::fflush(out);
}

} // namespace

int main(int argc, char** argv) {
    SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS);
    int warmup = 2;
    int rounds = 5;
    std::string out_dir = "bench";
    std::vector<std::string> wanted;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--rounds" && i + 1 < argc) {
            rounds = std::atoi(argv[++i]);
        } else if (a == "--warmup" && i + 1 < argc) {
            warmup = std::atoi(argv[++i]);
        } else if (a == "--out" && i + 1 < argc) {
            out_dir = argv[++i];
        } else {
            wanted.push_back(a);
        }
    }

    init_cores();
    pin_this_thread(g_main_core);
    g_tsc_hz = calibrate_tsc();
    g_rdtsc_overhead = rdtsc_overhead();
    g_cycle_rate = calibrate_cycle_rate();

    const std::string agg_path = out_dir + "/results_dimensions.csv";
    const std::string raw_path = out_dir + "/results_dimensions_raw.csv";
    FILE* agg = std::fopen(agg_path.c_str(), "w");
    FILE* raw = std::fopen(raw_path.c_str(), "w");
    if (agg == nullptr || raw == nullptr) {
        std::fprintf(stderr, "无法写入输出目录: %s\n", out_dir.c_str());
        return 1;
    }
    g_rows.raw = raw;
    std::fprintf(raw, "dim,lib,x,metric,round,value\n");

    print_environment(stdout);
    print_environment(agg);
    std::printf("  warmup=%d rounds=%d out=%s\n", warmup, rounds, out_dir.c_str());
    std::fflush(stdout);

    auto want = [&](const char* name) {
        if (wanted.empty()) {
            return true;
        }
        for (const auto& w : wanted) {
            if (w == name) {
                return true;
            }
        }
        return false;
    };

    const int p = g_prod_core;
    const int c = g_cons_core;

    if (want("elemsize")) {
        run_elemsize_dim(p, c, warmup, rounds);
    }
    if (want("elemsize_bulk")) {
        run_elemsize_bulk_dim(p, c, warmup, rounds);
    }
    if (want("bulk")) {
        run_bulk_dim(p, c, warmup, rounds);
    }
    if (want("capacity")) {
        run_capacity_dim(p, c, warmup, rounds);
    }
    if (want("mismatch") || want("mismatch_pfast") || want("mismatch_cfast")) {
        run_mismatch_dim(p, c, warmup, rounds);
    }
    if (want("latency")) {
        run_latency_dim(p, c, warmup, rounds);
    }
    if (want("affinity")) {
        run_affinity_dim(warmup, rounds);
    }
    if (want("stability")) {
        run_stability_dim(p, c, warmup, rounds);
    }

    write_aggregate(agg);
    dump_summary(stdout);
    std::fclose(agg);
    std::fclose(raw);
    std::printf("\n结果已写入 %s 与 %s\n", agg_path.c_str(), raw_path.c_str());
    return 0;
}
