[简体中文](README.zh-CN.md) | English

[![CI](https://github.com/0329-at/spsc-spate/actions/workflows/ci.yml/badge.svg)](https://github.com/0329-at/spsc-spate/actions/workflows/ci.yml)

# spsc::spate

`spsc::spate<T, N>` 是**有界单生产者/单消费者环形队列**，为**吞吐**而设计：单一对象、单头文件、零依赖、
无锁无等待。它以「批量发布、批量归还」的方式工作，使跨核同步的成本**每批只付一次，而不是每个元素付一次**。

它面向数据面流水线——一条线程尽可能快地把数据推过去，另一条尽可能快地把数据取走：行情分发、
日志与遥测汇总、音视频帧交接、进程间暂存缓冲。它**不是**请求/响应通道：单元素 ping-pong 场景下
其它 SPSC 队列快 14–19 %，这是刻意的取舍（见 §6）。

```cpp
#include <spsc/spate.hpp>

#include <cstdint>
#include <thread>

int main() {
    spsc::spate<std::uint64_t, 1024> q;   // 一个对象：栈上或堆上都行

    std::thread producer([&] {
        for (std::uint64_t i = 0; i < 1000; ++i) {
            if (!q.push(i)) break;        // 0 次原子操作；环满时返回 false
        }
        q.close();                        // flush 并置位「生产者结束」
    });

    std::uint64_t received = 0;
    for (;;) {
        if (q.prefetch() == 0) {          // 1 次 acquire load 打开窗口
            if (q.producer_closed()) break;
            std::this_thread::yield();
            continue;
        }
        std::uint64_t v = 0;
        while (q.pop(v)) ++received;      // 0 次原子操作
        q.release();                      // 1 次 release store
    }
    producer.join();
    return received == 1000 ? 0 : 1;
}
```

| 属性 | 值 |
| --- | --- |
| 拓扑 | SPSC —— 严格一个生产者线程、一个消费者线程 |
| 容量 | 编译期模板参数 `N`（2 的幂，下限 2）；缓冲区内联在对象里 |
| 等待 | 无：所有调用立即返回（`false` / `0`），轮询策略由调用方决定 |
| 原子操作 | 每元素写入 0 次、读取 0 次；每批 1 次 release store + 1 次 acquire load |
| 拷贝 | 可选：`write`/`read` 拷贝，`reserve`/`commit` + `peek`/`advance` 原地读写 |
| 语言 | **C++23** |
| 依赖 | 无；只有 `include/spsc/spate.hpp` 一个头文件 |
| 元素类型 | 任意 nothrow 移动构造 / nothrow 析构的 `T`；零拷贝还要求 trivially copyable |
| 生命周期 | 对象必须活得比两个线程久：无共享所有权、无引用计数 |
| 平台 | x86-64、arm64、ppc64、s390x；GCC、Clang、MSVC |

### 设计目标

| 目标 | 做法 |
| --- | --- |
| 摊薄同步成本 | 两端各持私有游标，只在批边界上碰共享原子 |
| 一次分配、一个对象 | 构造函数里分配一次缓冲区；`spate` 不可拷贝、不可移动 |
| 无隐藏成本 | 无锁、不自旋、无虚调用、无 `std::function`、无逐元素原子 |
| 内存行为可预期 | 固定容量，不增长、不重分配；环满即失败，而不是阻塞 |

### 非目标

| 非目标 | 原因 |
| --- | --- |
| MPMC、优先级、公平性 | 这是 SPSC 队列；其它线程切分方式是 UB |
| 满 / 空时阻塞等待 | 所有调用立即返回；等待策略属于调用方 |
| 无界增长 | 容量在构造时固定 |
| 运行时多态 | 无虚队列、无 `std::function`：这是逐元素原子数为 0 的前提 |

---

## 目录

1. [这是什么](#1-这是什么)
2. [为什么快](#2-为什么快)
3. [快速开始](#3-快速开始)
4. [五种使用形态](#4-五种使用形态)
5. [配置与选型](#5-配置与选型)
6. [什么时候不要用它](#6-什么时候不要用它)
7. [已知陷阱](#7-已知陷阱)
8. [正确性保证](#8-正确性保证)
9. [构建、测试与基准](#9-构建测试与基准)
10. [数据来源与测量条件](#10-数据来源与测量条件)
11. [API 一览](#11-api-一览)
12. [接入方式](#12-接入方式)
13. [许可证](#13-许可证)

---

## 1. 这是什么

`spsc::spate` 把**批量发布、批量归还**的思路套在固定容量环上。它不追求单次操作的最低延迟，
而是追求**吞吐**：一条线程尽量快地把数据推过去，另一条尽量快地把数据取走。

设计的核心决定只有一条：**两端各自维护一个私有游标，只在批边界上碰共享的原子变量。**

由此有两条推论，也是选这个库而不是逐元素发布队列的理由：

| 推论 | 含义 |
| --- | --- |
| 吞吐与元素个数无关 | 一批 *n* 个元素与一批 1 个元素的共享内存流量相同 |
| 元素 ≤ 64 B 时大小几乎免费 | 再大就用零拷贝路径把拷贝整个去掉 |

| 角色 | 方法 | 归属线程 |
| --- | --- | --- |
| 生产者 | `push` / `write` / `fill` / `reserve` / `commit` / `flush` / `close` | 唯一一个生产者线程 |
| 消费者 | `prefetch` / `pop` / `read` / `drain` / `peek` / `advance` / `release` | 唯一一个消费者线程 |
| 观测 | `capacity` / `empty` / `available` / `pending` / `size_approx` / `producer_closed` / `consumer_closed` | 任意 |

同一个对象上，两端用**不同的方法**。除此之外的任何线程切分都是未定义行为（UB）。

## 2. 为什么快

一次队列穿越的代价主体不是负载拷贝，而是**缓存行迁移 + 原子发布的可见性代价**。
在 `u64` 上测得的成本分解（见 `include/spsc/spate.hpp` 头部注释）：

| 成本项 | 单元素耗时 | 占比 |
| --- | --- | --- |
| 负载拷贝（8 字节 `memcpy`） | 0.17 ns | 4% |
| 同步（release/acquire）+ 缓存行在两核之间迁移 | ≈ 3.73 ns | 96% |
| 合计 | 3.9 ns | 100% |

也就是说，**省掉拷贝无关紧要，省掉每个元素各付一次的同步才关键**。批量化把每批的共享
内存流量从 `O(n)` 降到 `O(1)`：

| 路径 | 每元素原子操作（生产 / 消费） | 每批原子操作（生产 / 消费） | 共享缓存行被刷新的频率 |
| --- | --- | --- | --- |
| 逐元素发布（`push`+`flush` / `prefetch`+`pop`+`release`） | 1 / 2 | — | 每个元素：生产端刷 `tail_`、消费端刷 `head_` |
| 批量（`write`+`flush` / `prefetch`+`read`+`release`） | 0 / 0 | 1 / 1 | 每批：两端各刷一次 |
| 零拷贝（`reserve`/`commit`/`flush`，`peek`/`advance`/`release`） | 0 / 0 | 1 / 1 | 每批：两端各刷一次，且**无 memcpy** |

第二条推论：**元素越大，零拷贝越值钱**。`write`/`read` 要额外付一次跨核不可见的 `memcpy`，
而 `reserve`/`peek` 让生产者直接写进环、消费者直接读环。实测（`ZC/*`，`ns/元素`）：

| 元素类型 | batch | 零拷贝 | 拷贝 | 加速 |
| --- | --- | --- | --- | --- |
| `u64`（8 B） | 64 | 1.18 | 1.61 | 1.37× |
| `u64`（8 B） | 256 | 0.70 | 1.02 | 1.46× |
| 64 B | 64 | 12.05 | 13.99 | 1.16× |
| 64 B | 256 | 12.40 | 16.62 | 1.34× |
| 128 B | 64 | 15.60 | 21.51 | 1.38× |
| 128 B | 256 | 25.50 | 29.36 | 1.15× |

 > 头文件注释记录的复跑结果为 `u64` 1.9×、64 B 1.5×、128 B 1.2×。
 > 方向稳定，绝对值随机器与运行变化。

## 3. 快速开始

把 `include/` 加进头文件搜索路径，然后编译下面这个文件（`-I include`，C++23）：

```cpp
// quickstart.cpp — 生产 100 万个 u64，消费者只统计数量
#include <spsc/spate.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <print>
#include <thread>
#include <vector>

int main() {
    constexpr std::size_t kCap = 4096;    // 必须是 2 的幂；建议 >= 4 * batch
    constexpr std::size_t kBatch = 256;
    constexpr std::uint64_t kTotal = 1'000'000;

    spsc::spate<std::uint64_t, kCap> q;
    std::uint64_t received = 0;

    std::thread consumer([&] {
        std::vector<std::uint64_t> buf(kBatch);
        for (;;) {
            if (q.prefetch() == 0) {              // 一次 acquire load 打开窗口
                if (q.producer_closed()) break;   // close() 内含 flush，此时数据必已可见
                std::this_thread::yield();
                continue;
            }
            const std::size_t k = q.read(buf.data(), kBatch);
            received += k;
            q.release();                          // 归还 k 个槽位给生产者
        }
    });

    std::vector<std::uint64_t> buf(kBatch);
    std::uint64_t next = 0;
    while (next < kTotal) {
        const std::size_t n = std::min(kBatch, static_cast<std::size_t>(kTotal - next));
        for (std::size_t i = 0; i < n; ++i) buf[i] = next + i;
        const std::size_t k = q.fill(buf.data(), n);   // write + flush：每批一次发布
        next += k;
        if (k == 0) std::this_thread::yield();         // 环满：先让消费者跑，不要跟 flush
    }
    q.close();                                // 必须在生产者线程调用
    consumer.join();

    std::println("received = {}", received);
    return received == kTotal ? 0 : 1;
}
```

这个例子同时是可编译运行的文件：[`examples/quickstart.cpp`](examples/quickstart.cpp)。

```sh
xmake run spate_quickstart                                                          # 用仓库的构建脚本
g++ -std=c++23 -O2 -Iinclude examples/quickstart.cpp -o quickstart -lstdc++exp && ./quickstart   # 不用构建系统
```

三条顺序要求，写错了就是 UB 或死等：

1. **`close()` 由生产者线程在写完最后一批之后调用**（它内部先 `flush()` 再置位）。
2. **消费者靠 `producer_closed()` 退出**：只有 `prefetch() == 0` 之后才允许检查该标志；
   因为标志是 `flush` 之后才置位的，看到标志就一定能看到数据。
3. **两侧都 `join()` 之后**才能销毁队列对象。

## 4. 五种使用形态

下面的片段都是 [`examples/patterns.cpp`](examples/patterns.cpp) 里的真实函数——那是一个可直接运行的
程序（`xmake run spate_patterns`）。片段假定 `Quote` 是自定义消息类型
（形如 `struct Quote { std::uint64_t ts; double px; };`）。

### 4.1 单元素：`push` / `flush` + `prefetch` / `pop` / `release`

```cpp
std::uint64_t single_element(auto& q, std::uint64_t v) {
    if (q.push(v)) q.flush();          // 写成功才发布；失败时不要补 flush
    std::uint64_t sum = 0, out = 0;
    if (q.prefetch() == 0) return 0;   // 窗口里没有可见数据
    while (q.pop(out)) sum += out;     // 零原子操作
    q.release();                       // 一次 release store 归还
    return sum;
}
```

`push` 返回 `false` 表示环满；`pop` 返回 `false` 表示窗口读尽。两者都不阻塞。
**这是左端点形态**——每元素两次原子操作，只在偶发单条数据时用它。

### 4.2 批量写：`write` / `fill`

```cpp
std::size_t bulk_write(auto& q, const std::vector<Quote>& batch) {
    const std::size_t k = q.write(batch.data(), batch.size());  // 只搬入，不发布
    if (k != 0) q.flush();
    return k;                                                  // 0 表示环满
}

std::size_t bulk_fill(auto& q, const std::vector<Quote>& batch) {
    return q.fill(batch.data(), batch.size());                 // write + flush
}
```

`write` 返回实际写入数（`0..min(n, capacity)`）：可能因为环满而**部分成功**，调用方要
按返回值推进自己的游标。`fill` 是 `write + flush` 的合并，只要是「攒好一批再发布」的
场景，直接用 `fill` 更省一次调用与一次分支。

### 4.3 批量读：`read` / `drain`

```cpp
std::size_t bulk_read(auto& q, std::vector<Quote>& dst) {
    if (q.prefetch() == 0) return 0;
    const std::size_t k = q.read(dst.data(), dst.size());      // 不超过已开窗口
    q.release();
    return k;
}

std::size_t bulk_drain(auto& q, std::vector<Quote>& dst) {
    return q.drain(dst.data(), dst.size());                    // prefetch + read + release
}
```

`read` **不会自己开窗**：它只能读上一次 `prefetch()` 打开的窗口，所以热路径上要么成对调用
`prefetch` + `read` + `release`，要么直接用合并版本 `drain`。`drain` 每批只付 1 次
`acquire load` + 1 次 `release store`。注意 `drain` 在环空时仍会调用 `release()`，以维持
`drain == prefetch + read + release` 的等价式（`release()` 内部会跳过无意义的重复写入）。

### 4.4 零拷贝：`reserve` / `commit` + `peek` / `advance`

```cpp
void zero_copy(auto& q) {
    std::size_t n = 0;
    if (std::uint64_t* p = q.reserve(256, n); p != nullptr && n != 0) {
        for (std::size_t i = 0; i < n; ++i) p[i] = i;
        q.commit(n);            // 确认写入了 n 个（不发布）
        q.flush();
    }
    std::size_t m = 0;
    if (const std::uint64_t* r = q.peek(m); r != nullptr && m != 0) {
        std::uint64_t sum = 0;
        for (std::size_t i = 0; i < m; ++i) sum += r[i];
        q.advance(m);           // 推进读游标（不归还空间）
        q.release();
        (void)sum;
    }
}
```

零拷贝路径只对 `trivially copyable` 的 `T` 可用（`requires` 约束，非平凡类型必须走
`push` / `write` 的构造/析构路径）。两条硬规则：

- 返回的区间**永不跨越缓冲区末尾**，长度通过出参 `n` / `m` 返回。回绕只会让一次往返变短，
  绝不会拆成语义不清的两段拷贝。
- `commit(k)` 必须与上一次 `reserve()` 配对，且一次 `reserve` 只能 `commit` 一次；
  `advance(k)` 同理与 `peek()` 配对。`k` 超过预留/开窗长度会在 debug 下断言失败
  （`NDEBUG` 下无开销）。

### 4.5 关闭语义

```cpp
// 生产者线程结束时：flush + 置位 kProducerClosed（一次 release store）
void producer_finish(auto& q) {
    q.close();
}

// 消费者线程的退出条件：没有可见数据，且生产者已收工
bool consumer_should_stop(auto& q) {
    if (q.prefetch() != 0) return false;   // 还有数据，先取走
    return q.producer_closed();            // 已排空 + 生产者收工
}

// 消费者结束时（可选）：告知生产者「我不会再取数据了」
void consumer_finish(auto& q) {
    q.close_from_consumer();
}
```

| 方法 | 含义 |
| --- | --- |
| `close()` | 生产者结束：先 `flush()` 再置 `kProducerClosed`。幂等，标志只增不减 |
| `producer_closed()` | 消费者用它决定何时安全退出 |
| `close_from_consumer()` | 消费者结束：置 `kConsumerClosed`（不动数据通路） |
| `consumer_closed()` | 生产者用它决定何时放弃生产 |

两个标志互相独立，也不隐含「数据已排空」的语义——`close()` 之后消费者仍然可以把剩余数据
全部取走（`close()` 里的 `flush` 保证了这一点）。

## 5. 配置与选型

### 5.1 硬约束

| 约束 | 说明 |
| --- | --- |
| `N` 必须是 2 的幂（且 >= 2） | 环形索引用 mask 定位，这是硬约束；不满足时编译期 `static_assert` 失败。任意请求值可用 `spate_round_up(n)` 计算 |
| `capacity >= 4 * batch` | 否则生产端频繁撞满环，吞吐会塌陷（见 5.3） |
| `T` 必须 nothrow 可析构、nothrow 可移动构造 | 编译期 `static_assert` |
| 对象 64 B 对齐堆缓冲，自身 `alignas(SPSC_SPATE_SEPARATION)` | 默认 128 B（x86-64 / aarch64 / ppc64），s390x 为 256 B，其它 64 B；用 `-DSPSC_SPATE_SEPARATION=<n>` 覆盖 |
| `SPSC_SPATE_NOINLINE` | 覆盖冷路径 `refill()` 的 `noinline` 属性（默认按编译器自动选择） |

### 5.2 推荐起点

| 参数 | 推荐 | 依据 |
| --- | --- | --- |
| `capacity` | **4096** | `cap` 从 1024 起才进入吞吐平台期；4096 能给 batch 256–512 留出 8–16 批的缓冲 |
| `batch` | **256–512** | 批量扫描的最低点落在 256（1.05 ns/元素） |
| 元素大小 | `<= 64 B` 收益最好 | 128 B 时零拷贝收益缩到 1.15–1.38× |
| 线程 | 两端绑到不同物理核 | 同核或 SMT 兄弟核上结果完全不同 |

### 5.3 实测：批量大小（`u64`，`cap=4096`，ns/元素）

| batch | **spate** | LFQueue_batch | rigtorp(-emu) | moodycamel(-emu) |
| --- | --- | --- | --- | --- |
| 1 | 46.5 | 49.1 | 10.1 | 12.9 |
| 2 | 20.0 | 27.2 | 13.6 | 8.12 |
| 4 | 9.37 | 17.5 | 26.6 | 20.5 |
| 8 | 5.26 | 9.37 | 16.9 | 9.71 |
| 16 | 3.14 | 7.93 | 15.0 | 7.37 |
| 32 | 3.05 | 3.02 | 13.6 | 8.95 |
| 64 | 1.60 | 2.00 | 14.8 | 9.15 |
| 128 | 1.37 | 1.51 | 16.7 | 9.52 |
| 256 | **1.05** | 1.03 | 16.5 | 7.70 |
| 512 | 1.39 | **0.885** | 14.4 | 10.8 |

- `rigtorp` / `moodycamel` 没有批量 API，这里用逐元素循环**模拟**批量（后缀 `-emu`），
  所以它们在这张表里天然吃亏；这张表读的是「spate 自己的曲线形状」，不是选型对比。
- `batch <= 32` 不建议：每元素还要摊 3 ns 以上。`batch in {256, 512}` 是平台区。
- 512 这一档 spate 落后于 LFQueue SPSCQueueBatch（真批量接口）：该档 `prod_full` 计数器
  从 256 档的 5.1 万涨到 207 万，说明 `cap=4096` 只装得下 8 个 512 批，生产端已频繁撞满。
  要么降 batch，要么把 `cap` 提到 `>= 4 * batch`。

### 5.5 一批该攒多大

`batch` 的下界由「每批固定开销 / 每元素可变开销」的交叉点决定：曲线上 32→64 还有一级台阶
（3.05 → 1.60 ns/元素），取 256–512 是为了让固定的两次原子操作彻底摊销进噪声。上界由延迟需求决定——批越大，
消费者看到第一条数据的等待时间越长，队列里越可能出现「一批数据同时可见」的突发。
如果需要低尾延迟，把 `batch` 降到 64 并接受 1.6 ns/元素。

### 5.6 最新实测（本机，2026-12）

3 轮 × 5 次重复的中位数，8 核 2.394 GHz Windows/MinGW，仅测 `spate<T, N>`：

| 场景 | 结果 |
| --- | --- |
| 批量 `u64`，batch 1 / 8 / 64 / 256 / 512 | 37.9 / 4.50 / 1.90 / 0.94 / 0.84 ns/元素 |
| 批量拷贝，`u64` / 64 B / 128 B（batch 256） | 0.93 / 13.2 / 27.2 ns/元素 |
| 零拷贝，`u64` / 64 B / 128 B（batch 256） | 0.52 / 11.2 / 15.0 ns/元素 |
| 批量 `write`+`read` vs 逐元素 `push`+`pop` | `u64` 0.36 vs 2.80，64 B 3.13 vs 8.78，128 B 11.2 vs 17.4 ns |
| 单元素往返 | 270 ns |
| 构造（4 KB / 256 KB / 512 KB 环） | 2.5 / 2.7 / 2.8 ns（去掉清零后降 95% ~ 99.98%） |
| `flush()` guard，生产者空转 | 消费者轮询 163 M vs 67 M polls/s（+144%） |
| `release` vs `release_lazy(cap/2)`，消费者 64 / 生产者 256 | 487 vs 799 Mops/s |

后三行来自定向探针（`bench/compare_paths.cpp` 与绑核的 flush 探针），不是 `spate_gbench`：
它们覆盖批量套件没有触及的路径。

## 6. 什么时候不要用它

这个库是**吞吐优先**的单一目标设计，下面这些场景它的表现不如朴素的替代品，是明确的设计取舍：

| 场景 | 实测 | 结论 |
| --- | --- | --- |
| 单元素 ping-pong（请求/应答，每轮一次往返） | 250.6 ns/往返（rigtorp 210.7、moodycamel 219.2、LFQueue 315.5） | 落后 14–19%，**没有优势**。用它只会多付一层批量簿记 |
| `batch = 1` 的循环 | 46.5 ns/元素，同档 moodycamel 12.9（约 3.6 倍差） | 每元素一次 `flush`，等于退化成逐元素发布，最差用法 |
| 超小容量（`cap = 16`） | 13.6 ns/元素（同条件 `cap=4096` 为 1.9） | 生产端不停撞满环，批量的摊销被吃光 |
| 多生产者 / 多消费者 | — | 这是 SPSC 队列，协议层面就不支持 |
| 需要阻塞语义（满则等、空则等） | — | 全部 API 非阻塞，等待策略由调用方实现 |
| 需要无界增长 | — | 容量固定，满了就是 `false` / `0` |
| 需要共享所有权（两端各自持有、谁最后一个走谁销毁） | — | 单一对象、无引用计数；对象必须活得比两条线程久 |
| 需要运行时动态选队列实现 | — | 无虚函数、无 `std::function`：这是它能零原子的前提 |

一句话：**如果你在一条线程里逐条轮询、每条都要立刻被对方看见，不要用 `spsc::spate`。**

## 7. 已知陷阱

### 7.1 写失败后不要「补一次 flush」

`push` / `write` 返回 0 或 `false` 意味着环满，此时 `flush()` 什么也发布不了。默认 guard
（`SPSC_SPATE_GUARD_REDUNDANT_FLUSH=1`）会跳过 store，但这次调用仍是白费；关掉 guard 时它会向
`tail_` 做一次 release store——那正是消费者正在轮询的缓存行。实测（逐元素循环）：**37 ns → 55 ns/元素，劣化 +35%**。

```cpp
// 错
if (!q.push(v)) { q.flush(); }      // 空转刷 tail_
// 对
if (q.push(v)) { q.flush(); }       // 只有真的写入了才发布
```

### 7.2 `push` / `write` 不发布，`pop` / `read` 不归还

两条对称的「不」：

- 写完不 `flush()`：数据留在生产者私有游标后面，消费者 `prefetch()` 看到 0。这是特性，不是 bug —— 它让你能一次发布一批。
- 读完不 `release()`：槽位不会还给生产者，生产者最终会停在「环满」。这也是特性 —— 它让你能把一批数据消费完再统一归还。

`reserve` / `commit` 与 `peek` / `advance` 同样是「不发布 / 不归还」的半成品：
`commit` 之后仍需 `flush()`，`advance` 之后仍需 `release()`。

### 7.3 窗口是快照，新数据要重新开窗

`prefetch()` 把 `tail_` 拷进消费者的私有窗口 `cwindow_`。之后生产者再 `flush()` 多少批，
当前窗口都不会变大；`pop` / `read` 只与这个快照比较。要在本批里看到新数据，只能重新
`prefetch()`（或再调一次 `drain`）。把 `prefetch` 的返回值缓存起来跨循环复用，是最常见的
「数据明明写进去了却读不到」的原因。

### 7.4 对象必须活得比两条线程久

没有共享所有权、没有引用计数——这是它把每元素原子操作降到 0 的代价。两条线程都 `join()`
之后再销毁对象；用 `std::shared_ptr` 包一层也可以，但那只是把生命周期管理搬到队列外面，
不是队列的性质。

### 7.5 其他

| 陷阱 | 说明 |
| --- | --- |
| `N` 小于 2 或不是 2 的幂 | 类内 `static_assert` 报错：环形容量必须是 2 的幂（下限 2），且 1 无法区分「空」与「满」 |
| 两端方法混用 | 在生产者线程调 `prefetch` / `release`，或在消费者线程调 `flush` / `push`，都是 UB（非原子数据竞争） |
| 零拷贝越界 | `commit(k)` 的 `k` 不得大于 `reserve` 返回的长度；`advance(k)` 同理。debug 下断言，release 下静默破坏协议 |
| `size_approx()` 不是长度 | 它读两个共享游标且各自 `relaxed`，只作观测（日志/监控），不可用于正确性判断 |
| `empty()` / `available()` 是消费者侧概念 | 它们读消费者私有窗口，生产者调用没有意义 |
| 非平凡类型没有零拷贝 | `reserve` / `peek` 有 `requires std::is_trivially_copyable_v<T>`；借用指针批量构造/析构对象请走 `push` / `write` |
| 单元素 `push` 也会走 `refill` | 环满后再 `push` 会进冷路径读一次 `head_`（`noinline`），别把它放在热循环的紧凑分支里 |

## 8. 正确性保证

两层证据，从形式化语义到行为断言。

### 8.1 GenMC 形式化验证

用 [GenMC](https://plv.mpi-sws.org/genmc/)（v0.20.0，RC11 内存模型，执行空间穷举）验证协议本身：

| 模型 | 配置 | 结果 |
| --- | --- | --- |
| 主协议（`push`/`flush`/`prefetch`/`pop`/`release`，三游标） | 12 组 `CAP × ROUNDS × BATCH`，合计 1,164 个执行 | `No errors` |
| 主协议·自旋加强（强制全部成功，探索更多交错） | 2 组，合计 57,256 个执行 | `No errors` |
| 6 条不变量专用场景（未 flush 不可见 / 窗口快照 / 无覆盖 / release 后可重用 / 无丢失 / 无竞争） | 12 个场景 | `No errors` |
| 批量与零拷贝扩展（`write`/`read`/`drain`、`reserve`/`commit`/`peek`/`advance`、回绕索引、不跨末尾） | 6 组，合计 7,397 个执行 | `No errors` |

阴性对照说明模型确实有检出能力：把任一 `release` / `acquire` 改成 `relaxed`、把 `flush()` 删掉、
或让 `reserve`/`peek` 不按缓冲区末尾截断，GenMC 立刻报 `Non-atomic race` 或断言失败，
7 个注入缺陷全部被检出。

细节：

 - [`formal/genmc/README.md`](formal/genmc/README.md) — 协议模型、六条不变量的纸面证明、用例矩阵（含批量与零拷贝路径）与阴性对照

### 8.2 GoogleTest：83 个用例

`test/spate_gtest_api.cpp` 按公开 API 分组（Capacity / Visibility / Bounds / Wrap / Bulk /
ZeroCopy / Lifetime / Close / Observer / Randomized / Threaded），12 个 suite、83 个用例，
其中四类不变量各有用例独立断言：

| 不变量 | 断言方式 |
| --- | --- |
| I1 `flush` 之前数据对消费者不可见 | `push`/`write`/`reserve+commit` 后 `prefetch() == 0` |
| I2 `prefetch` 打开的是快照 | 生产者继续 `flush` 不会让已开窗口变大 |
| I3 `release` 之后生产者才能复用槽位 | `prefetch`/`pop` 本身不归还空间 |
| I4 未 `flush` 的数据任何时刻都读不到 | 含「已有窗口打开时追加写入」 |

## 9. 构建、测试与基准

```sh
# 安装头文件库（写出 dist/include/spsc/spate.hpp）
xmake install -o dist

# 83 个 API 正确性用例（0.1 s 量级）；`xmake run` 会自动构建
xmake run spate_gtest

# 七组基准，按需筛选（基准不参与默认构建）
xmake run spate_gbench --benchmark_filter=Bulk
xmake run spate_gbench --benchmark_filter='ZC/|Rtt/'
xmake run spate_gbench --benchmark_filter=Cap

# 生成 bench/results_dimensions*.csv 的多维度跨库套件
xmake run spate_dimensions

# 两个可运行示例
xmake run spate_quickstart
xmake run spate_patterns
```

`spate_dimensions` 仅限 Windows：它用 `GetLogicalProcessorInformationEx` 选核与绑核。其它 target 与平台无关。

`spate_paths` 覆盖 `spate_gbench` 没有的两条路径：批量 `write`/`read` vs 逐元素
`push`/`pop`，以及 `release` vs `release_lazy`。运行 `xmake run spate_paths`（拷贝路径）或
`xmake run spate_paths lazy`（发布节奏）。

基准的七个角度（每个一个 `BENCHMARK` 组，命名可用 `--benchmark_filter` 前缀筛选）：

| 组 | 扫描对象 | 配置 |
| --- | --- | --- |
| `Bulk/` | 批量大小 1–512 | `u64`，`cap=4096` |
| `Elems/` | 元素大小 `u8`/`u64`/32 B/64 B/128 B | `batch in {64, 256}` |
| `ZC/` | 零拷贝 vs `write`/`read` | `u64`/64 B/128 B，`batch in {64, 256}` |
| `Rtt/` | 单元素 ping-pong 往返 | `u64`，`cap=4096` |
| `Mismatch/` | 生产快、消费慢（消费端注入忙等） | 每元素 0/40/160 参考周期 |
| `Stability/` | 同配置多窗口方差 | 5 次 repetition |

五个构建细节：

1. **gtest / benchmark 是可选依赖。** `has_package("gtest")` / `has_package("benchmark")` 为假时，
   `xmake.lua` 会跳过 `spate_gtest` 与 `spate_gbench` 两个 target —— 库本身与
   `spate_dimensions`（不依赖任何第三方头文件）照常构建。安装方法：`xmake require gtest benchmark`，
   或为你的工具链准备系统级 gtest/benchmark。
2. **只有头文件会被安装。** 测试与基准二进制都设置了 `set_default(false)`：只有显式点名（或
   `xmake run` 按需）时才构建，且不会进入 `xmake install` 的安装产物。
3. 若 xmake 无法自动探测工具链（例如 MinGW 不在 `PATH` 上），显式配置一个：
   `xmake f --toolchain=mingw --mingw=<mingw-root>`。
4. 基准的公平性约定写在 `bench/spate_gbench.cpp` 文件头：两端线程跨 iteration 复用、
   窗口边界用 `release`/`acquire` 的 gen 计数器握手（不计线程创建开销）、三线程绑三个
   不同物理核、每个 benchmark 先跑一次 4096 元素的校验窗口（`verify_errors` 计数器）。
   没有批量 API 的对手用逐元素循环模拟批量并标注 `-emu`。
5. 示例用 C++23 的 `<print>` 输出。libstdc++（GCC/MinGW）的终端后端在 `libstdc++exp` 里，所以
   `xmake.lua` 在 Windows 与 Linux 上加了 `-lstdc++exp`；macOS 的 libc++ 不需要额外参数。
   手工用 GCC 编译示例时，记得在链接行加 `-lstdc++exp`。

### 平台与编译器支持

| 项 | 说明 |
| --- | --- |
| 编译器 | C++23 模式下的 GCC、Clang、MSVC（头文件用到 `std::bit_ceil`、`std::assume_aligned`、`requires` 子句与 `std::construct_at`） |
| CI | Linux g++ / clang++、macOS clang++、Windows MSVC |
| 架构 | x86-64 / arm64 / ppc64 为 128 B 分离，s390x 为 256 B，其余 64 B；可用 `-DSPSC_SPATE_SEPARATION=<字节数>` 覆盖 |
| 冷路径 | `refill()` 为 `noinline`；可在包含头文件前用 `-DSPSC_SPATE_NOINLINE=<属性>` 覆盖 |
| 对齐 | 缓冲区内联在对象里，按 `max(alignof(T), 64)` 对齐；对象本身为 `alignas(SPSC_SPATE_SEPARATION)` |

## 10. 数据来源与测量条件

本文所有数字都有出处，没有估算值：

| 数字 | 来源 |
| --- | --- |
| 0.17 ns / 3.9 ns 成本分解、`+35%`（37→55 ns）、`cap=256` 2.6–4.4 ns、`cap=4096` ~0.6 ns、零拷贝 1.9×/1.5×/1.2× | `include/spsc/spate.hpp` 头部注释记录的实测 |
| 5.3 / 2 节所有表格（Bulk、ZC、Rtt） | `bench/spate_gbench.cpp`（命令见下），`manual_time`，每组 `min_time=0.15 s`，取 gbench 上报的 `ns_per_elem` / `ns_per_rtt` |
| 全部表格在多维度套件上的交叉校验 | `bench/results_dimensions.csv`（4 轮中位数）与 `bench/results_dimensions_raw.csv`（逐轮原始值），均来自 `bench/compare_dimensions.cpp` |
| GenMC 执行数 | `formal/genmc/README.md` 的用例矩阵 |
| 83 用例 / 12 个 suite | `xmake run spate_gtest` 的实际输出（`83 tests from 11 test suites ran`、`[  PASSED  ] 83 tests`）；Linux/macOS 为 85，多出 2 个越界死亡测试 |

```sh
xmake run spate_gbench --benchmark_filter=Bulk
xmake run spate_gbench --benchmark_filter='Rtt/|ZC/'
```

读数注意：同一配置多次运行的离散度不小（`Stability/` 组就是用来量化它的）。**看趋势、看数量级、
看拐点，不要拿绝对值跨机器比较。** 换机器请先跑 `Stability/` 与 `Rtt/`，再决定自己的
`capacity` / `batch`。

## 11. API 一览

### 生产者（唯一一个线程）

| 方法 | 返回 | 说明 |
| --- | --- | --- |
| `spate()` | — | 容量是模板参数 `N`；缓冲区内联在对象里，无堆分配 |
| `bool push(const T&)` / `bool push(T&&)` | 是否写入 | 不发布；环满返回 `false` |
| `size_type write(const T* src, size_type n)` | 实际写入数 | 不发布；可能部分成功 |
| `size_type fill(const T* src, size_type n)` | 实际写入数 | `write + flush` |
| `T* reserve(size_type n, size_type& out_n)` | 可写区间首地址 | 仅 trivially copyable；不跨末尾；`out_n <= n` |
| `void commit(size_type k)` | — | 确认写入 `k` 个；不发布；与 `reserve` 配对 |
| `void flush()` | — | 一次 release store，发布此前所有写入；生产者游标未动时跳过 |
| `void close()` | — | `flush` + 置 `kProducerClosed` |
| `size_type pending()` | 已写未发布数 | 观测用 |

### 消费者（另一个线程）

| 方法 | 返回 | 说明 |
| --- | --- | --- |
| `size_type prefetch()` | 本次可读数 | 一次 acquire load 开窗 |
| `bool pop(T& out)` | 是否取到 | 零原子；窗口读尽返回 `false` |
| `size_type read(T* dst, size_type n)` | 实际读出数 | 不超过已开窗口；不自己开窗 |
| `size_type drain(T* dst, size_type n)` | 实际读出数 | `prefetch + read + release` |
| `const T* peek(size_type& out_n)` | 可读区间首地址 | 仅 trivially copyable；会按需开窗；不跨末尾 |
| `void advance(size_type k)` | — | 推进读游标；不归还；与 `peek` 配对 |
| `void release()` | — | 一次 release store，归还已消费槽位；游标未动时跳过 |
| `void release_lazy(size_type threshold)` | — | 攒够 `threshold` 个元素或窗口已空时才 release；`0` 等价于 `release()` |
| `void close_from_consumer()` | — | 置 `kConsumerClosed` |

### 共享查询

| 方法 | 说明 |
| --- | --- |
| `capacity()` | 编译期容量 `N` |
| `empty()` / `available()` | 消费者侧窗口状态 |
| `size_approx()` | 粗略长度，仅观测，不用于正确性 |
| `producer_closed()` / `consumer_closed()` | 关闭标志（`acquire` 读） |
| `spate_round_up(n)` | `constexpr`：把任意 n 规整到最小的 2 的幂（`< 2` 时返回 2），编译期可用 |
| `spate_valid_capacity(n)` | `constexpr` 判定：`n >= 2` 且为 2 的幂 |

---

## 12. 接入方式

`spsc::spate` 只有一个头文件、没有依赖，不需要链接任何东西。

### 直接拷贝头文件

把 `include/spsc/spate.hpp` 放到头文件搜索路径里，用 C++23 编译：

```sh
g++ -std=c++23 -O2 -Iinclude main.cpp -o app
```

### CMake

安装一次包，然后使用导出的 target：

```sh
cmake -S . -B build && cmake --install build --prefix /your/prefix
```

```cmake
find_package(spate CONFIG REQUIRED)
target_link_libraries(app PRIVATE spate::spate)
```

如果想直接 vendor，用 `INTERFACE` target 也一样：

```cmake
add_library(spate INTERFACE)
target_include_directories(spate INTERFACE third_party/spate/include)
target_compile_features(spate INTERFACE cxx_std_23)
target_link_libraries(app PRIVATE spate)
```

### xmake

```lua
add_includedirs("third_party/spate/include")   -- 或者 `xmake install -o dist` 之后的 dist/include
```

### 安装

```sh
xmake install -o dist      # 写出 dist/include/spsc/spate.hpp
```

**要求**：C++23（`std::bit_ceil`、`std::assume_aligned`、`requires` 子句、`std::construct_at`）。示例还用 `<print>`；用 GCC 时链接 `-lstdc++exp`。
测试需要 GoogleTest、基准需要 Google Benchmark，两者都可选，库本身不依赖它们。

## 13. 许可证

MIT，见 [LICENSE](LICENSE)。

基准链接了 `third_party/` 下 vendored 的第三方队列；它们的许可证随目录保留，
[`third_party/PATCHES.md`](third_party/PATCHES.md) 记录了对其做的唯一一处改动。

## 附：与其它 SPSC 队列的关系

基准里比较的三个常用 SPSC 队列：

| 库 | 发布策略 | 批量 API | 与本库的关系 |
| --- | --- | --- | --- |
| `rigtorp/SPSCQueue` | 逐元素即时发布 | 无 | 单元素延迟更好（210.7 vs 250.6 ns/往返），批量场景吃亏 |
| `moodycamel/ReaderWriterQueue` | 逐元素即时发布（无锁但带自旋） | 无 | 同上；`batch=1` 时明显更快（12.9 vs 46.5 ns/元素） |
| `LFQueue SPSCQueue` | 逐元素即时发布 | 无 | 往返 315.5 ns；其批量版本更慢（436.1 ns，这里最慢） |
| `LFQueue SPSCQueueBatch` | 真批量（`publish_batch`） | 有 | 唯一「同频发布」的对手，`batch in {256, 512}` 上与本库互有胜负 |

**结论**：批量能力不是本库独有的，本库的取舍是**把它做成唯一的用法**——没有逐元素发布
的「快路径」分支，也就没有分支带来的不确定性与额外状态。代价是 `batch = 1` 时它是最慢的
那个（见第 6 节）。
