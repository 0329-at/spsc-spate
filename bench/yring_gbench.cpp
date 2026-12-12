// bench/yring_gbench.cpp
//
// spsc::yring 的多角度 Google Benchmark 交叉对比。对手：
//   * rigtorp/SPSCQueue           （逐元素即时发布，无 bulk API）
//   * moodycamel/ReaderWriterQueue（逐元素即时发布，无 bulk API）
//   * LFQueue SPSCQueue            （逐元素即时发布，无 bulk API）
//   * LFQueue SPSCQueueBatch       （真批量 API：enqueue_batch/dequeue_batch）
//
// == 七个角度（每个一个 BENCHMARK 组） ==
//   Bulk/       批量大小扫描 batch in {1..512}，cap=4096，u64
//   Elems/      元素大小 u8/u64/32B/64B/128B，batch in {64,256}
//   Cap/        容量扫描 16..16384，batch=64，u64
//   ZC/         零拷贝 reserve/commit/peek/advance vs write/read（T=u64/B64/B128）
//   Rtt/        单元素 ping-pong 往返延迟（ns/RTT）
//   Mismatch/   生产快消费慢（消费端插入可控忙等周期），看背压与吞吐塌陷
//   Stability/  同一配置重复多轮，看窗口间与运行间的方差
//
// == 方法学 / 公平性 ==
// * 两端线程在 BENCHMARK 体内创建一次，跨所有 iteration 复用；每 iteration 是一次
//   「窗口」（固定 kWindowElems 个元素的完整传输），窗口边界由 release/acquire 的
//   gen 计数器握手，不算线程创建开销。窗口时长用 steady_clock 在主线程测量，
//   通过 state.SetIterationTime() 交给 gbench（UseManualTime），因此 Time 列 =
//   单窗口耗时，items_per_second 由元素数算出。
// * rigtorp / moodycamel / LFQueue(SPSCQueue) 没有 bulk API：push_bulk/pop_bulk 用
//   逐元素循环**模拟**批量（名称后缀 -emu 标注）。LFQueue 的 SPSCQueueBatch 用它的
//   真批量接口，publish_batch 取 min(batch, capacity)，即「每个批量发布一次」，与
//   yring 的「每批 flush 一次」同频，避免把发布策略差异误读成批量能力差异。
// * yring 适配层严格走 flush/prefetch/release：
//       push_bulk -> write + flush         pop_bulk -> prefetch + read + release
//   单元素 push1 -> push + flush           pop1 -> prefetch + pop + release
//   零拷贝    -> reserve/commit/flush      peek/advance/release
//   不做「自适应攒批」，因为那会把库内部的额外策略当成基线（见报告里的说明）。
// * 生产端每批都重新填充 staging 缓冲区（src[i] = make_value(sent+i)），零拷贝路径
//   则原地填充环形缓冲区：两条路径都付一次「产生 batch 个元素」的写成本，零拷贝
//   省掉的只是那次 memcpy，比较的是纯拷贝开销。
// * 消费端在两条路径上做的「消费工作量」是对称的：每成功取到一批，只读该批的首尾
//   两个元素累加（防止整段搬运被优化掉）。这样拷贝路径与零拷贝路径的差额只剩
//   memcpy 本身，正是要测的量；如果让消费端读遍每个元素，两条路径都要加同样的
//   循环，净差额不变但绝对值都会被抬高。
// * yring 在 batch=1 时是「逐元素发布」（每次 push 都要一次 release store，每次
//   pop 都要一次 acquire load），这是它设计上明确不推荐的用法；本套件如实呈现，
//   因为这是「批量收益」这条曲线的左端点。
// * 亲和性：主线程、生产线程、消费线程绑到三个不同物理核（超线程对只取一个逻辑 CPU）。
// * 正确性：每个 BENCHMARK 先跑一次 4096 元素的校验窗口（逐批校验首元素），
//   结果放进 verify_errors 计数器；校验逻辑在热路径上只是一个可预测的分支。

#include <spsc/yring.hpp>

#include <rigtorp/SPSCQueue.h>
#include <readerwriterqueue.h>
#include <ring.hpp>   // LFQueue-master/include/ring.hpp

#include <benchmark/benchmark.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef _WIN32
#    include <windows.h>
#    include <intrin.h>
#endif

