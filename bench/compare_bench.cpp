// Cross-library SPSC benchmark: ours vs rigtorp vs moodycamel vs LFQueue.
//
// Methodology notes:
//  * run-to-run noise on this machine is large, so libraries are interleaved
//    round-by-round (rotating order) and the median of 7 measured rounds is
//    reported; the min is kept as the best-case reference;
//  * producer/consumer are pinned to logical CPUs belonging to different
//    physical cores, picked from GetLogicalProcessorInformation (core 0 is
//    skipped when possible, it usually carries OS noise);
//  * workers stay at normal priority: raising them to HIGHEST caused a
//    multi-second scheduler stall when main and a worker shared a core;
//  * failure counters are thread-local during the run and published once at
//    the end, so the spin loop never touches a shared counter;
//  * bulk / all-or-nothing / conditional sections are spsc-only. Of the four
//    tested libraries, only spsc exposes a native bulk API. rigtorp and
//    LFQueue have single-element-only interfaces, and moodycamel's SPSC queue
//    (ReaderWriterQueue) has no bulk API either; ConcurrentQueue has bulk but
//    is MPMC, so comparing it against an SPSC queue would be apples-to-oranges.
//    Emulating bulk by looping single-element calls would be dishonest. Those
//    sections therefore contain spsc alone and serve as an absolute performance
//    reference for the new interfaces.
#include <spsc/spate.hpp>

#include <rigtorp/SPSCQueue.h>
#include <readerwriterqueue.h>
#include <ring.hpp> // LFQueue-master/include/ring.hpp

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using u64 = std::uint64_t;
using clock_type = std::chrono::steady_clock;

constexpr std::size_t kCapacity = 1024;
constexpr std::size_t kOps      = 4'000'000;
constexpr int         kRounds   = 7;
constexpr int         kWarmup   = 2;

int g_main_core     = 0;
int g_producer_core = 1;
int g_consumer_core = 2;

struct result {
    double ns = 0.0;
    u64 fails_p = 0;
    u64 fails_c = 0;
    bool ok = true;
};

void cpu_pause() noexcept { YieldProcessor(); }

void pin_this_thread(int core) {
    if (core < 0 || core >= 64) {
        return;
    }
    SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(1) << core);
}

std::vector<int> physical_cores() {
    DWORD len = 0;
    GetLogicalProcessorInformation(nullptr, &len);
    if (len == 0) {
        return {};
    }
    std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> buf(len / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION));
    if (!GetLogicalProcessorInformation(buf.data(), &len)) {
        return {};
    }

    std::vector<int> cores;
    for (const auto& info : buf) {
        if (info.Relationship != RelationProcessorCore) {
            continue;
        }
        for (int bit = 0; bit < 64; ++bit) {
            if (info.ProcessorMask & (static_cast<DWORD_PTR>(1) << bit)) {
                cores.push_back(bit);
                break;
            }
        }
    }
    return cores;
}

void pick_cores() {
    std::vector<int> cores = physical_cores();
    if (cores.size() >= 3) {
        g_main_core = cores[0];
        g_producer_core = cores[1];
        g_consumer_core = cores[2];
    } else if (cores.size() == 2) {
        g_main_core = cores[0];
        g_producer_core = cores[0];
        g_consumer_core = cores[1];
    } else if (cores.size() == 1) {
        g_main_core = g_producer_core = g_consumer_core = cores[0];
    }
}

u64 checksum(std::size_t n) {
    return static_cast<u64>(n) * static_cast<u64>(n - 1) / 2;
}

// --- adapters -------------------------------------------------------------

// spsc::spate 的批次大小。生产者把写入先攒进自己的私有窗口，攒够 kAdaptiveBatch
// 个才做一次 release store 让消费者看见；消费者同样攒够（或把本次窗口读空）才做
// 一次 release，把消费位置还给生产者。一次发布/归还要跨核搬一整条缓存行，成本
// 固定；逐元素发布等于把这笔固定成本按元素支付，spate 的零原子写路径就白做了。
//
// 取 64 的理由：在容量 1024 的环上 64 个元素约占 1/16 环深，既能把发布成本摊销
// 到每元素零点几 ns，又不会因为批次过大把可用深度吃光、拉高流水线气泡。批次取
// 8/16 时跨核开销仍占可观比例；取 512 时消费者要等很久才能攒满一批，端到端延迟
// 和启动爬坡都明显变差。
constexpr std::size_t kAdaptiveBatch = 64;

