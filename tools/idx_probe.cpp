// 索引寻址方案的微基准：容量不是 2 的幂时，怎么把单调游标映射到槽位下标？
//   1. mask   : pos & (cap-1)          —— 要求容量是 2 的幂，1 条 AND
//   2. mod_cst: pos % Cap              —— Cap 是编译期常量，编译器换成"乘倒数 + 移位"
//   3. mod_rt : pos % cap              —— cap 运行期得知，真除法（~20-40 周期）
//   4. cmov   : phys += n; if (phys>=cap) phys-=cap;  —— 每条私有物理游标，加/比较/条件减
// 模式：先写 buf[idx] 再读 buf[idx]，游标单调递增 —— 与热路径的形状一致。
#include <cstdint>
#include <cstdio>
#include <chrono>

#if defined(_MSC_VER)
#    include <intrin.h>
#else
#    include <x86intrin.h>
#endif

namespace {

constexpr std::size_t kCapPow2 = 1024;
constexpr std::size_t kCapOdd  = 1000;
constexpr std::size_t kIters    = 200'000'000;

volatile std::uint64_t buf[kCapPow2 + 8];

// 同一口径：每次都做一次 store + 一次 load，游标单调前进。
__attribute__((noinline)) std::uint64_t run_mask(std::size_t n) {
    std::uint64_t pos = 0, sink = 0;
    constexpr std::uint64_t mask = kCapPow2 - 1;
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t idx = static_cast<std::size_t>(pos) & mask;
        buf[idx] = pos;
        sink += buf[idx] ^ pos;
        ++pos;
    }
    return sink;
}

__attribute__((noinline)) std::uint64_t run_mod_const(std::size_t n) {
    std::uint64_t pos = 0, sink = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t idx = static_cast<std::size_t>(pos % kCapOdd);
        buf[idx] = pos;
        sink += buf[idx] ^ pos;
        ++pos;
    }
    return sink;
}

__attribute__((noinline)) std::uint64_t run_mod_rt(std::size_t n, std::size_t cap) {
    std::uint64_t pos = 0, sink = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t idx = static_cast<std::size_t>(pos % static_cast<std::uint64_t>(cap));
        buf[idx] = pos;
        sink += buf[idx] ^ pos;
        ++pos;
    }
    return sink;
}

__attribute__((noinline)) std::uint64_t run_cmov(std::size_t n, std::size_t cap) {
    std::uint64_t pos = 0, sink = 0;
    std::size_t   phys = 0;
    for (std::size_t i = 0; i < n; ++i) {
        buf[phys] = pos;
        sink += buf[phys] ^ pos;
        ++pos;
        if (++phys == cap) {
            phys = 0;
        }
    }
    return sink;
}

// 与库里的 detail::advance_phys 完全同形：phys += n; if (phys >= cap) phys -= cap;
// 差别在于"比较 >= 再减"可以被编译成一条 cmp + 一条 cmov，不产生分支。
__attribute__((noinline)) std::uint64_t run_phys_sub(std::size_t n, std::size_t cap) {
    std::uint64_t pos = 0, sink = 0;
    std::size_t   phys = 0;
    for (std::size_t i = 0; i < n; ++i) {
        buf[phys] = pos;
        sink += buf[phys] ^ pos;
        ++pos;
        phys += 1;
        if (phys >= cap) {
            phys -= cap;
        }
    }
    return sink;
}

std::uint64_t now() { _mm_lfence(); return __rdtsc(); }

template <class F>
double measure(const char* name, F&& f) {
    // 预热
    (void)f();
    const std::uint64_t t0 = now();
    const std::uint64_t s  = f();
    const std::uint64_t t1 = now();
    const double        cyc = static_cast<double>(t1 - t0) / static_cast<double>(kIters);
    std::printf("%-22s %8.2f cycles/iter   sink=%zu\n", name, cyc, static_cast<std::size_t>(s));
    return cyc;
}

} // namespace

int main() {
    std::printf("iters=%zu  cap_pow2=%zu  cap_odd=%zu\n", kIters, kCapPow2, kCapOdd);
    const double a = measure("mask (pow2)", [] { return run_mask(kIters); });
    const double b = measure("mod constexpr 1000", [] { return run_mod_const(kIters); });
    const double c = measure("mod runtime 1000", [] { return run_mod_rt(kIters, kCapOdd); });
    const double d = measure("branch phys (exact)", [] { return run_cmov(kIters, kCapOdd); });
    const double e = measure("sub phys (exact)", [] { return run_phys_sub(kIters, kCapOdd); });
    const double f = measure("sub phys (pow2)", [] { return run_phys_sub(kIters, kCapPow2); });
    std::printf("\n相对 mask：mod_const %.2fx, mod_rt %.2fx, branch %.2fx, sub_exact %.2fx, sub_pow2 %.2fx\n", b / a, c / a, d / a, e / a, f / a);
    return 0;
}