namespace {

using u64 = std::uint64_t;
using clock_type = std::chrono::steady_clock;

// ------------------------------------------------------------- 环境 -------

int g_main_core = 0;
int g_prod_core = 1;
int g_cons_core = 2;
std::once_flag g_init_once;

inline void cpu_pause() noexcept {
#ifdef _WIN32
    YieldProcessor();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

void pin_thread(int core) {
#ifdef _WIN32
    if (core < 0) {
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        const DWORD_PTR all =
            si.dwNumberOfProcessors >= 64
                ? ~static_cast<DWORD_PTR>(0)
                : (static_cast<DWORD_PTR>(1) << si.dwNumberOfProcessors) - 1;
        SetThreadAffinityMask(GetCurrentThread(), all);
        return;
    }
    if (core >= 64) return;
    SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(1) << core);
#else
    (void)core;
#endif
}

#ifdef _WIN32
struct core_info {
    DWORD_PTR mask;
    BYTE efficiency;
};

std::vector<int> mask_bits(DWORD_PTR mask) {
    std::vector<int> bits;
    for (int bit = 0; bit < 64; ++bit) {
        if (mask & (static_cast<DWORD_PTR>(1) << bit)) bits.push_back(bit);
    }
    return bits;
}

int first_bit(DWORD_PTR mask) {
    for (int bit = 0; bit < 64; ++bit) {
        if (mask & (static_cast<DWORD_PTR>(1) << bit)) return bit;
    }
    return 0;
}

// 与 bench/compare_matrix.cpp、bench/compare_dimensions.cpp 相同的选核策略：
// 优先最高能效等级（混合架构的 P 核），主线程用第一个核，两个工作线程用另外两个核。
void init_cores() {
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (len == 0) return;
    std::vector<unsigned char> raw(len);
    auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(raw.data());
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore, info, &len)) return;

    std::vector<core_info> cores;
    for (DWORD off = 0; off < len;) {
        auto* p = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(raw.data() + off);
        if (p->Relationship == RelationProcessorCore) {
            cores.push_back({p->Processor.GroupMask[0].Mask, p->Processor.EfficiencyClass});
        }
        off += p->Size;
    }
    if (cores.empty()) return;

    BYTE best = 0;
    for (const auto& c : cores) best = c.efficiency > best ? c.efficiency : best;
    std::vector<core_info> chosen;
    for (const auto& c : cores) {
        if (c.efficiency == best) chosen.push_back(c);
    }
    if (chosen.size() < 2) chosen = cores;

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
}
#endif

// 每元素忙等 cycles 个参考周期（用于速率失配）。
inline void spin_cycles(u64 cycles) noexcept {
    if (cycles == 0) return;
#ifdef _WIN32
    const u64 t0 = __rdtsc();
    while (__rdtsc() - t0 < cycles) cpu_pause();
#else
    const auto t0 = clock_type::now();
    while (std::chrono::duration<double, std::nano>(clock_type::now() - t0).count() <
           static_cast<double>(cycles)) {
        cpu_pause();
    }
#endif
}

void init_env_once() {
    std::call_once(g_init_once, [] {
#ifdef _WIN32
        SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS);
        init_cores();
#endif
        pin_thread(g_main_core);
        std::fprintf(stderr,
                     "[yring_gbench] logical_cpus=%u main_core=%d prod_core=%d cons_core=%d\n",
                     std::thread::hardware_concurrency(), g_main_core, g_prod_core,
                     g_cons_core);
        std::fflush(stderr);
    });
}

// ------------------------------------------------- 元素类型与取值 --------

template <std::size_t N>
struct payload {
    static_assert(N % 8 == 0, "payload 大小必须是 8 的倍数");
    u64 v[N / 8];
};

using B32 = payload<32>;
using B64 = payload<64>;
using B128 = payload<128>;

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

template <class T>
u64 field0(const T& v) noexcept {
    if constexpr (std::is_integral_v<T>) {
        return static_cast<u64>(v);
    } else {
        return v.v[0];
    }
}

// --------------------------------------------------------- 适配层 --------
//
// 统一接口：A(cap, batch) 构造，push_bulk/pop_bulk 返回实际处理数量，
// push1/pop1 是单元素版本（延迟维度用）。
// native_bulk = false 表示该库没有批量 API，bulk 是逐元素循环模拟出来的。

// yring：每批一次 flush（发布）/ 一次 prefetch+release（归还）。
template <class T>
struct ad_yring {
    static constexpr bool native_bulk = true;
    static constexpr bool true_batch = true;
    spsc::yring<T> q;

    ad_yring(std::size_t cap, std::size_t /*batch*/) : q(cap) {}

    bool push1(const T& v) {
        // 单元素往返必须立即发布，否则对端永远看不到；失败时不要发空 flush——
        // 那是一次多余的 release store，会把消费者正在轮询的 tail_ 行拽走
        // （其他库的 try_push 失败路径都只做一次 load，这里必须对齐）。
        if (!q.push(v)) return false;
        q.flush();
        return true;
    }
    bool pop1(T& v) {
        if (q.prefetch() == 0) return false;
        if (!q.pop(v)) return false;
        q.release();
        return true;
    }
    // 每批：write + flush（一次 release store）。元素全被拒时不再补一次空 flush。
    std::size_t push_bulk(const T* src, std::size_t n) {
        const std::size_t got = q.write(src, n);
        if (got != 0) q.flush();
        return got;
    }
    // 每批：prefetch（一次 acquire load）+ read + release（一次 release store）。
    std::size_t pop_bulk(T* dst, std::size_t n) {
        q.prefetch();
        const std::size_t got = q.read(dst, n);
        if (got != 0) q.release();
        return got;
    }
    void finish() {}
};