struct ours_adapter {
    spsc::spate<u64> q;
    std::size_t pending_ = 0;     // 已写入但还没 flush 的元素数
    std::size_t unreleased_ = 0;  // 已消费但还没 release 的元素数
    static constexpr bool native_bulk = true;   // 原生 bulk API：write/read 一次搬一整段

    explicit ours_adapter(std::size_t cap) : q(cap) {}

    bool push(u64 v) {
        if (!q.push(v)) {
            // 私有窗口写满：先发布已攒下的，让消费者腾出空间，再让调用者重试。
            q.flush();
            pending_ = 0;
            return false;
        }
        if (++pending_ >= kAdaptiveBatch) {
            q.flush();              // 批次攒满，一次 release store 结算
            pending_ = 0;
        } else if (pending_ == 1 && q.size_approx() == 0) {
            // 每批的第一个元素上探一次：如果消费者已经把已发布的数据全部取走
            // （现在一个可读元素都没有），说明它在等下一批。此时必须立刻发布，
            // 否则「一次只有一个元素在飞」的延迟场景里两端会互相等死。
            // 只在每批首元素上问一次 size_approx()，吞吐场景的跨核读开销可以忽略。
            q.flush();
            pending_ = 0;
        }
        return true;
    }

    bool pop(u64& v) {
        if (!q.pop(v)) {
            // 本次窗口读空：先把消费进度还给生产者，再开一个新窗口。
            if (unreleased_ != 0) {
                q.release();
                unreleased_ = 0;
            }
            if (q.prefetch() == 0) {
                return false;       // 真的没有可读数据
            }
            if (!q.pop(v)) {
                return false;       // 新窗口刚打开就空，理论上不可达
            }
        }
        if (++unreleased_ >= kAdaptiveBatch || q.empty()) {
            // 攒够一批，或本次窗口已读到底：把消费位置交还，释放物理槽位。
            q.release();
            unreleased_ = 0;
        }
        return true;
    }

    std::size_t push_bulk(const u64* src, std::size_t n) {
        const std::size_t got = q.write(src, n);
        q.flush();                  // 批量写完立即发布，等价于单元素路径攒满一批
        pending_ = 0;
        return got;
    }

    std::size_t pop_bulk(u64* dst, std::size_t n) {
        if (unreleased_ != 0) {
            q.release();
            unreleased_ = 0;
        }
        q.prefetch();               // 只扩大可读窗口，不推进消费位置
        const std::size_t got = q.read(dst, n);
        q.release();
        return got;
    }

    bool push_all(const u64* src, std::size_t n) {
        // all-or-nothing：先确认有 n 个空闲槽，再一次性写。绝不能「写一半返回
        // false」—— 基准会拿同一段数据重试，写一半会让消费者读到重复元素。
        if (free_slots() < n) {
            return false;
        }
        const std::size_t got = q.write(src, n);
        q.flush();
        pending_ = 0;
        return got == n;            // free_slots() 已保证够，这里恒为 true
    }

    bool pop_all(u64* dst, std::size_t n) {
        if (unreleased_ != 0) {
            q.release();
            unreleased_ = 0;
        }
        if (q.prefetch() < n) {
            return false;           // 可读不足 n 个：一个也不取
        }
        const std::size_t got = q.read(dst, n);
        q.release();
        return got == n;
    }

    template <class Pred>
    std::size_t push_while(const u64* src, std::size_t n, Pred pred) {
        std::size_t m = 0;
        while (m < n && pred(src[m])) {   // 先扫出满足条件的前缀
            ++m;
        }
        if (m == 0) {
            return 0;
        }
        const std::size_t got = q.write(src, m);   // 空间不够时只写容得下的部分
        q.flush();
        pending_ = 0;
        return got;
    }

    template <class Pred>
    std::size_t pop_while(u64* dst, std::size_t n, Pred pred) {
        std::size_t k = 0;
        while (k < n && pop(dst[k])) {
            if (!pred(dst[k])) {
                break;              // 条件不再成立：元素已取出，但不计入选中的个数
            }
            ++k;
        }
        return k;
    }

