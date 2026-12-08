# C++26 的并发设施与本库：哪些能用、我们怎么用

> **当前口径（2026-12）**：项目基线已降到 **C++23**（`DESIGN.md` §34.8）。本文保留为"C++26 设施探测记录"：
> 接口仍按 P3309/P2643 的形状写，标准库一旦实现就自动启用，没有就退回 C++20/23 的等价实现。

本文只谈**并发相关**的 C++26 设施 —— 契约（contracts）、`optional<T&>` 之类与一个无锁 SPSC
环形缓冲区无关的东西不在这里讨论。所有"能不能用"的结论都是在本机工具链上**实跑**出来的，
不是看标准文本推断的；复现命令在最后一节。

## 0. 结论先行

| 设施 | 标准提案 | 对本库的价值 | 本工具链实测（libstdc++ 16.2 / libc++ 20 / libc++ 21） | 本库的做法 |
|---|---|---|---|---|
| `constexpr` 原子操作 | P3309R3 | 接口可在编译期求值 | **三家都没有**（`__cpp_lib_constexpr_atomics` 三家均为 0） | 接口已全部标 `FRB_CONSTEXPR`，标准库跟上即可用 |
| 可失败 / 定时原子等待 | **P2643R2** | `wait_pop_for` 能真进内核睡到超时 | **都没有**（`__cpp_lib_atomic_wait = 201907L`，`try_wait`/`wait_for` 不存在） | 用 concept 探测，有就切过去，没有就走 C++20 基线 |
| `fetch_max` / `fetch_min` | P0493R5 | 无（本库没有用武之地的共享计数器） | 有 | 不使用 |
| `hazard_pointer` / `rcu` | C++26 | 无（回收策略与本库的单生产者单消费者模型无关） | 头文件不存在 | 不使用 |
| `atomic_ref` 更新 | P2835R7 / P3323R1 | 无（本库直接持有 `std::atomic<uint64_t>`） | libstdc++ 16.2：`202603L`；libc++ 20/21：`201806L` | 不使用 |

一句话：**C++26 对无锁 SPSC 环真正有用的只有两项 —— 常量求值（P3309）和带超时的等待（P2643）。
两项在 libstdc++ 16.2、libc++ 20、libc++ 21 里都还没有，所以代码按"C++26 的接口形状 + C++20 的实现"写。**

## 1. P3309：`constexpr` 原子操作

**标准要求**：让 `std::atomic` 的 `load`/`store`/`fetch_*`/`compare_exchange` 等可以在常量求值中使用。
**本工具链实测**：

```cpp
constexpr std::atomic<unsigned> a{0};
a.store(1);                        // error: '<lambda()>' called in a constant expression
static_assert(a.load() == 1);      // 同上
```