// rigtorp/SPSCQueue：没有 bulk API，逐元素循环模拟。
template <class T>
struct ad_rigtorp {
    static constexpr bool native_bulk = false;
    static constexpr bool true_batch = false;
    rigtorp::SPSCQueue<T> q;

    ad_rigtorp(std::size_t cap, std::size_t /*batch*/) : q(cap) {}

    bool push1(const T& v) { return q.try_push(v); }
    bool pop1(T& v) { return q.try_pop(v); }
    std::size_t push_bulk(const T* src, std::size_t n) {
        std::size_t k = 0;
        while (k < n && q.try_push(src[k])) ++k;
        return k;
    }
    std::size_t pop_bulk(T* dst, std::size_t n) {
        std::size_t k = 0;
        while (k < n && q.try_pop(dst[k])) ++k;
        return k;
    }
    void finish() {}
};

// moodycamel/ReaderWriterQueue：没有 bulk API，逐元素循环模拟。
template <class T>
struct ad_moodycamel {
    static constexpr bool native_bulk = false;
    static constexpr bool true_batch = false;
    moodycamel::ReaderWriterQueue<T> q;

    ad_moodycamel(std::size_t cap, std::size_t /*batch*/) : q(cap) {}

    bool push1(const T& v) { return q.try_enqueue(v); }
    bool pop1(T& v) { return q.try_dequeue(v); }
    std::size_t push_bulk(const T* src, std::size_t n) {
        std::size_t k = 0;
        while (k < n && q.try_enqueue(src[k])) ++k;
        return k;
    }
    std::size_t pop_bulk(T* dst, std::size_t n) {
        std::size_t k = 0;
        while (k < n && q.try_dequeue(dst[k])) ++k;
        return k;
    }
    void finish() {}
};

// LFQueue 的逐元素队列：没有 bulk API，逐元素循环模拟。
template <class T>
struct ad_lfqueue {
    static constexpr bool native_bulk = false;
    static constexpr bool true_batch = false;
    lockfree::SPSCQueue<T> q;

    ad_lfqueue(std::size_t cap, std::size_t /*batch*/) : q(cap) {}

    bool push1(const T& v) { return q.enqueue(v); }
    bool pop1(T& v) { return q.dequeue(v); }
    std::size_t push_bulk(const T* src, std::size_t n) {
        std::size_t k = 0;
        while (k < n && q.enqueue(src[k])) ++k;
        return k;
    }
    std::size_t pop_bulk(T* dst, std::size_t n) {
        std::size_t k = 0;
        while (k < n && q.dequeue(dst[k])) ++k;
        return k;
    }
    void finish() {}
};

// LFQueue 的真批量队列。publish_batch 取 min(batch, cap)：
//  * 取 batch  -> 每个批量发布一次，与 yring 的每批 flush 同频（公平对照）；
//  * 必须 <= cap，否则生产者攒不满发布阈值，消费者永远看不到数据（死锁）。
template <class T>
struct ad_lfqueue_batch {
    static constexpr bool native_bulk = true;
    static constexpr bool true_batch = true;
    lockfree::SPSCQueueBatch<T> q;

    ad_lfqueue_batch(std::size_t cap, std::size_t batch)
        : q(cap, static_cast<std::uint32_t>(
                 std::max<std::size_t>(1, std::min<std::size_t>(batch, cap)))) {}

    bool push1(const T& v) {
        const std::size_t got = q.enqueue_batch(&v, 1);
        if (got == 0) return false;
        q.flush();
        return true;
    }
    bool pop1(T& v) { return q.dequeue_batch(&v, 1) != 0; }
    std::size_t push_bulk(const T* src, std::size_t n) { return q.enqueue_batch(src, n); }
    std::size_t pop_bulk(T* dst, std::size_t n) { return q.dequeue_batch(dst, n); }
    void finish() { q.flush(); }
};

// -------------------------------------------------- 双线程窗口执行器 -----

struct Win {
    std::size_t n = 0;      // 本窗口要传输的元素数（RTT 维度是往返次数）
    std::size_t batch = 1;  // 批量大小
    u64 burn = 0;           // 消费者每元素额外忙等周期（速率失配）
    bool verify = false;    // 是否逐批校验首元素
};

// 两端线程各创建一次，跨窗口复用。gen 是窗口编号：主线程 +1 并 release 发布，
// 两个 worker 各自 acquire 后跑自己的那一半，完成后 release 报告 done。
template <class P, class C>
class StrPair {
public:
    StrPair(P& p, C& c) : prod_(p), cons_(c) {
        tp_ = std::thread([this] { worker(true); });
        tc_ = std::thread([this] { worker(false); });
    }

    StrPair(const StrPair&) = delete;
    StrPair& operator=(const StrPair&) = delete;

    ~StrPair() {
        quit_.store(true, std::memory_order_release);
        if (tp_.joinable()) tp_.join();
        if (tc_.joinable()) tc_.join();
    }