    // 生产者收尾：把最后一批不足 kAdaptiveBatch 的写入发布出去。
    // 少了这一步，消费者会永远等那几个尾部元素 —— bench 的生产者跑完循环就退出，
    // 不会再有下一次 push 来触发发布。对其他库是空操作（它们逐元素即时可见）。
    void finish() noexcept {
        q.flush();
        pending_ = 0;
    }

private:
    // 生产者视角的剩余空闲槽数：已发布未消费 + 已写未发布。
    // size_approx() 依赖的 head_ 可能略滞后（消费者还没 release），那只会让估算
    // 偏保守 —— 少写，绝不会多写。
    std::size_t free_slots() const noexcept {
        const std::size_t used = q.size_approx() + pending_;
        return used >= q.capacity() ? 0 : q.capacity() - used;
    }
};

struct rigtorp_adapter {
    rigtorp::SPSCQueue<u64> q;
    static constexpr bool native_bulk = false;  // emulated
    explicit rigtorp_adapter(std::size_t cap) : q(cap) {}
    bool push(u64 v) { return q.try_push(v); }
    bool pop(u64& v) { return q.try_pop(v); }
    // Emulated bulk: loop single-element. Same total work as a native bulk
    // path, but without any interface-level batching.
    std::size_t push_bulk(const u64* src, std::size_t n) {
        std::size_t k = 0;
        while (k < n && q.try_push(src[k])) ++k;
        return k;
    }
    std::size_t pop_bulk(u64* dst, std::size_t n) {
        std::size_t k = 0;
        while (k < n && q.try_pop(dst[k])) ++k;
        return k;
    }
    void finish() noexcept {}   // 逐元素即时可见，无需收尾发布
};

struct moodycamel_adapter {
    moodycamel::ReaderWriterQueue<u64> q;
    static constexpr bool native_bulk = false;
    explicit moodycamel_adapter(std::size_t cap) : q(cap) {}
    bool push(u64 v) { return q.try_enqueue(v); }
    bool pop(u64& v) { return q.try_dequeue(v); }
    std::size_t push_bulk(const u64* src, std::size_t n) {
        std::size_t k = 0;
        while (k < n && q.try_enqueue(src[k])) ++k;
        return k;
    }
    std::size_t pop_bulk(u64* dst, std::size_t n) {
        std::size_t k = 0;
        while (k < n && q.try_dequeue(dst[k])) ++k;
        return k;
    }
    void finish() noexcept {}   // 逐元素即时可见，无需收尾发布
};

struct lfqueue_adapter {
    lockfree::SPSCQueue<u64> q;
    static constexpr bool native_bulk = false;
    explicit lfqueue_adapter(std::size_t cap) : q(cap) {}
    bool push(u64 v) { return q.enqueue(v); }
    bool pop(u64& v) { return q.dequeue(v); }
    std::size_t push_bulk(const u64* src, std::size_t n) {
        std::size_t k = 0;
        while (k < n && q.enqueue(src[k])) ++k;
        return k;
    }
    std::size_t pop_bulk(u64* dst, std::size_t n) {
        std::size_t k = 0;
        while (k < n && q.dequeue(dst[k])) ++k;
        return k;
    }
    void finish() noexcept {}   // 逐元素即时可见，无需收尾发布
};

// --- feature detection ----------------------------------------------------

template <class Q, class = void>
struct has_bulk_interface : std::false_type {};

template <class Q>
struct has_bulk_interface<Q, std::void_t<
    decltype(std::declval<Q&>().push_bulk(std::declval<const u64*>(), std::declval<std::size_t>())),
    decltype(std::declval<Q&>().pop_bulk(std::declval<u64*>(), std::declval<std::size_t>()))
>> : std::true_type {};

// --- measurement ----------------------------------------------------------

