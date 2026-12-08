// P3309R3（C++26 constexpr 原子）探测：标准库到底实现了没有。
// 用法（容器里带 libc++ 的 clang）：
//   clang++-20 -std=c++26 -stdlib=libc++ -O2 tools/probe_constexpr_atomics.cpp -o /tmp/p3309 && /tmp/p3309
// 编译期断言只在宏真的 >= 202411L 时启用；否则只打印能力矩阵，永远退出 0。
#include <atomic>
#include <cstdio>
#include <optional>

#ifdef __cpp_lib_constexpr_atomics
inline constexpr long cxx_constexpr_atomics = __cpp_lib_constexpr_atomics;
#else
inline constexpr long cxx_constexpr_atomics = 0;
#endif

#ifdef __cpp_lib_atomic_wait
inline constexpr long cxx_atomic_wait = __cpp_lib_atomic_wait;
#else
inline constexpr long cxx_atomic_wait = 0;
#endif

#ifdef __cpp_lib_atomic_ref
inline constexpr long cxx_atomic_ref = __cpp_lib_atomic_ref;
#else
inline constexpr long cxx_atomic_ref = 0;
#endif

#if defined(__cpp_lib_constexpr_atomics) && __cpp_lib_constexpr_atomics >= 202411L
namespace {
constexpr int constexpr_atomic_round_trip() {
    std::atomic<int> counter{0};
    counter.store(1, std::memory_order_relaxed);
    counter.fetch_add(2, std::memory_order_relaxed);
    const int observed = counter.load(std::memory_order_relaxed);
    counter.store(observed * 2, std::memory_order_relaxed);
    return counter.load(std::memory_order_relaxed);
}
static_assert(constexpr_atomic_round_trip() == 6, "P3309 常量求值的原子语义不对");

constexpr int constexpr_atomic_cas() {
    std::atomic<int> flag{0};
    int expected = 0;
    const bool ok = flag.compare_exchange_strong(expected, 7, std::memory_order_relaxed);
    return ok ? flag.load(std::memory_order_relaxed) : -1;
}
static_assert(constexpr_atomic_cas() == 7, "P3309 常量求值的 CAS 语义不对");
} // namespace
#endif

int main() {
    std::printf("__cplusplus                    = %ld\n", static_cast<long>(__cplusplus));
    std::printf("__cpp_lib_constexpr_atomics    = %ld\n", cxx_constexpr_atomics);
    std::printf("__cpp_lib_atomic_wait          = %ld\n", cxx_atomic_wait);
    std::printf("__cpp_lib_atomic_ref           = %ld\n", cxx_atomic_ref);
    std::printf("P3309 usable in constant expr  = %s\n",
                cxx_constexpr_atomics >= 202411L ? "yes (static_assert 已通过)" : "no");
    return 0;
}