    // 返回本窗口墙钟秒数（含两端握手，占比 < 0.1%）。
    double window(const Win& w) {
        win_ = w;
        const u64 g = gen_.load(std::memory_order_relaxed) + 1;
        const auto t0 = clock_type::now();
        gen_.store(g, std::memory_order_release);
        while (pdone_.load(std::memory_order_acquire) != g ||
               cdone_.load(std::memory_order_acquire) != g) {
            cpu_pause();
        }
        const auto t1 = clock_type::now();
        return std::chrono::duration<double>(t1 - t0).count();
    }

private:
    void worker(bool is_prod) {
        pin_thread(is_prod ? g_prod_core : g_cons_core);
        u64 seen = 0;
        for (;;) {
            while (gen_.load(std::memory_order_acquire) == seen) {
                if (quit_.load(std::memory_order_relaxed)) return;
                cpu_pause();
            }
            if (quit_.load(std::memory_order_acquire)) return;
            ++seen;
            const Win w = win_;   // 与 gen 的 release/acquire 配对，读到的是本窗口参数
            if (is_prod) {
                prod_.run(w);
                pdone_.store(seen, std::memory_order_release);
            } else {
                cons_.run(w);
                cdone_.store(seen, std::memory_order_release);
            }
        }
    }

    P& prod_;
    C& cons_;
    std::atomic<u64> gen_{0};
    std::atomic<u64> pdone_{0};
    std::atomic<u64> cdone_{0};
    std::atomic<bool> quit_{false};
    Win win_{};
    std::thread tp_;
    std::thread tc_;
};

// ---------------------------------------------------- 吞吐型内核 --------

// 生产端：每批先把 batch 个元素填进 staging，再 push_bulk；部分接受就接着推。
template <class T, class A>
struct ThroughputProd {
    A& q;
    std::vector<T> src;
    u64 fails = 0;

    ThroughputProd(A& qq, std::size_t batch) : q(qq), src(batch) {}

    void run(const Win& w) {
        const std::size_t batch = w.batch;
        std::size_t sent = 0;
        while (sent < w.n) {
            const std::size_t k = std::min(batch, w.n - sent);
            for (std::size_t i = 0; i < k; ++i) src[i] = make_value<T>(u64(sent + i));
            std::size_t off = 0;
            while (off < k) {
                const std::size_t got = q.push_bulk(src.data() + off, k - off);
                if (got == 0) {
                    ++fails;   // 背压：环满
                    cpu_pause();
                } else {
                    off += got;
                }
            }
            sent += k;
        }
        q.finish();
    }
};

// 消费端：每批 pop_bulk 到 dst（零拷贝维度不用它）。
template <class T, class A>
struct ThroughputCons {
    A& q;
    std::vector<T> dst;
    u64 fails = 0;
    u64 bad = 0;
    u64 sink = 0;

    ThroughputCons(A& qq, std::size_t batch) : q(qq), dst(batch) {}

    void run(const Win& w) {
        const std::size_t batch = w.batch;
        std::size_t recv = 0;
        while (recv < w.n) {
            const std::size_t k = std::min(batch, w.n - recv);
            std::size_t off = 0;
            while (off < k) {
                const std::size_t got = q.pop_bulk(dst.data() + off, k - off);
                if (got == 0) {
                    ++fails;   // 空转：环空
                    cpu_pause();
                } else {
                    if (w.verify && !check_value<T>(dst[off], u64(recv + off))) bad = 1;
                    // 让编译期无法把这次读抹掉：每批两次读，成本可忽略。
                    sink += field0(dst[off]) + field0(dst[off + got - 1]);
                    off += got;
                }
            }
            if (w.burn) spin_cycles(w.burn * u64(k));   // 消费端人为变慢
            recv += k;
        }
    }
};

// yring 零拷贝生产端：reserve / 原地填充 / commit / flush。
template <class T>
struct ZcProd {
    spsc::yring<T>& q;
    u64 fails = 0;

    explicit ZcProd(spsc::yring<T>& qq) : q(qq) {}

    void run(const Win& w) {
        std::size_t sent = 0;
        while (sent < w.n) {
            const std::size_t want = std::min(w.batch, w.n - sent);
            std::size_t got = 0;
            T* p = q.reserve(want, got);
            if (got == 0) {
                ++fails;
                cpu_pause();
                continue;
            }
            for (std::size_t i = 0; i < got; ++i) p[i] = make_value<T>(u64(sent + i));
            q.commit(got);
            q.flush();
            sent += got;
        }
    }
};

// yring 零拷贝消费端：peek / 原地消费 / advance / release。
template <class T>
struct ZcCons {
    spsc::yring<T>& q;
    u64 fails = 0;
    u64 bad = 0;
    u64 sink = 0;

    explicit ZcCons(spsc::yring<T>& qq) : q(qq) {}