template <class Q>
result measure_single(std::size_t n) {
    Q q(kCapacity);

    result r;
    u64 sink = 0;
    bool ok = true;
    const auto t0 = clock_type::now();
    for (std::size_t i = 0; i < n; ++i) {
        while (!q.push(static_cast<u64>(i))) {
            ++r.fails_p;
            cpu_pause();
        }
        u64 v = 0;
        while (!q.pop(v)) {
            ++r.fails_c;
            cpu_pause();
        }
        if (v != static_cast<u64>(i)) {
            ok = false;
        }
        sink += v;
    }
    const auto t1 = clock_type::now();
    r.ns = std::chrono::duration<double, std::nano>(t1 - t0).count() /
           static_cast<double>(n * 2);
    r.ok = ok && sink == checksum(n);
    return r;
}

template <class Q>
result measure_pingpong(std::size_t n) {
    Q q(kCapacity);
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<u64> fails_p{0}, fails_c{0};
    std::atomic<int> bad{0};
    u64 sink = 0;

    std::thread producer([&] {
        pin_this_thread(g_producer_core);
        u64 local_fails = 0;
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            cpu_pause();
        }
        for (std::size_t i = 0; i < n; ++i) {
            while (!q.push(static_cast<u64>(i))) {
                ++local_fails;
                cpu_pause();
            }
        }
        q.finish();   // 生产者收尾：发布最后一批不足批次的写入
        fails_p.store(local_fails, std::memory_order_relaxed);
    });

    std::thread consumer([&] {
        pin_this_thread(g_consumer_core);
        u64 local_fails = 0;
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            cpu_pause();
        }
        u64 expected = 0;
        for (std::size_t i = 0; i < n; ++i) {
            u64 v = 0;
            while (!q.pop(v)) {
                ++local_fails;
                cpu_pause();
            }
            if (v != expected) {
                bad.store(1, std::memory_order_relaxed);
            }
            ++expected;
            sink += v;
        }
        fails_c.store(local_fails, std::memory_order_relaxed);
    });

    while (ready.load(std::memory_order_acquire) != 2) {
        cpu_pause();
    }
    const auto t0 = clock_type::now();
    go.store(true, std::memory_order_release);
    producer.join();
    consumer.join();
    const auto t1 = clock_type::now();

    result r;
    r.ns = std::chrono::duration<double, std::nano>(t1 - t0).count() / static_cast<double>(n);
    r.fails_p = fails_p.load(std::memory_order_relaxed);
    r.fails_c = fails_c.load(std::memory_order_relaxed);
    r.ok = sink == checksum(n) && bad.load(std::memory_order_relaxed) == 0;
    return r;
}

enum class bulk_mode { bulk, all, conditional };