`__cpp_lib_constexpr_atomics` 在三家实现上都是 0 —— libstdc++ 16.2、libc++ 20、libc++ 21（容器
`clang++-21 -std=c++26 -stdlib=libc++` 实测）。这不是"编译器太旧"：P3309 的 libc++ 实现 PR
（[#118382](https://github.com/llvm/llvm-project/pull/118382)）至今仍停在评审，社区总结也是
"Neither GCC 16 nor libc++ 21 ships it"。

实测矩阵（`tools/probe_constexpr_atomics.cpp`，三家分别编译运行）：

| 实现 | `__cplusplus` | `__cpp_lib_constexpr_atomics` | 探针里的两个 `static_assert` |
|---|---|---|---|
| MinGW GCC 16.2 / libstdc++ 16.2 | `202400` | 0 | 不启用 |
| clang 20 + libc++ 20 | `202400` | 0 | 不启用 |
| clang 21 + libc++ 21 | `202400` | 0 | 不启用 |

**本库怎么用**：整套接口（生产者、消费者、句柄、`split()`）都标了 `FRB_CONSTEXPR`。
在 C++23 起（P2448 放宽了"函数体里调用非 `constexpr` 函数"的诊断要求）这样标注是**合法的**，
只是标准库实现前**不能真的常量求值**。一旦 P3309 落地，`static_assert` 里就能构造环、推送、
断言 `size()`，不需要改任何调用代码。

能力查询：`frb::detail::has_constexpr_atomics`（由 `FRB_HAS_CONSTEXPR_ATOMICS` 宏决定）。

## 2. P2643：可失败 / 定时原子等待（最重要的一项）

**标准要求**：给 `atomic` / `atomic_ref` / `atomic_flag` 增加三个成员（2024-01 版本）：

```cpp
std::optional<T> try_wait(T old, std::memory_order = std::memory_order::seq_cst);
std::optional<T> wait_for(T old, std::chrono::duration auto rel, std::memory_order = ...);
std::optional<T> wait_until(T old, std::chrono::time_point auto abs, std::memory_order = ...);
```

语义：如果值已经不等于 `old`，立即返回当前值；否则睡到"值变化 / 超时"。返回 `optional`
表示"醒来时看到的值"，空表示超时。它把 C++20 的"只能无限等"补成了"可以等到某个时刻"。

**本工具链实测**：

```cpp
std::atomic<int> flag{0};
flag.try_wait(0);                  // error: has no member named 'try_wait'
flag.wait_for(0, 2ms);             // error: has no member named 'wait_for'
```

`__cpp_lib_atomic_wait` 仍是 `201907L`（C++20 基线）。`bits/atomic_base.h` 里也没有这三个成员。
补充：库里有 `bits/atomic_timed_wait.h` 与内部 `__atomic_wait_address_until`，但那是
`semaphore`/`latch` 用的实现细节，**没有暴露到 `atomic`**，不能依赖。

**本库怎么用**：`spsc_ring::wait_pop_for` 的超时等待走 `detail::wait_for_change`：

```cpp
template <class Atomic>
concept has_fallible_timed_wait = requires(Atomic& a, typename Atomic::value_type old,
                                           std::chrono::nanoseconds d) {
    a.try_wait(old);
    a.wait_for(old, d);
    a.load(std::memory_order_relaxed);
};

template <class Atomic>
bool wait_for_change(Atomic& flag, typename Atomic::value_type old, std::chrono::nanoseconds timeout) noexcept {
    if constexpr (has_fallible_timed_wait<Atomic>) {
        return flag.wait_for(old, timeout).has_value();   // C++26：内核定时等待
    } else {
        /* C++20 基线：自旋 + 每 64 次 yield，到点返回 false */
    }
}
```

用 `requires` 而不是宏版本号，是因为"宏说有、成员没实现"的半成品标准库存在过；
探测成员是否存在是唯一可靠的判断。这两条路径都在测试里跑过：

* 真实路径（本工具链）：`SpscRingCxx26.WaitForChangeTimesOutOnCxx20Baseline`；
* 标准路径：`SpscRingCxx26.WaitForChangeRoutesThroughFallibleWait` 用一个只实现
  P2643 形状的假原子（`mock_timed_flag`）实例化同一段代码 —— 证明"标准库一旦实现就自动切过去"
  这句不是口号，分支是编得过、跑得动的。

另外补了一个与 `wait_until` 同形的接口：

```cpp
template <class Clock, class Duration>
bool wait_pop_until(T& out, std::chrono::time_point<Clock, Duration> deadline) noexcept;
```

它把绝对时钟折算成相对超时再调 `wait_pop_for`，避免调用方自己算 `deadline - now` 时用错时钟。

## 3. 实测：`atomic::wait` 在本工具链上到底是什么

写库时注释写的是"Linux 上是 futex，Windows/MinGW 上退化为 yield 自旋"。上半句对，下半句是**猜的**，
而且猜错了。`tools/probe_wait_backend.cpp` 用进程/线程 CPU 时间判定后端：

```
wait 墙钟 =  312.294 ms
wait CPU  =    0.000 ms  (0% 的时间在跑 CPU)
notify -> 返回延迟 = 198200 ns
判定：wait 进入内核阻塞（用户态几乎不耗 CPU）
对照：pause 自旋 300ms 的 CPU = 312.500 ms
```

结论：MinGW/GCC 16.2 的 `std::atomic::wait` 走的是 libstdc++ 的 **mutex + condvar 代理**
（`bits/atomic_wait.h` 里 `_GLIBCXX_HAVE_PLATFORM_WAIT` 未定义时的通用实现），
等待期间**不占 CPU**，代价是唤醒延迟约 **200µs**（Linux futex 是 1~3µs）。
所以文档里"Windows 上 yield 自旋"的说法已全部改正。

对等待 API 的实际影响：

| 接口 | 本工具链行为 | 代价 |
|---|---|---|
| `wait_pop` | 先自旋 128 次（`pause`），再进 condvar/futex 阻塞 | 唤醒 200µs（Windows）/ 1~3µs（Linux） |
| `wait_pop_for` | 先自旋，再走 C++20 基线（自旋 + yield 到 deadline） | **等待期间占 CPU**（这就是 P2643 想解决的事） |
| `wait_pop_for`（有 P2643 时） | 先自旋，再 `atomic::wait_for` | 等待期间不占 CPU，超时由内核判 |

## 4. 为什么"重写"的边界在这里

有人会期待"按 C++26 重写"意味着换算法。实际上：

* 本库的原子操作已经是最小充分集（自己的索引 `relaxed`、读对方 `acquire`、发布自己 `release`；
  `seq_cst` 只在唤醒路径），C++26 没有提供更弱或更强的、能进一步省下同步的操作；
* P0493（`fetch_max/min`）解决的是"共享计数器的 CAS 循环"，本库的计数器全是私有字段；
* `hazard_pointer`/`rcu` 解决的是"多读者并发回收"，本库是**单消费者**，被占用的槽位只可能被
  自己这一侧覆盖，回收问题不存在（见 `docs/MEMORY_MODEL.md` 的槽位所有权不变式）。

所以 C++26 对本库的**实际**改进只有两处：等待路径（P2643）与常量求值（P3309）。
这两处都已经按"能用就用"写好，标准库跟上时不需要改调用方。

## 5. 复现

```powershell
# 特性矩阵（宏 + requires 双重探测）
g++ -std=c++23 -O2 -I src tools/probe_constexpr_atomics.cpp -o tools/probe_constexpr_atomics.exe
./tools/probe_cxx26_concurrency.exe

# atomic::wait 的后端行为（CPU 时间判定）
g++ -std=c++23 -O2 -pthread tools/probe_wait_backend.cpp -o tools/probe_wait_backend.exe
./tools/probe_wait_backend.exe

# 两条等待路径的单元测试
xmake run frb_test --gtest_filter=SpscRingCxx26.*
```

P3309 探测在容器里换标准库（需要 clang + libc++ 安装，Ubuntu 24.04 的 LLVM apt 源）：

```bash
clang++-20 -std=c++26 -stdlib=libc++ -O2 tools/probe_constexpr_atomics.cpp -o /tmp/p3309 && /tmp/p3309
clang++-21 -std=c++26 -stdlib=libc++ -O2 tools/probe_constexpr_atomics.cpp -o /tmp/p3309_21 && /tmp/p3309_21
```

本机国内网络下 `apt.llvm.org` 只有约 25 KB/s，改用清华镜像
（`deb https://mirrors.tuna.tsinghua.edu.cn/llvm-apt/noble/ llvm-toolchain-noble-21 main`）后一分钟内装完。
libc++ 的两个版本都报 `__cpp_lib_constexpr_atomics = 0`。

## 6. 参考

* P3309R3 — constexpr `std::atomic` 与 `std::atomic_ref`：<https://wg21.link/P3309>
* P2643R2 — Improving C++ concurrency features（`try_wait` / `wait_for` / `wait_until`）：<https://wg21.link/P2643>
* P0493R5 — Atomic maximum/minimum：<https://wg21.link/P0493>
* P2835R7 / P3323R1 — `atomic_ref` 的 `address()` 与 cv 限定改进：<https://wg21.link/P2835>
* cppreference：`std::atomic::wait` / C++26 库特性测试宏
* libstdc++ 源码：`bits/atomic_wait.h`、`bits/atomic_timed_wait.h`（本机路径见上面的复现命令）