    void run(const Win& w) {
        std::size_t recv = 0;
        while (recv < w.n) {
            std::size_t got = 0;
            const T* p = q.peek(got);
            if (got == 0) {
                ++fails;
                cpu_pause();
                continue;
            }
            if (got > w.batch) got = w.batch;   // 与拷贝路径的批量口径一致
            if (w.verify && !check_value<T>(p[0], u64(recv))) bad = 1;
            sink += field0(p[0]) + field0(p[got - 1]);
            q.advance(got);
            q.release();
            recv += got;
        }
    }
};

// 单元素 ping-pong：生产端发出 seq，消费端原样回显。
template <class T, class A>
struct RttProd {
    A& up;
    A& down;
    u64 bad = 0;
    u64 fails = 0;

    RttProd(A& u, A& d) : up(u), down(d) {}

    void run(const Win& w) {
        for (std::size_t r = 0; r < w.n; ++r) {
            T v = make_value<T>(u64(r));
            while (!up.push1(v)) {
                ++fails;
                cpu_pause();
            }
            T e;
            while (!down.pop1(e)) {
                ++fails;
                cpu_pause();
            }
            if (!check_value<T>(e, u64(r))) ++bad;
        }
    }
};

template <class T, class A>
struct RttCons {
    A& up;
    A& down;
    u64 fails = 0;
    u64 bad = 0;

    RttCons(A& u, A& d) : up(u), down(d) {}

    void run(const Win& w) {
        for (std::size_t r = 0; r < w.n; ++r) {
            T v;
            while (!up.pop1(v)) {
                ++fails;
                cpu_pause();
            }
            if (!check_value<T>(v, u64(r))) ++bad;
            T e = make_value<T>(u64(r));
            while (!down.push1(e)) {
                ++fails;
                cpu_pause();
            }
        }
    }
};

// ------------------------------------------------------- 驱动与计数器 ----

constexpr std::size_t kWindowElems = 1u << 16;   // 每个窗口 65536 个元素
constexpr std::size_t kVerifyElems = 1u << 12;   // 校验预跑 4096 个元素
constexpr std::size_t kBulkCap = 4096;
constexpr double kMinT = 0.15;                   // 每个 benchmark 至少 0.15s
constexpr std::size_t kRttRounds = 1000;         // 延迟窗口的往返次数

template <class P, class C, class T>
void drive_throughput(benchmark::State& st, P& prod, C& cons, std::size_t batch, u64 burn,
                      std::vector<double>* wins) {
    StrPair<P, C> sp(prod, cons);

    // 校验预跑（不计入统计）：确认适配层搬的数据没错。
    sp.window(Win{kVerifyElems, batch, 0, true});
    const u64 bad = cons.bad;
    prod.fails = 0;
    cons.fails = 0;
    cons.bad = 0;

    double secs = 0.0;
    std::int64_t elems = 0;
    for (auto _ : st) {
        const double s = sp.window(Win{kWindowElems, batch, burn, false});
        st.SetIterationTime(s);
        secs += s;
        elems += static_cast<std::int64_t>(kWindowElems);
        if (wins != nullptr) wins->push_back(s);
    }
    st.SetItemsProcessed(elems);
    if (secs > 0.0 && elems > 0) {
        st.counters["ns_per_elem"] = benchmark::Counter(secs * 1e9 / double(elems));
        st.counters["Mops"] = benchmark::Counter(double(elems) / secs / 1e6);
        st.counters["GB_per_s"] = benchmark::Counter(
            double(elems) * static_cast<double>(sizeof(T)) / secs / 1e9);
    }
    st.counters["prod_full"] = benchmark::Counter(double(prod.fails));
    st.counters["cons_empty"] = benchmark::Counter(double(cons.fails));
    st.counters["verify_errors"] = benchmark::Counter(double(bad));
}

// ------------------------------------------------------------ 各组 -----

// 1) 批量扫描（cap=4096，u64）
template <class T, class A>
static void bm_bulk(benchmark::State& st) {
    init_env_once();
    const std::size_t batch = static_cast<std::size_t>(st.range(0));
    A q(kBulkCap, batch);
    ThroughputProd<T, A> prod(q, batch);
    ThroughputCons<T, A> cons(q, batch);
    drive_throughput<ThroughputProd<T, A>, ThroughputCons<T, A>, T>(st, prod, cons, batch, 0,
                                                                     nullptr);
}

// 3) 容量扫描（batch=64，u64）
template <class T, class A>
static void bm_capacity(benchmark::State& st) {
    init_env_once();
    const std::size_t cap = static_cast<std::size_t>(st.range(0));
    const std::size_t batch = 64;
    A q(cap, batch);
    ThroughputProd<T, A> prod(q, batch);
    ThroughputCons<T, A> cons(q, batch);
    drive_throughput<ThroughputProd<T, A>, ThroughputCons<T, A>, T>(st, prod, cons, batch, 0,
                                                                     nullptr);
}