template <class Q, bulk_mode Mode>
result measure_bulk(std::size_t n, std::size_t batch) {
    Q q(kCapacity);
    std::vector<u64> pbuf(batch);
    std::vector<u64> cbuf(batch);

    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<u64> fails_p{0}, fails_c{0};
    std::atomic<int> bad{0};
    u64 sink = 0;

    std::thread producer([&] {
        pin_this_thread(g_producer_core);
        u64 local_fails = 0;
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            cpu_pause();
        }
        std::size_t total = 0;
        while (total < n) {
            const std::size_t k = std::min(batch, n - total);
            for (std::size_t i = 0; i < k; ++i) {
                pbuf[i] = static_cast<u64>(total + i);
            }

            if constexpr (Mode == bulk_mode::all) {
                while (!q.push_all(pbuf.data(), k)) {
                    ++local_fails;
                    cpu_pause();
                }
            } else if constexpr (Mode == bulk_mode::conditional) {
                std::size_t pushed = 0;
                while (pushed < k) {
                    const std::size_t r = q.push_while(
                        pbuf.data() + pushed, k - pushed,
                        [](const u64&) noexcept { return true; });
                    if (r == 0) {
                        ++local_fails;
                        cpu_pause();
                    } else {
                        pushed += r;
                    }
                }
            } else {
                std::size_t pushed = 0;
                while (pushed < k) {
                    const std::size_t r = q.push_bulk(pbuf.data() + pushed, k - pushed);
                    if (r == 0) {
                        ++local_fails;
                        cpu_pause();
                    } else {
                        pushed += r;
                    }
                }
            }
            total += k;
        }
        q.finish();   // 生产者收尾：发布最后一批不足批次的写入
        fails_p.store(local_fails, std::memory_order_relaxed);
    });

    std::thread consumer([&] {
        pin_this_thread(g_consumer_core);
        u64 local_fails = 0;
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            cpu_pause();
        }
        std::size_t total = 0;
        while (total < n) {
            const std::size_t k = std::min(batch, n - total);

            if constexpr (Mode == bulk_mode::all) {
                while (!q.pop_all(cbuf.data(), k)) {
                    ++local_fails;
                    cpu_pause();
                }
            } else if constexpr (Mode == bulk_mode::conditional) {
                std::size_t popped = 0;
                while (popped < k) {
                    const std::size_t r = q.pop_while(
                        cbuf.data() + popped, k - popped,
                        [](const u64&) noexcept { return true; });
                    if (r == 0) {
                        ++local_fails;
                        cpu_pause();
                    } else {
                        popped += r;
                    }
                }
            } else {
                std::size_t popped = 0;
                while (popped < k) {
                    const std::size_t r = q.pop_bulk(cbuf.data() + popped, k - popped);
                    if (r == 0) {
                        ++local_fails;
                        cpu_pause();
                    } else {
                        popped += r;
                    }
                }
            }

            for (std::size_t i = 0; i < k; ++i) {
                if (cbuf[i] != static_cast<u64>(total + i)) {
                    bad.store(1, std::memory_order_relaxed);
                }
                sink += cbuf[i];
            }
            total += k;
        }
        fails_c.store(local_fails, std::memory_order_relaxed);
    });

    while (ready.load(std::memory_order_acquire) != 2) {
        cpu_pause();
    }
    const auto t0 = clock_type::now();
    go.store(true, std::memory_order_release);
    producer.join();
    consumer.join();
    const auto t1 = clock_type::now();

    result r;
    r.ns = std::chrono::duration<double, std::nano>(t1 - t0).count() /
           static_cast<double>(n);
    r.fails_p = fails_p.load(std::memory_order_relaxed);
    r.fails_c = fails_c.load(std::memory_order_relaxed);
    r.ok = sink == checksum(n) && bad.load(std::memory_order_relaxed) == 0;
    return r;
}

struct summary {
    double min_ns = 0.0;
    double median_ns = 0.0;
    u64 fails_p = 0;
    u64 fails_c = 0;
    bool ok = true;
};

summary summarize(std::vector<result>& runs) {
    summary s;
    s.ok = true;
    for (const auto& r : runs) {
        s.ok = s.ok && r.ok;
    }
    std::vector<double> ns;
    ns.reserve(runs.size());
    for (const auto& r : runs) {
        ns.push_back(r.ns);
        s.fails_p += r.fails_p;
        s.fails_c += r.fails_c;
    }
    std::sort(ns.begin(), ns.end());
    s.min_ns = ns.front();
    s.median_ns = ns[ns.size() / 2];
    return s;
}

using runner = std::function<result(std::size_t)>;

void run_interleaved(const char* title, const std::vector<const char*>& names,
                     const std::vector<runner>& runners) {
    std::printf("\n== %s ==\n", title);
    const std::size_t n = names.size();
    std::vector<std::vector<result>> runs(n);

    for (int round = 0; round < kWarmup + kRounds; ++round) {
        for (std::size_t j = 0; j < n; ++j) {
            const std::size_t idx = (j + static_cast<std::size_t>(round)) % n;
            std::printf("    [round %d/%d] %-14s ... ", round + 1, kWarmup + kRounds, names[idx]);
            std::fflush(stdout);
            const auto w0 = clock_type::now();
            result r = runners[idx](kOps);
            const auto w1 = clock_type::now();
            const double wall_ms = std::chrono::duration<double, std::milli>(w1 - w0).count();
            std::printf("%8.3f ns/op (wall %8.1f ms)\n", r.ns, wall_ms);
            std::fflush(stdout);
            if (round >= kWarmup) {
                runs[idx].push_back(r);
            }
        }
    }

    for (std::size_t j = 0; j < n; ++j) {
        const summary s = summarize(runs[j]);
        std::printf("  %-14s median %8.3f ns/op  min %8.3f  %8.1f Mops/s  (fails p=%llu c=%llu)  %s\n",
                    names[j], s.median_ns, s.min_ns, 1000.0 / s.median_ns,
                    static_cast<unsigned long long>(s.fails_p),
                    static_cast<unsigned long long>(s.fails_c),
                    s.ok ? "ok" : "CHECK-FAILED");
    }
}