// 4a) 零拷贝（yring 独有的 reserve/commit/peek/advance 路径）
template <class T>
static void bm_zc_yring(benchmark::State& st) {
    init_env_once();
    const std::size_t batch = static_cast<std::size_t>(st.range(0));
    spsc::yring<T> q(kBulkCap);
    ZcProd<T> prod(q);
    ZcCons<T> cons(q);
    drive_throughput<ZcProd<T>, ZcCons<T>, T>(st, prod, cons, batch, 0, nullptr);
}

// 5) 单元素 ping-pong 往返延迟
template <class T, class A>
static void bm_rtt(benchmark::State& st) {
    init_env_once();
    A up(kBulkCap, 1);
    A down(kBulkCap, 1);
    RttProd<T, A> prod(up, down);
    RttCons<T, A> cons(up, down);
    StrPair<RttProd<T, A>, RttCons<T, A>> sp(prod, cons);

    sp.window(Win{64, 1, 0, false});   // 预热
    const u64 bad = prod.bad + cons.bad;

    double secs = 0.0;
    std::int64_t total = 0;
    for (auto _ : st) {
        const double s = sp.window(Win{kRttRounds, 1, 0, false});
        st.SetIterationTime(s);
        secs += s;
        total += static_cast<std::int64_t>(kRttRounds);
    }
    st.SetItemsProcessed(total);
    if (secs > 0.0 && total > 0) {
        st.counters["ns_per_rtt"] = benchmark::Counter(secs * 1e9 / double(total));
        st.counters["Mrtt_per_s"] = benchmark::Counter(double(total) / secs / 1e6);
    }
    st.counters["verify_errors"] = benchmark::Counter(double(bad));
    // 往返场景两端都在空转等对端，这里统计的是「轮询空转次数」（不是环满次数）。
    st.counters["poll_spins"] = benchmark::Counter(double(prod.fails + cons.fails));
}

// 6) 生产/消费速率失配（消费端每元素忙等 burn 个参考周期）
template <class T, class A>
static void bm_mismatch(benchmark::State& st) {
    init_env_once();
    const u64 burn = static_cast<u64>(st.range(0));
    const std::size_t batch = 64;
    A q(kBulkCap, batch);
    ThroughputProd<T, A> prod(q, batch);
    ThroughputCons<T, A> cons(q, batch);
    drive_throughput<ThroughputProd<T, A>, ThroughputCons<T, A>, T>(st, prod, cons, batch,
                                                                     burn, nullptr);
}

// 7) 稳定性：同一配置重复多窗口，报窗口间的离散度（gbench 的 ->Repetitions
//    另外给出运行间方差）。
template <class T, class A>
static void bm_stability(benchmark::State& st) {
    init_env_once();
    const std::size_t batch = 64;
    A q(kBulkCap, batch);
    ThroughputProd<T, A> prod(q, batch);
    ThroughputCons<T, A> cons(q, batch);
    std::vector<double> wins;
    wins.reserve(512);
    drive_throughput<ThroughputProd<T, A>, ThroughputCons<T, A>, T>(st, prod, cons, batch, 0,
                                                                     &wins);
    if (wins.size() >= 2) {
        double mean = 0.0;
        for (double x : wins) mean += x;
        mean /= static_cast<double>(wins.size());
        double acc = 0.0;
        for (double x : wins) acc += (x - mean) * (x - mean);
        const double sd = std::sqrt(acc / static_cast<double>(wins.size() - 1));
        const double mn = *std::min_element(wins.begin(), wins.end());
        const double mx = *std::max_element(wins.begin(), wins.end());
        st.counters["win_cv_pct"] = benchmark::Counter(mean > 0.0 ? 100.0 * sd / mean : 0.0);
        st.counters["win_min_us"] = benchmark::Counter(mn * 1e6);
        st.counters["win_max_us"] = benchmark::Counter(mx * 1e6);
        st.counters["win_max_min"] = benchmark::Counter(mn > 0.0 ? mx / mn : 0.0);
        st.counters["win_samples"] = benchmark::Counter(double(wins.size()));
    }
}

// ------------------------------------------------------- 注册 --------

// 注意：BENCHMARK/BENCHMARK_TEMPLATE 展开后是一个「带初始化器的静态变量声明」
// （static Benchmark const* const n = (RegisterBenchmarkInternal(...))），
// 所以只能用 ->Arg(...) 这类链式调用往后接，不能把它当宏参数用括号包起来。
#define GB_BULK(TYPE, LIBTAG, ADT)                                             \
    BENCHMARK_TEMPLATE(bm_bulk, TYPE, ADT)                                     \
        ->Name("Bulk/" LIBTAG)                                                 \
        ->ArgName("batch")                                                     \
        ->Arg(1)                                                               \
        ->Arg(2)                                                               \
        ->Arg(4)                                                               \
        ->Arg(8)                                                               \
        ->Arg(16)                                                              \
        ->Arg(32)                                                              \
        ->Arg(64)                                                              \
        ->Arg(128)                                                             \
        ->Arg(256)                                                             \
        ->Arg(512)                                                             \
        ->UseManualTime()                                                      \
        ->Unit(benchmark::kMicrosecond)                                        \
        ->MinTime(kMinT)

#define GB_ELEM(TYPE, TAG, LIBTAG, ADT)                                        \
    BENCHMARK_TEMPLATE(bm_bulk, TYPE, ADT)                                     \
        ->Name("Elems/" LIBTAG "/" TAG)                                        \
        ->ArgName("batch")                                                     \
        ->Arg(64)                                                              \
        ->Arg(256)                                                             \
        ->UseManualTime()                                                      \
        ->Unit(benchmark::kMicrosecond)                                        \
        ->MinTime(kMinT)

#define GB_CAP(LIBTAG, ADT)                                                    \
    BENCHMARK_TEMPLATE(bm_capacity, u64, ADT)                                  \
        ->Name("Cap/" LIBTAG)                                                  \
        ->ArgName("cap")                                                       \
        ->Arg(16)                                                              \
        ->Arg(64)                                                              \
        ->Arg(256)                                                             \
        ->Arg(1024)                                                            \
        ->Arg(4096)                                                            \
        ->Arg(16384)                                                           \
        ->UseManualTime()                                                      \
        ->Unit(benchmark::kMicrosecond)                                        \
        ->MinTime(kMinT)

#define GB_ZC_COPY(TYPE, TAG, LIBTAG, ADT)                                     \
    BENCHMARK_TEMPLATE(bm_bulk, TYPE, ADT)                                     \
        ->Name("ZC/" LIBTAG "/" TAG)                                           \
        ->ArgName("batch")                                                     \
        ->Arg(64)                                                              \
        ->Arg(256)                                                             \
        ->UseManualTime()                                                      \
        ->Unit(benchmark::kMicrosecond)                                        \
        ->MinTime(kMinT)

#define GB_ZC_YRING(TYPE, TAG)                                                 \
    BENCHMARK_TEMPLATE(bm_zc_yring, TYPE)                                      \
        ->Name("ZC/yring-zerocopy/" TAG)                                       \
        ->ArgName("batch")                                                     \
        ->Arg(64)                                                              \
        ->Arg(256)                                                             \
        ->UseManualTime()                                                      \
        ->Unit(benchmark::kMicrosecond)                                        \
        ->MinTime(kMinT)

// ===== 1) 批量扫描：cap=4096，u64，batch 1..512 =====
GB_BULK(u64, "yring", ad_yring<u64>);
GB_BULK(u64, "LFQueue_batch", ad_lfqueue_batch<u64>);
GB_BULK(u64, "LFQueue-emu", ad_lfqueue<u64>);
GB_BULK(u64, "rigtorp-emu", ad_rigtorp<u64>);
GB_BULK(u64, "moodycamel-emu", ad_moodycamel<u64>);

// ===== 2) 元素大小：u8/u64/32B/64B/128B，batch 64/256 =====
GB_ELEM(std::uint8_t, "u8", "yring", ad_yring<std::uint8_t>);
GB_ELEM(std::uint8_t, "u8", "LFQueue_batch", ad_lfqueue_batch<std::uint8_t>);
GB_ELEM(std::uint8_t, "u8", "LFQueue-emu", ad_lfqueue<std::uint8_t>);
GB_ELEM(std::uint8_t, "u8", "rigtorp-emu", ad_rigtorp<std::uint8_t>);
GB_ELEM(std::uint8_t, "u8", "moodycamel-emu", ad_moodycamel<std::uint8_t>);

GB_ELEM(u64, "u64", "yring", ad_yring<u64>);
GB_ELEM(u64, "u64", "LFQueue_batch", ad_lfqueue_batch<u64>);
GB_ELEM(u64, "u64", "LFQueue-emu", ad_lfqueue<u64>);
GB_ELEM(u64, "u64", "rigtorp-emu", ad_rigtorp<u64>);
GB_ELEM(u64, "u64", "moodycamel-emu", ad_moodycamel<u64>);

GB_ELEM(B32, "B32", "yring", ad_yring<B32>);
GB_ELEM(B32, "B32", "LFQueue_batch", ad_lfqueue_batch<B32>);
GB_ELEM(B32, "B32", "LFQueue-emu", ad_lfqueue<B32>);
GB_ELEM(B32, "B32", "rigtorp-emu", ad_rigtorp<B32>);
GB_ELEM(B32, "B32", "moodycamel-emu", ad_moodycamel<B32>);

GB_ELEM(B64, "B64", "yring", ad_yring<B64>);
GB_ELEM(B64, "B64", "LFQueue_batch", ad_lfqueue_batch<B64>);
GB_ELEM(B64, "B64", "LFQueue-emu", ad_lfqueue<B64>);
GB_ELEM(B64, "B64", "rigtorp-emu", ad_rigtorp<B64>);
GB_ELEM(B64, "B64", "moodycamel-emu", ad_moodycamel<B64>);