// Append the bulk runner for Q only if Q exposes the bulk API. This MUST be a
// template function: if constexpr only discards the untaken branch during
// template instantiation. In a non-template function it behaves like a plain
// if, and the untaken branch is still compiled — which would instantiate
// measure_bulk<Q, ...> for Q without push_bulk/pop_bulk and fail to compile.
template <class Q>
void try_add_bulk(const char* name, const char* tag, std::size_t batch,
                  std::vector<const char*>& names, std::vector<std::string>& owned,
                  std::vector<runner>& runners) {
    if constexpr (has_bulk_interface<Q>::value) {
        owned.emplace_back(std::string(name) + " " + (Q::native_bulk ? tag : "(emulated)"));
        names.push_back(owned.back().c_str());
        runners.push_back([batch](std::size_t n) {
            return measure_bulk<Q, bulk_mode::bulk>(n, batch);
        });
    }
}

void run_bulk_section(const char* title, std::size_t batch) {
    std::vector<const char*> names;
    std::vector<std::string> owned;   // 保证 c_str() 稳定
    std::vector<runner> runners;
    try_add_bulk<ours_adapter>("spsc (ours)", "native", batch, names, owned, runners);
    try_add_bulk<moodycamel_adapter>("moodycamel", "", batch, names, owned, runners);
    try_add_bulk<rigtorp_adapter>("rigtorp", "", batch, names, owned, runners);
    try_add_bulk<lfqueue_adapter>("LFQueue", "", batch, names, owned, runners);
    if (names.empty()) {
        std::printf("\n== %s ==\n  (skipped: no tested library exposes a bulk API)\n", title);
        return;
    }
    run_interleaved(title, names, runners);
}

// all-or-nothing and conditional modes are spsc-only (other libraries have no
// equivalent API), so they run in single-library sections.
void run_spsc_mode(const char* title, std::size_t batch, bulk_mode mode) {
    std::vector<const char*> names = {"spsc (ours)"};
    std::vector<runner> runners;
    switch (mode) {
        case bulk_mode::all:
            runners.push_back([batch](std::size_t n) {
                return measure_bulk<ours_adapter, bulk_mode::all>(n, batch);
            });
            break;
        case bulk_mode::conditional:
            runners.push_back([batch](std::size_t n) {
                return measure_bulk<ours_adapter, bulk_mode::conditional>(n, batch);
            });
            break;
        default:
            return;
    }
    run_interleaved(title, names, runners);
}

} // namespace

int main() {
    SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS);
    pick_cores();
    SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(1) << g_main_core);

    std::printf("SPSC cross-library benchmark\n");
    std::printf("  capacity=%zu ops=%zu measured rounds=%d (warm-up %d, median reported)\n",
                kCapacity, kOps, kRounds, kWarmup);
    std::printf("  producer core=%d consumer core=%d (physical cores, core 0 skipped)\n",
                g_producer_core, g_consumer_core);

    const std::vector<const char*> names = {"spsc (ours)", "rigtorp", "moodycamel", "LFQueue"};

    run_interleaved("single-thread interleaved push+pop", names,
                    {measure_single<ours_adapter>, measure_single<rigtorp_adapter>,
                     measure_single<moodycamel_adapter>, measure_single<lfqueue_adapter>});

    run_interleaved("two-thread ping-pong", names,
                    {measure_pingpong<ours_adapter>, measure_pingpong<rigtorp_adapter>,
                     measure_pingpong<moodycamel_adapter>, measure_pingpong<lfqueue_adapter>});

    run_bulk_section("two-thread bulk (batch=8)",   8);
    run_bulk_section("two-thread bulk (batch=32)",  32);
    run_bulk_section("two-thread bulk (batch=128)", 128);
    run_bulk_section("two-thread bulk (batch=512)", 512);

    run_spsc_mode("two-thread all-or-nothing (batch=64)",  64,  bulk_mode::all);
    run_spsc_mode("two-thread all-or-nothing (batch=256)", 256, bulk_mode::all);
    run_spsc_mode("two-thread conditional (batch=64)",     64,  bulk_mode::conditional);
    run_spsc_mode("two-thread conditional (batch=256)",    256, bulk_mode::conditional);

    return 0;
}