GB_ELEM(B128, "B128", "yring", ad_yring<B128>);
GB_ELEM(B128, "B128", "LFQueue_batch", ad_lfqueue_batch<B128>);
GB_ELEM(B128, "B128", "LFQueue-emu", ad_lfqueue<B128>);
GB_ELEM(B128, "B128", "rigtorp-emu", ad_rigtorp<B128>);
GB_ELEM(B128, "B128", "moodycamel-emu", ad_moodycamel<B128>);

// ===== 3) 容量扫描：batch=64，u64 =====
GB_CAP("yring", ad_yring<u64>);
GB_CAP("LFQueue_batch", ad_lfqueue_batch<u64>);
GB_CAP("LFQueue-emu", ad_lfqueue<u64>);
GB_CAP("rigtorp-emu", ad_rigtorp<u64>);
GB_CAP("moodycamel-emu", ad_moodycamel<u64>);

// ===== 4) 零拷贝 vs 拷贝：T=u64/64B/128B，batch 64/256 =====
GB_ZC_YRING(u64, "u64");
GB_ZC_COPY(u64, "u64", "yring-copy", ad_yring<u64>);
GB_ZC_COPY(u64, "u64", "LFQueue_batch", ad_lfqueue_batch<u64>);
GB_ZC_COPY(u64, "u64", "rigtorp-emu", ad_rigtorp<u64>);
GB_ZC_COPY(u64, "u64", "moodycamel-emu", ad_moodycamel<u64>);

GB_ZC_YRING(B64, "B64");
GB_ZC_COPY(B64, "B64", "yring-copy", ad_yring<B64>);
GB_ZC_COPY(B64, "B64", "LFQueue_batch", ad_lfqueue_batch<B64>);
GB_ZC_COPY(B64, "B64", "rigtorp-emu", ad_rigtorp<B64>);
GB_ZC_COPY(B64, "B64", "moodycamel-emu", ad_moodycamel<B64>);

GB_ZC_YRING(B128, "B128");
GB_ZC_COPY(B128, "B128", "yring-copy", ad_yring<B128>);
GB_ZC_COPY(B128, "B128", "LFQueue_batch", ad_lfqueue_batch<B128>);
GB_ZC_COPY(B128, "B128", "rigtorp-emu", ad_rigtorp<B128>);
GB_ZC_COPY(B128, "B128", "moodycamel-emu", ad_moodycamel<B128>);

// ===== 5) 单元素 ping-pong 往返延迟（u64，cap=4096） =====
#define GB_RTT(LIBTAG, ADT)                                                    \
    BENCHMARK_TEMPLATE(bm_rtt, u64, ADT)                                       \
        ->Name("Rtt/" LIBTAG)                                                  \
        ->UseManualTime()                                                      \
        ->Unit(benchmark::kMicrosecond)                                        \
        ->MinTime(kMinT)

GB_RTT("yring", ad_yring<u64>);
GB_RTT("LFQueue_batch", ad_lfqueue_batch<u64>);
GB_RTT("LFQueue-emu", ad_lfqueue<u64>);
GB_RTT("rigtorp-emu", ad_rigtorp<u64>);
GB_RTT("moodycamel-emu", ad_moodycamel<u64>);

// ===== 6) 生产快 / 消费慢：消费端每元素忙等 0/40/160 参考周期 =====
#define GB_MISMATCH(LIBTAG, ADT)                                               \
    BENCHMARK_TEMPLATE(bm_mismatch, u64, ADT)                                  \
        ->Name("Mismatch/" LIBTAG)                                             \
        ->ArgName("cons_burn_cycles")                                          \
        ->Arg(0)                                                               \
        ->Arg(40)                                                              \
        ->Arg(160)                                                             \
        ->UseManualTime()                                                      \
        ->Unit(benchmark::kMicrosecond)                                        \
        ->MinTime(kMinT)

GB_MISMATCH("yring", ad_yring<u64>);
GB_MISMATCH("LFQueue_batch", ad_lfqueue_batch<u64>);
GB_MISMATCH("LFQueue-emu", ad_lfqueue<u64>);
GB_MISMATCH("rigtorp-emu", ad_rigtorp<u64>);
GB_MISMATCH("moodycamel-emu", ad_moodycamel<u64>);

// ===== 7) 稳定性：同一配置连续多窗口，另外用 Repetitions 看运行间方差 =====
#define GB_STAB(LIBTAG, ADT)                                                   \
    BENCHMARK_TEMPLATE(bm_stability, u64, ADT)                                 \
        ->Name("Stability/" LIBTAG)                                            \
        ->UseManualTime()                                                      \
        ->Unit(benchmark::kMicrosecond)                                        \
        ->MinTime(0.1)                                                         \
        ->Repetitions(5)                                                       \
        ->ReportAggregatesOnly(true)

GB_STAB("yring", ad_yring<u64>);
GB_STAB("LFQueue_batch", ad_lfqueue_batch<u64>);
GB_STAB("LFQueue-emu", ad_lfqueue<u64>);
GB_STAB("rigtorp-emu", ad_rigtorp<u64>);
GB_STAB("moodycamel-emu", ad_moodycamel<u64>);

}  // namespace

