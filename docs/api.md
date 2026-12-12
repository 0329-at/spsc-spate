**语言**：本文档目前只有简体中文版，英文版暂未提供（an English version is not available yet）。

# `spsc::spate<T>` API 参考

| 项 | 值 |
| --- | --- |
| 定位 | 吞吐优先的有界 SPSC 环形队列：单对象、单头文件、零依赖 |
| 头文件 | [`include/spsc/spate.hpp`](../include/spsc/spate.hpp) |
| 命名空间 | `spsc` |
| 语言标准 | **C++23**（`std::bit_ceil`、`std::assume_aligned`、`requires`、`std::construct_at`） |
| 形式化验证记录 | [`formal/genmc/README.md`](../formal/genmc/README.md)、[`formal/genmc/README_bulk.md`](../formal/genmc/README_bulk.md) |
| 行为测试 | [`test/spate_gtest_api.cpp`](../test/spate_gtest_api.cpp)（85 个用例） |
| 可运行示例 | [`examples/quickstart.cpp`](../examples/quickstart.cpp)、[`examples/patterns.cpp`](../examples/patterns.cpp) |

`spsc::spate<T>` 是一个**吞吐优先**的有界单生产者/单消费者（SPSC）环形队列，以单一对象
（不是两端各自持有句柄）的形式存在。它的核心设计是把跨核同步的成本从「每元素一次」
摊薄到「每批一次」：元素级操作 `push` / `pop` **不产生任何原子操作**，只有批次边界上的
`flush()` 与 `release()` 各产生**一次** release store。

```
生产者线程                               消费者线程
----------------                         ---------------
q.push(v)        0 atomics               q.prefetch()   1 acquire load
q.push(v)        0 atomics               q.pop(v)       0 atomics
q.push(v)        0 atomics               q.pop(v)       0 atomics
q.flush()        1 release store         q.release()    1 release store
```

术语保持英文：happens-before、release、acquire、relaxed、RMW、SPSC、UB。
标注「实测」的数字来自头文件注释中的测量记录；其余结论均由源码逐行推出。
本文所有示例片段都已用 `g++ 16.2 -std=c++23 -Wall -Wextra -Werror` 编译验证。

## 目录

1. [概览](#1-概览)
2. [线程模型](#2-线程模型)
3. [内存模型与 happens-before](#3-内存模型与-happens-before)
4. [成本模型：如何数原子操作](#4-成本模型：如何数原子操作)
5. [配置宏](#5-配置宏)
6. [类型与常量](#6-类型与常量)
7. [构造与析构](#7-构造与析构)
8. [生产者接口](#8-生产者接口（仅生产线程可调用）)
9. [消费者接口](#9-消费者接口（仅消费线程可调用）)
10. [共享查询](#10-共享查询)
11. [与 GenMC 验证的对应关系](#11-与-genmc-验证的对应关系)
12. [速查表](#12-速查表)
13. [常见误用与容量选取](#13-常见误用与容量选取)

---

## 1. 概览

一个 `spate` 对象由两端共享，但两端只通过**不同名字的方法**访问它。跨线程状态只有三个
`std::atomic` 成员：

| 原子成员 | 写者 | 读者 | 作用 |
| --- | --- | --- | --- |
| `tail_` | 生产者：`flush` / `close` | 消费者：`prefetch` / `drain` / `peek`；生产者：`pending`；任一线程：`size_approx` | 已发布位置（发布水位） |
| `head_` | 消费者：`release` | 生产者：`refill`（由 `push`/`write`/`reserve` 触发）；任一线程：`size_approx` | 已释放位置（回收水位） |
| `flags_` | 两端各置一位（`close` / `close_from_consumer`） | 任一线程：`producer_closed` / `consumer_closed` | 关闭协商标志 |

其余成员（`pcursor_`、`plimit_`、`reserved_`、`ccursor_`、`cwindow_`、`peeked_`、`released_`）
和缓冲区 `buf_` 都是**非原子**的，各自只属于一个线程。这是本库全部性能的来源，也是全部
使用约束的来源：**违反角色划分不是「变慢」，而是 data race，即 UB。**

接口分四组：

| 组 | 函数 |
| --- | --- |
| 生产者（仅生产线程） | `push`（两次重载）、`write`、`fill`、`reserve`、`commit`、`flush`、`close`、`pending` |
| 消费者（仅消费线程） | `prefetch`、`pop`、`read`、`drain`、`peek`、`advance`、`release`、`close_from_consumer` |
| 查询 | `capacity`、`empty`、`available`、`producer_closed`、`consumer_closed`、`size_approx` |
| 自由符号 | `spate_valid_capacity`、`spsc::spate_size_type`、`spate<T>::value_type`、`spate<T>::size_type` |

三条最短的正确用法（三条等价式，全文反复引用）：

```
单元素：  push(v) ...                   flush()   |  prefetch()   pop(v) ...       release()
批量：    write(src, n)                 flush()   |  prefetch()   read(dst, n)     release()
零拷贝：  reserve(n, k)  commit(k)      flush()   |  peek(k)      advance(k)       release()
```

其中两条复合等价式是硬约定，被测试与 GenMC 交叉验证过：

- `fill(src, n)` ≡ `write(src, n)` + （当 `k != 0` 时）`flush()`
- `drain(dst, n)` ≡ `prefetch()` + `read(dst, n)` + `release()`

---

## 2. 线程模型

### 2.1 角色划分

`spate` 有且只有两个角色，**每个角色恰由一条线程承担**：

- **生产线程（producer）**：唯一允许推进 `pcursor_` / `plimit_` / `reserved_` 并写入 `buf_` 的线程。
- **消费线程（consumer）**：唯一允许推进 `ccursor_` / `cwindow_` / `peeked_` / `released_`，并读取、
  销毁 `buf_` 中元素的线程。

两个角色可以是同一条线程吗？可以——单线程交替扮演两个角色是合法的（等价于把两侧访问串行化），
此时所有原子操作退化为同核访问。但**同一时刻**一个角色只能由一条线程持有。

#### 生产线程可调用的函数

| 函数 | 触及的状态 | 说明 |
| --- | --- | --- |
| `push(const T&)` | 写 `pcursor_`、`plimit_`、`buf_`；冷路径读 `head_` | 单元素写入（拷贝） |
| `push(T&&)` | 同上 | 单元素写入（移动） |
| `write` | 同上 | 批量写入 |
| `fill` | 同上 + 写 `tail_` | `write` + `flush` |
| `reserve` | 写 `reserved_`、`plimit_`；冷路径读 `head_` | 零拷贝写窗口 |
| `commit` | 写 `pcursor_`、`reserved_` | 确认 `reserve` 给出的窗口 |
| `flush` | 写 `tail_` | 唯一的发布动作 |
| `close` | 写 `tail_`、`flags_` | 先 `flush` 再置标志 |
| `pending` | 读 `pcursor_`、`tail_`（relaxed） | 生产侧观测 |

#### 消费线程可调用的函数

| 函数 | 触及的状态 | 说明 |
| --- | --- | --- |
| `prefetch` | 写 `cwindow_`；读 `tail_`（acquire） | 唯一的开窗原语 |
| `pop` | 写 `ccursor_`；读写 `buf_` | 从已开的窗口取一个 |
| `read` | 写 `ccursor_`；读 `buf_` | 从已开的窗口批量取 |
| `drain` | 写 `cwindow_`、`ccursor_`、`released_`、`head_` | `prefetch` + `read` + `release` 的复合 |
| `peek` | 写 `cwindow_`、`peeked_`；读 `tail_`（acquire） | 零拷贝读窗口 |
| `advance` | 写 `ccursor_`、`peeked_` | 确认 `peek` 给出的窗口 |
| `release` | 写 `released_`、`head_` | 唯一的归还动作 |
| `close_from_consumer` | 写 `flags_` | 只置标志 |

#### 任意线程可调用的函数

下面四个函数只读「构造后不再改变」的配置，或只读原子成员，因此任何线程（包括第三个观测线程）
随时可以调用：

| 函数 | 触及的状态 | 为什么安全 |
| --- | --- | --- |
| `capacity` | 读 `cap_` | 构造后不变 |
| `producer_closed` | 读 `flags_`（acquire） | 纯原子读 |
| `consumer_closed` | 读 `flags_`（acquire） | 纯原子读 |
| `size_approx` | 读 `tail_`、`head_`（均 relaxed） | 纯原子读 |

> **注意 `empty()` 与 `available()`。** 它们在头文件里被归入 shared queries 一组，但实现上读的是
> 消费者的私有成员 `ccursor_` / `cwindow_`（非原子），**只能由消费线程调用**。其语义是
> 「当前窗口还剩多少」，不是「环里还有多少」（见 [10. 共享查询](#10-共享查询)）。

### 2.2 违反角色划分的后果

除 `commit` / `advance` 里的两个 debug 断言之外没有任何运行时检查（`NDEBUG` 下那两个断言也被移除）。表中前五条是 data race，即 UB；
典型症状是元素丢失 / 重复 / 槽位被覆盖 / `std::string` 双析构，且往往只在特定机器与调度下复现：

| 违反 | 直接后果 |
| --- | --- |
| 两条线程同时调用 `push` / `write` / `fill` / `reserve` / `commit` / `flush` / `close` | `pcursor_` 的非原子读改写被撕裂或丢失：同一槽被写两次、`plimit_` 不一致、FIFO 破坏 |
| 生产线程调用 `prefetch` / `pop` / `read` / `drain` / `peek` / `advance` / `release` | 与真正的消费者争用 `ccursor_` / `cwindow_` / `peeked_`：同一元素被两条线程 `destroy_at`（双析构），或 `head_` 回退使生产者覆盖正在读的槽 |
| 消费线程调用 `push` / `write` / `fill` / `commit` | 与生产者争用 `pcursor_` / `plimit_`：两条线程对同一槽 `construct_at`（泄漏或双构造） |
| 消费线程调用 `flush` | `tail_` 是原子的，但写进去的是非原子的 `pcursor_`，可能发布撕裂值或尚未构造完成的槽 |
| 生产线程调用 `empty` / `available` | 读非原子的 `ccursor_` / `cwindow_` |
| 同一线程在 `close()` 之后继续 `push` | 本身允许（`push` 不检查标志），但会破坏「关闭后无新数据」的约定，消费者可能提前退出 |

### 2.3 对象生命周期

- `spate` 对象**必须比两条线程都活得久**。库里没有任何共享所有权或引用计数——这正是它没有额外
  原子流量的代价。
- 构造必须发生在两端开始访问之前；析构必须发生在两端都结束之后（通常是两次 `join` 之后）。
- 对象不可拷贝、不可移动（见 [6.3](#63-spatet（类模板）)），因此不存在「搬移对象后旧地址仍被线程使用」的陷阱。
- 两端的关闭**彼此独立**：`close()` 只表示生产者不会再发布新数据，`close_from_consumer()` 只表示消费者
  不会再取数据。二者都不阻断对方继续操作数据通路（见 [8.8](#88-close)、[9.8](#98-close_from_consumer)）。

---

## 3. 内存模型与 happens-before

### 3.1 两条数据通路上的 release/acquire 边

实现里只有两条数据通路的同步边，都是「release store → acquire load」配对：

| # | 发布方（release store） | 获取方（acquire load） | 保护的东西 |
| --- | --- | --- | --- |
| **E1** | `flush()` 的 `tail_.store(pcursor_, release)`；`close()` 内部是同一条 | `prefetch()` 的 `tail_.load(acquire)`；`drain()` 与 `peek()` 里是同一条 | `buf_` 的**写 → 读**：生产者构造的元素内容 |
| **E2** | `release()` 的 `head_.store(ccursor_, release)`；`drain()` 内部是同一条 | `refill()` 的 `head_.load(acquire)`（由 `push` / `write` / `reserve` 在冷路径触发） | `buf_` 的**读/析构 → 重写**：消费者用过的槽 |

标志位另有一条同型但独立于数据通路的边：

| # | 发布方（release RMW） | 获取方（acquire load） | 保护的东西 |
| --- | --- | --- | --- |
| **E3** | `close()` 的 `flags_.fetch_or(kProducerClosed, release)`；`close_from_consumer()` 的 `fetch_or(kConsumerClosed, release)` | `producer_closed()` / `consumer_closed()` 的 `flags_.load(acquire)` | 标志位本身，以及置位线程此前的一切写入 |

### 3.2 一轮完整的链路

把两条边串起来，得到队列一次往返的完整 happens-before 链，也就是一个槽位从「被生产」到
「被重写」的全过程：

```
生产线程                                        消费线程
push(v)   在 buf_[i] 构造元素
   |
   | flush()   E1: tail_.store(pcursor_, release)
   +--------------------------------------->  prefetch()  cwindow_ = tail_（acquire）
                                                 |
                                                 | pop(v)  读 buf_[i]，destroy_at
                                                 |
                                                 | release()  E2: head_.store(ccursor_, release)
   <---------------------------------------+
   | refill()  head_.load(acquire)
   v
重写 buf_[i]   <-- 只有到这里才安全
```

**E1 保证消费者看得见「内容已经写好了」，E2 保证生产者看得见「消费者已经不要了」。** 缺任何一条，
GenMC 都会在该槽上报非原子竞争（见 [3.5](#35-genmc-反例证据)）。

### 3.3 由此得到的四条保证

**保证 1：未 flush 的写入对消费者不可见。** `tail_` 只在 `flush()`（以及 `close()` 内部的 `flush()`）
里前进；`prefetch()` 把 `cwindow_` 设为 `tail_` 的一个快照；`pop()` / `read()` 只认 `ccursor_ < cwindow_`。
于是 `ccursor_ < cwindow_` 蕴含「该元素已被 flush」，而其**内容**通过 E1 对消费者可见（不是「碰巧读到」，
是 happens-before 保证的）。

**保证 2：窗口是快照，生产者后续 flush 不会扩大已开的窗口。** `prefetch()` 一次性把 `tail_` 拷进
`cwindow_`；`pop()` / `read()` 只与 `cwindow_` 比较，不再读 `tail_`。要看到新数据必须再 `prefetch()`
（或 `drain`，或在窗口耗尽后 `peek`）。消费者看到的是「最近一次开窗那一刻的队列」，不是「此刻的队列」。

**保证 3：未 release 的槽位生产者不可复用。** `refill()` 用 `head_` 算可写上界 `plimit_ = head + cap`；
只有 `release()` 会把 `head_` 推进到 `ccursor_`。因此已发布未回收区间 `[ccursor_, tail_)` 永远落在可写区间
之外，覆盖在算法上不可能。反过来，E2 让生产者在重写该槽之前**看得见**消费者的读取与 `destroy_at`——
否则就是「消费者还在读，生产者已经覆盖」，GenMC 的 B4/B5 正是这个反例。

**保证 4：关闭标志可见且粘性。** `flags_` 用 `fetch_or` 置位（RMW，不会丢位；重复置位幂等），读取用
acquire，因此一端 `close*()` 之后另一端**一定**能读到该位，并能读到置位线程此前的一切写入。

### 3.4 不建立 happens-before 的读

下列读取是 `relaxed` 的，**不能**用于推断数据可见性，只能用于观测与统计：

| 读取 | 内存序 | 能说明什么 |
| --- | --- | --- |
| `pending()` 的 `tail_.load` | `relaxed` | 只能说明「发布水位大致在这」 |
| `size_approx()` 的两个 load | `relaxed` | 只能说明「大致长度」，不可用于正确性判断（approx 是真的） |

对应地，**除了这两条水位之外，本库不负责任何跨线程数据传递**：如果 `T` 内部持有指向别处的指针，
那块内存的发布顺序要调用方自己保证（例如在 `T` 里用 `std::atomic` 或自行加 fence）。

### 3.5 GenMC 反例证据

上面每一条「必须 release / 必须 acquire」的论断都有对应的破坏实验（`formal/genmc/README.md`
第 4 节）。把任一内存序改弱，GenMC 立刻在 `buf_` 上报 `Non-atomic race`：

| 破坏 | 做法 | GenMC 结果 |
| --- | --- | --- |
| B1 / B6 | `flush()` 改 `relaxed` | `Non-atomic race`（生产者写槽 0 与消费者读槽 0 之间没有 HB 边） |
| B2 | 整个删掉 `flush()` | `Assertion violation`（`tail_` 永不前进，消费者什么都看不到） |
| B3 | `prefetch()` 改 `relaxed` | `Non-atomic race` |
| B4 / B5 | `refill()` 改 `relaxed` | `Non-atomic race`（跨轮槽位重用：消费者还在读，生产者已重写） |

B4/B5 的检出条件值得记一笔：`CAP=2 ROUNDS=2` **检不出来**（`refill()` 只被调用一次且此时无竞争），
必须让 `pcursor_` 跨过 `cap` 触发槽位重用。这从反面说明 E2 保护的正是「跨批次复用」这条路径。

---

## 4. 成本模型：如何数原子操作

### 4.1 计数口径

本文的「原子操作次数」统计「落在**共享缓存行**上的 `std::atomic` 操作」：

1. `tail_` / `head_` / `flags_` 的 load、store、RMW；
2. 其中 RMW（`fetch_or`）比 store 更贵，单独标注；
3. **不统计**对线程私有变量的读写（`pcursor_`、`ccursor_` 等），也不统计 `memcpy` 本身。

因此「0 个原子操作」的确切含义是：该调用不触碰任何可能被另一个核同时持有的缓存行。
这是整库的性能前提——实测 `u64` 单元素成本 3.9 ns 中，`memcpy` 只占 0.17 ns，
其余 96% 是同步与缓存行迁移（头文件注释）。

### 4.2 批次成本，而非元素成本

| 形态 | 每 n 个元素的原子操作 | 摊薄到每元素 |
| --- | --- | --- |
| `push` × n + `flush` | 0 + 1 release store | 1/n |
| `write(src, n)` + `flush` | 0（热路径）+ 1 release store | 1/n |
| `reserve` + `commit` + `flush` | 0（热路径）+ 1 release store | 1/n |
| `fill` / `drain` 成对使用 | 每批 1 × E1 + 1 × E2 | 每批 2 次跨核 |
| `prefetch` + `pop` × n + `release` | 1 acquire + 1 release store | 2/n |
| `drain(dst, n)` | 1 acquire + 1 release store | 2/n |

`flush()` 与 `release()` 是**唯一**的两处批次边界。除冷路径上重算窗口的 `refill()` / `peek()`
（各一次 acquire load）之外，元素路径上一次原子操作都没有。

### 4.3 两个反直觉的成本坑

1. **`flush()` 是无条件的 store，不判断游标有没有动。** 因此「`push` 失败（环满）之后顺手 `flush()`」
   会往 `tail_` 写一条与消费者正在轮询的行相同的缓存行，把它从别的核上拽回来。头文件里的实测：
   每个元素从 37 ns 涨到 55 ns（+35%）。失败之后不要 `flush`。
2. **`release()` 反而做了判断。** 只有 `ccursor_ != released_` 时才 store，消费者空转时反复调用
   `release()` 完全不产生原子操作。这意味着「每轮循环末尾无条件 `release()`」是安全且免费的写法。

---

## 5. 配置宏

三个宏都是编译期的，必须在包含头文件**之前**定义。

| 宏 | 默认值 | 作用 | 影响的符号 |
| --- | --- | --- | --- |
| `SPSC_SPATE_SEPARATION` | `__s390x__` 为 256；`__x86_64__` / `_M_X64` / `__aarch64__` / `_M_ARM64` / `__powerpc64__` 为 128；其余为 64 | 缓存行分离粒度（字节） | 类本体的 `alignas`，以及每个状态分组的起始对齐 |
| `SPSC_SPATE_NOINLINE` | MSVC 为 `__declspec(noinline)`；GCC/Clang 为 `__attribute__((noinline))`；否则为空 | 禁止内联 | 只作用于私有冷路径 `refill()`，避免把「重算窗口」的代码挤进 `push` 热路径 |
| `SPSC_SPATE_NO_EXCEPTIONS` | 未定义 | 去掉构造期的抛异常路径 | `spate(size_type)` 在请求容量大到无法向上规整时，由 `throw std::length_error` 改为 `std::abort()` |

`SPSC_SPATE_SEPARATION` 的实际效果：对象内部被切成 6 个互相独立对齐的块——
`cap_/mask_/buf_`、`head_`、`tail_`、`flags_`、生产者组（`pcursor_/plimit_/reserved_`）、
消费者组（`ccursor_/cwindow_/peeked_/released_`）。在 x86-64（默认 128）上实测
`sizeof(spsc::spate<int>) == 768`、`alignof == 128`，正好是 6 × 128。
调小它能省内存，但会让 `head_` 与 `tail_` 落进同一缓存行、彼此冲刷——那正是分离要避免的事。

`SPSC_SPATE_NO_EXCEPTIONS` 只影响容量校验这一处，**不改变** `::operator new` 的失败行为：分配失败时库不做兜底
（通常仍会走到 `std::bad_alloc` 或 `abort`）。实测：`-DSPSC_SPATE_NO_EXCEPTIONS -fno-exceptions` 下用超出
可规整范围的容量构造，进程立即终止，不返回。构建系统里对应 `xmake f --no_exceptions=y`。

---

## 6. 类型与常量

### 6.1 `spsc::spate_size_type`

```cpp
namespace spsc { using spate_size_type = std::size_t; }
```

命名空间级别名，所有游标与容量的类型。它不是模板参数，也不可替换：容量上限就是 `size_t` 的表示范围。

### 6.2 `spate_round_up`

#### `spate_round_up(spate_size_type n)`

**原型**

```cpp
[[nodiscard]] constexpr spate_size_type spate_round_up(spate_size_type n) noexcept;
```

**效果**：把任意请求容量向上取整到**最小的 2 的幂**，且结果不小于 2。
`n < 2` 时返回 `2`；`n` 已是 2 的幂时原样返回。
内部用 `std::bit_ceil`，编译器把它展开成一条 `lzcnt`/`bsr`（O(1)，无循环无分支）。

**为什么下限是 2**：容量 1 时取模退化为恒定索引，无法区分「空」与「满」，
所以不存在「容量 1 也正确」的规整方式。

**参数**：`n` —— 请求的容量（元素个数）。前置条件 `n <= 2^(bits-1)`（`bits = sizeof(size_type) * 8`）；
再大时 `std::bit_ceil` 的结果不可表示，标准规定是 UB（`spate` 构造函数会先拦截这类请求）。

**返回值**：`spate_size_type`。最小的、`>= 2` 的、不小于 `n` 的 2 的幂。

**内存序**：不适用（纯计算）。

**复杂度**：O(1)，0 个原子操作；`constexpr`，可在编译期求值。

**前置条件 / 后置条件**：见上，`n` 不得大到无法规整。无副作用；结果总是满足 `spate_valid_capacity`。

**示例**

```cpp
void demo_round_up() {
    static_assert(spsc::spate_round_up(0) == 2);
    static_assert(spsc::spate_round_up(1) == 2);
    static_assert(spsc::spate_round_up(3) == 4);
    static_assert(spsc::spate_round_up(1000) == 1024);
    static_assert(spsc::spate_round_up(4096) == 4096);
}
```

**另见**：[`spate` 构造函数](#61-explicit-spatesize_type-capacity)、[`capacity`](#104-capacity)、[`spate_valid_capacity`](#63-spate_valid_capacity)。

---

### 6.3 `spate_valid_capacity`

#### `spate_valid_capacity(spate_size_type n)`

**原型**

```cpp
[[nodiscard]] constexpr bool spate_valid_capacity(spate_size_type n) noexcept;
```

**效果**：判断 `n` 是否**已经**是一个规整好的容量：`n >= 2` 且是 2 的幂。

注意它不判断「构造会不会成功」——构造函数现在接受任意容量并自动规整
（见 [`spate_round_up`](#62-spate_round_up)）。这个函数用于校验一个**已存在的**容量值，
例如 `q.capacity()` 的返回值，或用 `static_assert` 检查编译期常量。

**参数**：`n` —— 待检查的容量（元素个数）。无前置条件。

**返回值**：`bool`。`true` 表示 `n` 已经是可直接用作环形缓冲区容量的值。

**内存序**：不适用（纯计算）。

**复杂度**：O(1)，0 个原子操作；`constexpr`。

**前置条件 / 后置条件**：无副作用。

**示例**

```cpp
void demo_valid_capacity() {
    static_assert(spsc::spate_valid_capacity(2));
    static_assert(spsc::spate_valid_capacity(4096));
    static_assert(!spsc::spate_valid_capacity(0));
    static_assert(!spsc::spate_valid_capacity(1));
    static_assert(!spsc::spate_valid_capacity(3));

    // 任意请求都会被规整，构造后的 capacity() 一定满足这个谓词
    spsc::spate<int> q(1000);
    static_assert(spsc::spate_valid_capacity(1024));
    (void)q;
    }
}
```

**另见**：[`spate(size_type capacity)`](#71-spatesize_type-capacity)、[`capacity`](#101-capacity)。

### 6.3 `spate<T>`（类模板）

**原型**

```cpp
namespace spsc {

template <class T>
class alignas(SPSC_SPATE_SEPARATION) spate {
    static_assert(std::is_nothrow_destructible_v<T>,
                  "spsc::spate<T>: T must have a nothrow destructor");
    static_assert(std::is_nothrow_move_constructible_v<T>,
                  "spsc::spate<T>: T must be nothrow move constructible");

public:
    using value_type = T;
    using size_type  = spate_size_type;   // == std::size_t

    explicit spate(size_type capacity);

    // ... 其余成员函数见第 7-10 节；拷贝/移动操作全部 = delete（见下文）
};

} // namespace spsc
```

**模板参数约束**（两个 `static_assert`，不满足即编译失败）：

| 约束 | 要求 | 为什么 |
| --- | --- | --- |
| `std::is_nothrow_destructible_v<T>` | 析构不抛 | 析构函数、`pop()`、`read()`、`copy_out()` 都在 `noexcept` 上下文中销毁元素，抛异常会 `std::terminate` |
| `std::is_nothrow_move_constructible_v<T>` | 移动构造不抛 | `push(T&&)` 在环内 `construct_at` 时做移动构造；失败则环处于半构造状态且无处回滚 |

> 精确一点：`push(const T&)` / `write` / `fill` 对**非 trivially copyable** 的 `T` 走的是**拷贝构造**，
> 而这些函数本身是 `noexcept`。所以这类 `T` 的拷贝构造若抛异常，结果是 `std::terminate`，不是异常传播。
> 需要异常安全时，用 `push(std::move(v))` 并保证移动构造不抛。

**布局与对齐**：

- 类本体的 `alignas(SPSC_SPATE_SEPARATION)`：整个对象按 128（x86-64 默认值）对齐，可安全放在栈、
  堆（`new` / `std::make_unique`）或 `alignas` 修饰的静态存储上。
- 内部再按同一粒度切成 6 个块，避免 `head_` 与 `tail_` 落进同一缓存行（伪共享）。
- 缓冲区 `buf_` 独立分配：`::operator new(sizeof(T) * capacity, std::align_val_t{64})`，
  析构时用匹配的 `::operator delete(buf_, std::align_val_t{64})` 释放。**缓冲区保证 64 字节对齐**，
  与对象布局无关。
- 由此有一条实现边界：若 `alignof(T) > 64`（例如 `alignas(128)` 的载荷），缓冲区的 64 字节对齐
  **不保证**满足 `T` 的对齐要求（严格说是 UB）。这类载荷请自行包一层，或改用 64 字节内对齐的类型。

**特殊成员函数**：

```cpp
spate(const spate&)            = delete;   // 不可拷贝构造
spate& operator=(const spate&) = delete;   // 不可拷贝赋值
spate(spate&&)                 = delete;   // 不可移动构造
spate& operator=(spate&&)      = delete;   // 不可移动赋值
```

不可拷贝不可移动是设计决定：两端持有的是**同一个对象地址**，拷贝或搬移都会让其中一端指向废弃内存。
要共享，用 `std::unique_ptr<spate<T>>`，或者把对象放在两端共同的栈作用域里。

**示例**

```cpp
#include <type_traits>

void demo_aliases() {
    static_assert(std::is_same_v<spsc::spate<int>::value_type, int>);
    static_assert(std::is_same_v<spsc::spate<int>::size_type, std::size_t>);
    static_assert(!std::is_copy_constructible_v<spsc::spate<int>>);
    static_assert(!std::is_move_constructible_v<spsc::spate<int>>);
    static_assert(!std::is_copy_assignable_v<spsc::spate<int>>);
    static_assert(!std::is_move_assignable_v<spsc::spate<int>>);
    static_assert(alignof(spsc::spate<int>) >= 64);
}
```

**另见**：[构造与析构](#7-构造与析构)、[配置宏](#5-配置宏)。

---

## 7. 构造与析构

### 7.1 `spate(size_type capacity)`

**原型**

```cpp
explicit spate(size_type capacity);
```

**效果**（按执行顺序）：

1. 成员初始化：`cap_ = spate_round_up(capacity)`、`mask_ = cap_ - 1`。
2. 溢出检查：若请求量超过 `2^(bits-1)`（`bits = sizeof(size_type) * 8`），`std::bit_ceil` 的结果不可表示
   （标准规定此时是 UB），因此先拦截并 `throw std::length_error(...)`；若定义了 `SPSC_SPATE_NO_EXCEPTIONS`，
   改为 `std::abort()`。
3. 分配缓冲区：`::operator new(sizeof(T) * cap_, std::align_val_t{buf_alignment})`，其中
   `buf_alignment = max(alignof(T), 64)`。此时**不构造**任何元素，`buf_` 指的是未初始化存储。

构造完成后队列为空：`pending() == 0`、`available() == 0`、`empty() == true`、`size_approx() == 0`、
两个关闭标志均为 `false`。

**参数**：`capacity` —— 请求的槽位数（不是字节数）。任意值都接受：会被向上规整到最小的 2 的幂，
且不小于 2（`0`/`1` 都规整为 `2`）。实际容量用 [`capacity()`](#101-capacity) 读取。

**返回值**：不适用（构造函数）。

**异常**：

| 场景 | 行为 |
| --- | --- |
| 请求量大到无法规整，未定义 `SPSC_SPATE_NO_EXCEPTIONS` | 抛 `std::length_error`（`<stdexcept>`），对象未构造 |
| 同上，但定义了 `SPSC_SPATE_NO_EXCEPTIONS` | `std::abort()`，进程立即终止 |
| 内存分配失败 | 由 `::operator new` 决定（通常抛 `std::bad_alloc`）；`SPSC_SPATE_NO_EXCEPTIONS` 不影响这一条 |

**内存序**：不涉及原子操作。对象内三个 `std::atomic` 成员初始化为 0。但**对象被安全交给两条线程之前，
必须由调用方建立自己的 happens-before**：最稳的写法是在线程启动之前构造（`std::thread` 的构造本身
提供必要的同步），或者用 `std::unique_ptr` 在线程启动前传进去。

**复杂度**：O(1) 次分配、O(1) 次容量校验；0 个原子操作。`::operator new` 不做元素初始化，
因此没有 O(capacity) 的构造循环（真实耗时取决于分配器，通常与请求字节数成正比地映射虚拟页）。

**前置条件 / 后置条件**：

 - 前置：无（任意 `capacity` 都会被规整）；若要在两条线程中使用，构造必须发生在两端启动之前。
 - 后置：队列为空；两端都尚未开始；`capacity()` 返回向上规整后的值（`>= 2` 且为 2 的幂）。

**示例**

```cpp
#include <cstddef>
#include <cstdint>
#include <stdexcept>

void demo_construct() {
    spsc::spate<int> q(8);        // 已是 2 的幂：capacity() == 8
    spsc::spate<int> rounded(3);  // 规整为 4，不抛异常
    (void)rounded;

    bool rejected = false;
    try {
        spsc::spate<int> huge(SIZE_MAX);   // 无法规整：抛 length_error
        (void)huge;
    } catch (const std::length_error&) {
        rejected = true;
    }
    (void)rejected;   // 未定义 SPSC_SPATE_NO_EXCEPTIONS 时为 true
}
```

**另见**：[`spate_valid_capacity`](#62-spate_valid_capacity)、[`~spate()`](#72-spate)。

### 7.2 `~spate()`

**原型**

```cpp
~spate();
```

**效果**：

1. 销毁**已构造但尚未被消费**的元素，即半开区间 `[ccursor_, pcursor_)`（用 `& mask_` 折算槽位）。
   已消费区间 `[0, ccursor_)` 的元素在 `pop()` / `read()` 时已被 `std::destroy_at` 销毁，不会二次销毁。
   当 `std::is_trivially_destructible_v<T>` 成立时，这段循环被 `if constexpr` 整个省掉。
2. 用匹配的对齐形式释放缓冲区：`::operator delete(buf_, std::align_val_t{64})`。

两点值得注意：

- **未 `commit` 的 `reserve` 不会留下待销毁元素**（`reserve` 只给出裸存储，不构造任何东西），因此无需清理。
- 若两端还有未取走的数据，析构会**静默销毁**它们：不报错、不计数。需要确认数据已取走，请自行用
  `size_approx()` / `pending()` 检查，或让消费者在 `join` 之前 `drain` 干净。

**参数**：不适用。

**返回值**：不适用。

**内存序**：不适用。析构要求**没有任何线程**仍在访问该对象（见 [2.3](#23-对象生命周期)）。

**复杂度**：`T` 平凡析构时为 O(1)；否则 O(k)，`k = pcursor_ - ccursor_` 是未消费元素数。
0 个原子操作（`ccursor_` / `pcursor_` 都是线程私有成员，此时已无并发）。

**前置条件 / 后置条件**：

- 前置：两条线程都已结束对该对象的全部访问（通常是两次 `join` 之后）。
- 后置：缓冲区里所有已构造元素析构完毕，内存归还。

**示例**

```cpp
#include <string>
#include <utility>

struct Msg {
    std::string s;
    Msg() = default;
    explicit Msg(std::string v) : s(std::move(v)) {}
    Msg(const Msg&) = default;
    Msg(Msg&&) noexcept = default;
    Msg& operator=(const Msg&) = default;
    Msg& operator=(Msg&&) noexcept = default;
    ~Msg() = default;
};

void demo_destructor() {
    {
        spsc::spate<Msg> q(8);
        (void)q.push(Msg("a"));
        (void)q.push(Msg("b"));
        q.flush();
        (void)q.prefetch();   // 看见了，但一个都不取
    }                         // 析构在这里销毁 2 个未消费元素，不是泄漏
}
```

**另见**：[`push`](#81-pushconst-t)、[`pop`](#92-pop)、[`read`](#93-read)。

---

## 8. 生产者接口（仅生产线程可调用）

这一组的每个函数都会推进或读取 `pcursor_` / `plimit_` / `reserved_`（`pending` 还读 `tail_`），
**因此它们全部只能由生产线程调用**。`pending()` 稍显特殊：它只读 `tail_`（原子）和自己的 `pcursor_`，
但消费者线程读 `pcursor_` 依然是 data race，所以它同样归生产侧。

### 8.1 `push(const T&)`

**原型**

```cpp
[[nodiscard]] bool push(const T& v) noexcept;
```

**效果**：把 `v` **拷贝构造**进环内下一个槽位。

1. 若写窗口已耗尽（`pcursor_ == plimit_`），先跑冷路径 `refill()`：`head = head_.load(acquire)`，
   若 `pcursor_ - head >= cap_` 则环满，立即返回 `false`；否则 `plimit_ = head + cap_`。
2. `std::construct_at(buf_ + (pcursor_ & mask_), v)`，然后 `++pcursor_`。

本函数**不发布**：`tail_` 一动不动，所以消费者看不到这个元素，直到 [`flush()`](#87-flush)。

**参数**

| 名 | 类型 | 含义 | 前置条件 |
| --- | --- | --- | --- |
| `v` | `const T&` | 被拷贝构造进环的对象 | 生命周期覆盖整个调用；`T` 的拷贝构造不得抛异常（函数是 `noexcept`，抛出即 `std::terminate`） |

**返回值**：`bool`。

- `true`：元素已构造，`pcursor_` 前进 1（**未发布**）。
- `false`：环满。`buf_`、`pcursor_`、`plimit_`、`tail_` 全部保持原样。不阻塞、不自旋、不等待。

**内存序**

- 热路径（窗口未耗尽）：**0 个原子操作**，不产生也不消耗任何 happens-before 边。
- 冷路径：`refill()` 一次 `head_.load(acquire)`，消费消费者 [`release()`](#97-release) 的 E2 边，
  从而保证「被回收的槽」对本次写入可见（这是不覆盖正在被读的槽的前提）。
- 本函数**不产生 E1 边**；发布是 [`flush()`](#87-flush) 的职责。

**复杂度**：O(1) 时间（一次拷贝构造 + 一次位与下标）；0 或 1 个原子操作。

**前置条件 / 后置条件**

- 前置：仅生产线程；`T` 的拷贝构造不抛。
- 后置：成功时 `pending()` 增 1，`size_approx()` 不变（因为还没 flush）。

**示例**

```cpp
void demo_push_lvalue() {
    spsc::spate<int> q(8);
    int v = 42;
    const bool ok = q.push(v);   // 拷贝构造进环；消费者此时看不到
    q.flush();                   // 一次 release store 之后才可见
    (void)ok;
}
```

**另见**：[`push(T&&)`](#82-pusht)、[`write`](#83-write)、[`flush`](#87-flush)、[`pending`](#89-pending)。

### 8.2 `push(T&&)`

**原型**

```cpp
[[nodiscard]] bool push(T&& v) noexcept;
```

**效果**：与 [`push(const T&)`](#81-pushconst-t) 完全相同，唯一区别是用 `std::move(v)` **移动构造**进环。
这是非平凡类型（例如含 `std::string` 的载荷）的推荐重载，也是唯一被 `static_assert` 直接保证
「不会因构造抛异常而中止」的路径。

**参数**

| 名 | 类型 | 含义 | 前置条件 |
| --- | --- | --- | --- |
| `v` | `T&&` | 被移动构造进环的对象 | 调用后处于「已移动」状态，不要再用其值 |

**返回值**：`bool`，`true` 已构造 / `false` 环满（状态不变）。

**内存序**：与 [`push(const T&)`](#81-pushconst-t) 相同。热路径 0 个原子操作；冷路径 1 次 acquire load；不发布。

**复杂度**：O(1)，0 或 1 个原子操作。

**前置条件 / 后置条件**：仅生产线程；`T` 的移动构造必须 `noexcept`（类模板的 `static_assert` 强制）。

**示例**

```cpp
#include <string>

void demo_push_rvalue() {
    spsc::spate<std::string> q(4);
    const bool ok = q.push(std::string("hello"));   // 移动构造进环
    q.flush();
    (void)ok;
}
```

**另见**：[`push(const T&)`](#81-pushconst-t)、[`fill`](#84-fill)。

### 8.3 `write`

**原型**

```cpp
size_type write(const T* src, size_type n) noexcept;
```

**效果**：从 `src` 批量写入最多 `n` 个元素，返回实际写入数量。仍然**不发布**。

1. `n == 0` 立即返回 0：不触碰任何状态，不调用 `refill()`，也不读 `src`。
2. 快路径：若 `n <= plimit_ - pcursor_`，一次 `copy_in(src, n)` + `pcursor_ += n`，返回 `n`。
   绝大多数批次都走这条路（0 个原子操作）。
3. 慢路径：循环「窗口耗尽就 `refill()`」；每次取 `room = plimit_ - pcursor_`、
   `k = min(n - done, room)`、`copy_in`、`pcursor_ += k`；`refill()` 失败（环满）则跳出，返回 `done`。

`copy_in`（私有）负责回绕：`idx = pcursor_ & mask_`，先拷 `first = min(cap_ - idx, k)` 个到缓冲区尾，
余下的从 `buf_` 起点继续。`T` 是 trivially copyable 时用两段 `memcpy`，否则逐个 `std::construct_at`。

**参数**

| 名 | 类型 | 含义 | 前置条件 |
| --- | --- | --- | --- |
| `src` | `const T*` | 源数组（连续） | 至少 `n` 个有效元素；`n == 0` 时可为 `nullptr` |
| `n` | `size_type` | 期望写入数量 | 无 |

**返回值**：`size_type`，取值 `0 .. min(n, 当前可用空位数)`。

- 等于 `n`：全部写入。
- 小于 `n`：环满，只写了一部分（写满为止）。
- `0`：一个都没写（`n == 0`，或环满）。此时**不要**调用 `flush()`（见 [4.3](#43-两个反直觉的成本坑)）。

**内存序**：热路径 0 个原子操作；每次 `refill()` 一次 `head_.load(acquire)`（E2）。不发布。

**复杂度**：O(k) 次构造/拷贝（`k` 为实际写入数），最多 `⌈n / cap⌉ + 1` 次 `refill()`。
原子操作：0（热路径）或 `⌈n / cap⌉ + 1`（次 acquire load）。

**前置条件 / 后置条件**：

- 前置：仅生产线程；`src` 与环不重叠。
- 后置：成功写入的部分已构造，`pending()` 增加 `k`；未写入的部分在 `src` 里保持原样（库不移动 `src`）。

**示例**

```cpp
#include <cstddef>

void demo_write() {
    spsc::spate<int> q(8);
    const int src[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    const std::size_t k = q.write(src, 8);    // 8：全部写入，仍未发布
    q.flush();
    const std::size_t k2 = q.write(src, 1);   // 0：环满
    (void)k; (void)k2;
}
```

**另见**：[`fill`](#84-fill)、[`push(const T&)`](#81-pushconst-t)、[`flush`](#87-flush)。

### 8.4 `fill`

**原型**

```cpp
size_type fill(const T* src, size_type n) noexcept;
```

**效果**：`write(src, n)`；**仅当返回值 `k != 0` 时**再 `flush()`。返回 `k`。这是吞吐场景的常规形态——
一条调用完成「写 + 发布」，省掉一次分支。

`k == 0` 时**不 flush** 是本函数刻意的优化：环满时再写一次 `tail_` 只会把消费者正在轮询的缓存行
拽回来（实测每个元素 +35%）。

**参数**：同 [`write`](#83-write)。`n == 0` 时 `src` 可为 `nullptr`。

**返回值**：`size_type`，与 `write` 完全一致（`0 .. capacity`）。

**内存序**：`write` 的全部（0 原子或若干 acquire load）**加上** `k != 0` 时的 1 次 release store（E1）。

**复杂度**：同 `write`；原子操作 = `write` 的次数 + （`k != 0` 时 1）。

**前置条件 / 后置条件**：仅生产线程。后置：返回的 `k` 个元素**对消费者可见**（这是与 `write` 的唯一区别）。

**示例**

```cpp
#include <cstddef>

void demo_fill() {
    spsc::spate<int> q(8);
    const int src[3] = {7, 8, 9};
    const std::size_t k = q.fill(src, 3);       // 3：写 + 发布，一次调用
    const std::size_t k2 = q.fill(nullptr, 0);  // 0：k == 0，不 flush
    (void)k; (void)k2;
}
```

**另见**：[`write`](#83-write)、[`flush`](#87-flush)、[`drain`](#94-drain)。

### 8.5 `reserve`

**原型**

```cpp
[[nodiscard]] T* reserve(size_type n, size_type& out_n) noexcept
    requires std::is_trivially_copyable_v<T>;
```

**效果**：零拷贝写窗口。生产者直接写进环形缓冲区，省掉一次 `memcpy`。步骤：

1. 若窗口已耗尽且 `refill()` 失败，`out_n = 0`，返回 `nullptr`。
2. `room = plimit_ - pcursor_`；`n = min(n, room)`。
3. `idx = pcursor_ & mask_`，`contig = cap_ - idx`（到缓冲区末尾的连续长度）；`n = min(n, contig)`。
4. `out_n = n`；`reserved_ = n`；返回 `n ? buf_ + idx : nullptr`。

返回的区间**永远不跨越缓冲区末尾**：回绕的代价是多一次往返，而不是一次分裂拷贝。
这也是 GenMC 验证过的正确性前提（`SPATE_BUG_NO_TRUNCATE` 反例：不截断就报 `Non-atomic race`）。

**参数**

| 名 | 类型 | 含义 | 前置条件 |
| --- | --- | --- | --- |
| `n` | `size_type` | 期望预留的元素数 | 无（可以大于容量，会被截断） |
| `out_n` | `size_type&` | 输出：实际可写长度 | 必须是非 `const` 左值 |

**返回值**：`T*`。当且仅当 `out_n == 0` 时返回 `nullptr`；否则指向环内一段连续、可写 `out_n` 个 `T` 的存储。

指针在下一次 `commit()` 之前有效；`commit()` 之后该区间已属于「已构造」，不应再写。

**内存序**：热路径 0 个原子操作；冷路径 1 次 `head_.load(acquire)`（E2）。**不发布**，也不构造任何元素。

**复杂度**：O(1) 时间、**0 次元素构造/拷贝**（这正是它相对 `write` 快的原因：实测 `u64` 1.9x、
64 字节 1.5x、128 字节 1.2x）。原子操作 0 或 1。

**前置条件 / 后置条件**：

- 前置：`T` 必须 trivially copyable（由 `requires` 强制，非平凡类型编译期不可见该重载）；仅生产线程。
- 前置：一次 `reserve` 只能配一次 [`commit`](#86-commit)；下一次 `reserve` 会**覆盖** `reserved_`，
  所以「reserve 了不 commit」不会泄漏空间（`pcursor_` 没动），但会丢掉那次窗口。
- 后置：`reserved_ == out_n`；`pcursor_` **不变**（要等 `commit`）。

**示例**

```cpp
#include <cstddef>
#include <cstdint>

void demo_reserve() {
    spsc::spate<std::uint64_t> q(1024);
    std::size_t n = 0;
    std::uint64_t* p = q.reserve(256, n);
    if (p != nullptr) {   // nullptr 等价于 n == 0
        for (std::size_t i = 0; i < n; ++i) p[i] = i;
        q.commit(n);      // 推进 pcursor_，仍然不发布
        q.flush();
    }
}
```

**另见**：[`commit`](#86-commit)、[`peek`](#95-peek)、[`write`](#83-write)。

### 8.6 `commit`

**原型**

```cpp
void commit(size_type k) noexcept
    requires std::is_trivially_copyable_v<T>;
```

**效果**：确认「我往 `reserve()` 给出的窗口里写了 `k` 个元素」，推进生产者游标。
具体是 `assert(k <= reserved_)`（`<cassert>`，`NDEBUG` 下被移除）、`reserved_ = 0`、`pcursor_ += k`。
**不发布**，仍需 [`flush()`](#87-flush)。

**参数**

| 名 | 类型 | 含义 | 前置条件 |
| --- | --- | --- | --- |
| `k` | `size_type` | 实际写入的元素数 | `0 <= k <= 上次 reserve() 返回的 out_n` |

**返回值**：无。

**内存序**：0 个原子操作，不产生任何 happens-before 边。

**复杂度**：O(1)，0 个原子操作。

**前置条件 / 后置条件**：

- 前置：必须紧跟在一次 [`reserve`](#85-reserve) 之后；一次 `reserve` 只允许一次 `commit`
  （第二次 `commit(k > 0)` 时 `reserved_` 已经是 0，断言会拦住）。
- 后置：`pcursor_ += k`，`reserved_ = 0`；这 `k` 个元素已构造、未发布。
- **`NDEBUG` 下没有断言**：`k > out_n` 会把 `pcursor_` 推过 `plimit_`，破坏「窗口」不变式，
  进而破坏满判与覆盖保护。断言不是可选的保险，是 debug 期唯一的护栏。

**示例**

```cpp
#include <cstddef>

void demo_commit() {
    spsc::spate<int> q(8);
    std::size_t n = 0;
    int* p = q.reserve(4, n);   // n == 4
    for (std::size_t i = 0; i < n; ++i) p[i] = static_cast<int>(i);
    q.commit(n);                // pcursor_ += 4
    q.commit(0);                // k == 0 合法，等价于空操作
    q.flush();
}
```

**另见**：[`reserve`](#85-reserve)、[`advance`](#96-advance)、[`flush`](#87-flush)。

### 8.7 `flush`

**原型**

```cpp
void flush() noexcept;
```

**效果**：`tail_.store(pcursor_, std::memory_order_release)`。把「已写到哪」这一步发布出去，
是队列**唯一的发布点**。**无条件** store：不判断游标有没有动（这与 `release()` 不同）。

**参数**：无。

**返回值**：无。

**内存序**：**1 次 release store，产生 E1 边**。在本函数之前（程序序）对 `buf_` 的全部写入，
happens-before 任何 acquire 读到这个 `tail_` 值的 `prefetch()` / `drain()` / `peek()`，
从而 happens-before 消费者随后对这些元素的读取与 `destroy_at`。这是把「写元素」与「发布索引」连接起来
的唯一手段（GenMC 的 B1/B6 反例：改成 `relaxed` 立即报 `Non-atomic race`）。

**复杂度**：O(1)，**1 个原子操作**（release store）。

**前置条件 / 后置条件**：

- 前置：仅生产线程。**只在确实有新数据时调用**：在对满的 `push` / `write` 失败之后顺手 `flush()`，
  会白白冲刷 `tail_` 这条消费者正在轮询的缓存行，实测每元素 37 ns → 55 ns（+35%）。
- 后置：`pending() == 0`；`prefetch()` 从现在起能看到本次写入的全部元素。
- 重复调用幂等（写入同一个值，只是多一次 store）。

**示例**

```cpp
#include <cstddef>

void demo_flush() {
    spsc::spate<int> q(8);
    const int src[2] = {1, 2};
    if (q.write(src, 2) != 0) {   // 只有真的写了才发布
        q.flush();                // 一次 release store
    }
}
```

**另见**：[`release`](#97-release)、[`push(const T&)`](#81-pushconst-t)、[`pending`](#89-pending)、
[3. 内存模型](#3-内存模型与-happens-before)。

### 8.8 `close`

**原型**

```cpp
void close() noexcept;
```

**效果**：`flush()`，然后 `flags_.fetch_or(kProducerClosed, std::memory_order_release)`。
告诉消费者「生产者不会再发布新数据了」，让消费者可以自然退出。

**参数**：无。**返回值**：无。

**内存序**：**1 次 release store（来自 `flush`）+ 1 次 release RMW（`fetch_or`）**。
RMW 产生 E3 边：`producer_closed()` 的 acquire load 一定能读到该位，并读到 `close()` 之前的一切写入。

**复杂度**：O(1)，**2 个原子操作**。

**前置条件 / 后置条件**：

- 前置：仅生产线程。
- 后置：`producer_closed() == true`；本次 `close` 之前写入但未发布的数据**已发布**（因为先 `flush`）。
- 幂等、粘性：重复 `close()` 不会报错，也不会清位；两个标志互相独立。
- **不影响数据通路**：`close()` 之后 `push` 仍然可以成功（库不检查标志），
  消费者也仍然可以读走已发布的数据——包括关闭之后队列里剩下的全部数据。

**示例**

```cpp
#include <cstddef>
#include <thread>

void demo_close() {
    spsc::spate<int> q(8);
    (void)q.push(1);
    q.close();                       // 先 flush，再置位
    const bool closed = q.producer_closed();   // true
    const std::size_t n = q.prefetch();        // 1：close 隐含 flush
    (void)closed; (void)n;
}
```

**另见**：[`close_from_consumer`](#98-close_from_consumer)、[`producer_closed`](#104-producer_closed)、
[`flush`](#87-flush)。

### 8.9 `pending`

**原型**

```cpp
[[nodiscard]] size_type pending() const noexcept;
```

**效果**：返回 `pcursor_ - tail_.load(std::memory_order_relaxed)`，即「已写进环但尚未 `flush` 的元素数」。

**参数**：无。

**返回值**：`size_type`，`0 .. (已构造未消费元素数)`。刚好 `flush` 过则为 0。

**内存序**：**1 次 relaxed load**，不建立 happens-before。它读到的是 `tail_` 的某个可能过时的值，
因此结果只能用于观测（例如调试时判断「是不是忘了 flush」），不能用于正确性判断。

**复杂度**：O(1)，**1 个原子操作**（relaxed load）。

**前置条件 / 后置条件**：仅生产线程（它读私有的 `pcursor_`）。无副作用。

**示例**

```cpp
#include <cstddef>

void demo_pending() {
    spsc::spate<int> q(8);
    (void)q.push(1);
    (void)q.push(2);
    const std::size_t n = q.pending();   // 2：已写未发布
    q.flush();
    const std::size_t m = q.pending();   // 0
    (void)n; (void)m;
}
```

**另见**：[`size_approx`](#106-size_approx)、[`flush`](#87-flush)。

---

## 9. 消费者接口（仅消费线程可调用）

这一组的函数推进或读取 `ccursor_` / `cwindow_` / `peeked_` / `released_`，**只能由消费线程调用**。
其中会触碰共享缓存的只有三处：`prefetch`（读 `tail_`）、`peek`（仅在窗口耗尽时读 `tail_`）、
`release`（仅在游标前进时写 `head_`）；`drain` 把前两者与 `release` 合在一起。其余全是线程私有访问。

### 9.1 `prefetch`

**原型**

```cpp
size_type prefetch() noexcept;
```

**效果**：`cwindow_ = tail_.load(std::memory_order_acquire)`，然后返回 `cwindow_ - ccursor_`。
这是队列**唯一的开窗原语**：它把「生产者发布了多少」这一水位取进消费者私有变量。

注意返回值的含义是**窗口剩余可读数**，不是「本次新增数」。因为 `ccursor_` 未被改动，
先前已开窗口里没读完的部分仍然算在里面。`tail_` 单调不减，所以窗口只会扩大（在 `ccursor_` 不动的前提下）。

**参数**：无。

**返回值**：`size_type`，本次窗口内可读元素数（`0 .. capacity`）。0 表示没有已发布且未读的数据。

**内存序**：**1 次 acquire load，消费 E1 边**。这次 acquire 使得生产者 `flush()` 之前（程序序）写的
全部 `buf_` 内容对本线程可见——这是消费者能安全读取元素的前提。

**复杂度**：O(1)，**1 个原子操作**。

**前置条件 / 后置条件**：

- 前置：仅消费线程。
- 后置：窗口变为 `[ccursor_, cwindow_)`。**不归还任何空间**（要 `release()`），也不移动 `ccursor_`。
- 窗口是快照：之后再 `flush` 也不会扩大本次窗口（I2），必须再调一次 `prefetch`（或 `drain`）。

**示例**

```cpp
#include <cstddef>

void demo_prefetch() {
    spsc::spate<int> q(8);
    const int src[2] = {1, 2};
    (void)q.fill(src, 2);

    const std::size_t n = q.prefetch();   // 2，同时打开窗口
    int v = 0;
    while (q.pop(v)) { }                  // 零原子地把窗口读空
    const std::size_t m = q.prefetch();   // 0：没有新数据
    q.release();
    (void)n; (void)m;
}
```

**另见**：[`pop`](#92-pop)、[`read`](#93-read)、[`drain`](#94-drain)、[`release`](#97-release)。

### 9.2 `pop`

**原型**

```cpp
[[nodiscard]] bool pop(T& out) noexcept;
```

**效果**：从**已打开的窗口**里取一个元素。

1. `ccursor_ == cwindow_` → 返回 `false`，**不改动 `out`**。
2. 否则 `p = buf_ + (ccursor_ & mask_)`，
   `out = std::move(*p)`（当 `T` 是 nothrow move assignable 时）或 `out = *p`（否则），
   然后 `std::destroy_at(p)`、`++ccursor_`、返回 `true`。

**参数**

| 名 | 类型 | 含义 | 前置条件 |
| --- | --- | --- | --- |
| `out` | `T&` | 接收元素的目标对象 | 必须可移动赋值或可拷贝赋值；失败时不会被修改 |

**返回值**：`bool`。`true` 取到一个并已从环内销毁；`false` 窗口已空（不阻塞、不自旋）。

**内存序**：**0 个原子操作**。可见性由 `prefetch()` 的 acquire 预先建立；`pop` 只是顺着那条边读。

**复杂度**：O(1)，**0 个原子操作**（一次移动/拷贝赋值 + 一次 `destroy_at`）。

**前置条件 / 后置条件**：

- 前置：仅消费线程；元素必须已在窗口内（即已被 `flush` 且已 `prefetch`）。
- 后置：该槽内的对象已被销毁（对非平凡类型时这一点很重要：所有权此刻转到 `out`）；
  `ccursor_` 前进 1；**空间仍归消费者**，生产者要等 `release()` 才能复用。
- 不要用 `pop` 去探测「环里有没有数据」——它只认窗口，见 [3.3 保证 2](#33-由此得到的四条保证)。

**示例**

```cpp
void demo_pop() {
    spsc::spate<int> q(8);
    const int src[2] = {1, 2};
    (void)q.fill(src, 2);
    (void)q.prefetch();     // 必须先开窗

    int v = 0;
    while (q.pop(v)) {      // 0 个原子操作
        // 使用 v
    }

    int untouched = 99;
    (void)q.pop(untouched); // false，且 untouched 仍是 99
    q.release();
}
```

**另见**：[`prefetch`](#91-prefetch)、[`read`](#93-read)、[`release`](#97-release)、[`drain`](#94-drain)。

### 9.3 `read`

**原型**

```cpp
size_type read(T* dst, size_type n) noexcept;
```

**效果**：从**已打开的窗口**批量读出，返回实际拷贝数量。

1. `avail = cwindow_ - ccursor_`。
2. 若 `n <= avail`：`n == 0` 直接返回 0（不消耗窗口）；否则 `copy_out(dst, n)`、`ccursor_ += n`、返回 `n`。
3. 否则若 `avail == 0` 返回 0；再否则 `copy_out(dst, avail)`、`ccursor_ += avail`、返回 `avail`。

`copy_out`（私有）与 `copy_in` 对称地处理回绕；非平凡类型逐个「移动/拷贝赋值 + `destroy_at`」。

**参数**

| 名 | 类型 | 含义 | 前置条件 |
| --- | --- | --- | --- |
| `dst` | `T*` | 目标数组 | 至少 `min(n, avail)` 个可写元素；`n == 0` 时可为 `nullptr` |
| `n` | `size_type` | 期望读取数量 | 无 |

**返回值**：`size_type`，`0 .. min(n, 窗口剩余)`。

**内存序**：**0 个原子操作**，不建立也不消耗同步边（可见性来自之前的 `prefetch`）。

**复杂度**：O(k) 次赋值/析构，**0 个原子操作**。

**前置条件 / 后置条件**：

- 前置：仅消费线程；**必须先 `prefetch()`**，`read` 自己不开窗。没有开窗时它永远返回 0。
- 后置：读走的元素已从环内销毁；`ccursor_` 前进 `k`；空间仍未归还（需 `release`）。

**示例**

```cpp
#include <cstddef>

void demo_read() {
    spsc::spate<int> q(8);
    const int src[3] = {1, 2, 3};
    (void)q.fill(src, 3);

    (void)q.prefetch();                     // read 不会自己开窗
    int dst[8] = {};
    const std::size_t k = q.read(dst, 8);   // 3：只给到窗口里的 3 个
    q.release();
    (void)k;
}
```

**另见**：[`prefetch`](#91-prefetch)、[`drain`](#94-drain)、[`pop`](#92-pop)、[`fill`](#84-fill)。

### 9.4 `drain`

**原型**

```cpp
size_type drain(T* dst, size_type n) noexcept;
```

**效果**：`prefetch()` + `read(dst, n)` + `release()` 的合并形式。每个批次只付 1 次 acquire load
和 1 次 release store。步骤：

1. `cwindow_ = tail_.load(acquire)` —— **无条件重读**，即使当前窗口还开着。
2. `avail = cwindow_ - ccursor_`；若 `avail == 0`，**仍调用 `release()`**，然后返回 0。
3. 否则 `k = min(n, avail)`、`copy_out(dst, k)`、`ccursor_ += k`、`release()`、返回 `k`。

第 2 步里「空窗口也 release」不是可省略的细节，而是等价式的一部分：否则混用 `pop` 与 `drain` 时，
早已 `pop` 掉的位置要等一次显式 `release()` 才回收。这个不一致由 GenMC 建模 + gtest 发现并修复
（用例 `Bulk.DrainOnEmptyStillReleasesEarlierPops`）。

**参数**：同 [`read`](#93-read)。**返回值**：`size_type`，本次取走的元素数（`0 .. min(n, 可用数)`）。

**内存序**：**1 次 acquire load（E1）+ 0 或 1 次 release store（E2）**。
第二次为 0 的情形是「游标没动」，由 `release()` 内部的判断跳过。

**复杂度**：O(k) 次赋值/析构；**1 或 2 个原子操作**。

**前置条件 / 后置条件**：

- 前置：仅消费线程。不需要先 `prefetch`（它就是 `prefetch`）。
- 后置：取走的元素已销毁；`head_` 已推进到 `ccursor_`（本次确有消费时），生产者可复用这些槽位。
- 与 `read` 的关键差别：`drain` 会重新读 `tail_`，因此能一次拿到「上次 `prefetch` 之后生产者新 flush」
  的数据（用例 `Bulk.DrainPicksUpDataFlushedAfterPrefetch`）。

**示例**

```cpp
#include <cstddef>
#include <cstdint>
#include <vector>

void demo_drain() {
    spsc::spate<std::uint64_t> q(64);
    const std::uint64_t src[4] = {1, 2, 3, 4};
    (void)q.fill(src, 4);

    std::vector<std::uint64_t> dst(16, 0);
    const std::size_t k = q.drain(dst.data(), dst.size());   // 4，并且已完成 release
    (void)k;
}
```

**另见**：[`prefetch`](#91-prefetch)、[`read`](#93-read)、[`release`](#97-release)、[`fill`](#84-fill)。

### 9.5 `peek`

**原型**

```cpp
[[nodiscard]] const T* peek(size_type& out_n) noexcept
    requires std::is_trivially_copyable_v<T>;
```

**效果**：零拷贝读窗口。消费者直接在环缓冲区内原地读，省掉一次 `memcpy`。步骤：

1. 若 `ccursor_ == cwindow_`（当前窗口已耗尽），`cwindow_ = tail_.load(acquire)`；若仍相等，
   `out_n = 0`、返回 `nullptr`。
2. `avail = cwindow_ - ccursor_`；`idx = ccursor_ & mask_`；`contig = cap_ - idx`；
   `avail = min(avail, contig)`。
3. `out_n = avail`；`peeked_ = avail`；返回 `avail ? buf_ + idx : nullptr`。

**只在窗口耗尽时才重读 `tail_`** —— 这是 I2（窗口快照）在零拷贝路径上的体现：已开窗时 `peek` 不会
因为生产者又 `flush` 了而变大。连续两次 `peek` 返回同一指针、同样长度，且**不消耗窗口**。

返回区间同样**不跨越缓冲区末尾**（回绕时分两次 `peek`/`advance`）。

**参数**

| 名 | 类型 | 含义 | 前置条件 |
| --- | --- | --- | --- |
| `out_n` | `size_type&` | 输出：本次可读的连续元素数 | 必须是非 `const` 左值 |

**返回值**：`const T*`。当且仅当 `out_n == 0` 时返回 `nullptr`。指针在下一次 `advance()` / `release()`
之前有效；读取超过 `out_n` 个元素是 UB。

**内存序**：**0 或 1 次 acquire load**（仅当窗口耗尽时才读 `tail_`），消费 E1。

**复杂度**：O(1)，**0 或 1 个原子操作**，不构造也不销毁任何元素。

**前置条件 / 后置条件**：

- 前置：`T` 必须 trivially copyable（由 `requires` 强制）；仅消费线程。
- 前置：必须与 [`advance`](#96-advance) 配对，一次 `peek` 对应一次 `advance`。
- 后置：`peeked_ == out_n`；`ccursor_` **不变**（要等 `advance`）。

**示例**

```cpp
#include <cstddef>

void demo_peek() {
    spsc::spate<int> q(8);
    const int src[3] = {1, 2, 3};
    (void)q.fill(src, 3);

    std::size_t n = 0;
    const int* p = q.peek(n);   // 开窗（若窗口已耗尽）
    if (p != nullptr) {
        for (std::size_t i = 0; i < n; ++i) {
            const int v = p[i];   // 原地读，零 memcpy
            (void)v;
        }
        q.advance(n);             // 推进 ccursor_，仍未归还空间
        q.release();
    }
}
```

**另见**：[`advance`](#96-advance)、[`reserve`](#85-reserve)、[`prefetch`](#91-prefetch)。

### 9.6 `advance`

**原型**

```cpp
void advance(size_type k) noexcept
    requires std::is_trivially_copyable_v<T>;
```

**效果**：确认「我从 `peek()` 给出的窗口里消费了 `k` 个元素」。具体是 `assert(k <= peeked_)`、
`peeked_ = 0`、`ccursor_ += k`。**不归还空间**，仍需 [`release()`](#97-release)。

**参数**

| 名 | 类型 | 含义 | 前置条件 |
| --- | --- | --- | --- |
| `k` | `size_type` | 实际消费的元素数 | `0 <= k <= 上次 peek() 返回的 out_n` |

**返回值**：无。

**内存序**：**0 个原子操作**，不产生任何 happens-before 边。

**复杂度**：O(1)，**0 个原子操作**。

**前置条件 / 后置条件**：

- 前置：必须紧跟在一次 [`peek`](#95-peek) 之后；一次 `peek` 只允许一次 `advance`。
- 后置：`ccursor_ += k`，`peeked_ = 0`；这 `k` 个槽位仍在消费者手里，要 `release()` 才回给生产者。
- **`NDEBUG` 下没有断言**：`k > out_n` 会让 `ccursor_` 越过 `cwindow_`，随后 `cwindow_ - ccursor_` 的
  无符号减法会回绕成一个巨大的值，`read` / `pop` 会跑飞。

**示例**

```cpp
#include <cstddef>

void demo_advance() {
    spsc::spate<int> q(4);
    const int src[4] = {1, 2, 3, 4};
    (void)q.fill(src, 4);

    std::size_t n = 0;
    const int* p = q.peek(n);
    if (p != nullptr) {
        q.advance(n);            // ccursor_ += n，但空间还没归还
        (void)q.push(9);         // false：还没 release，环仍满
        q.release();
        (void)q.push(9);         // true：槽位已回收
    }
}
```

**另见**：[`peek`](#95-peek)、[`commit`](#86-commit)、[`release`](#97-release)。

### 9.7 `release`

**原型**

```cpp
void release() noexcept;
```

**效果**：

```cpp
if (ccursor_ != released_) {
    head_.store(ccursor_, std::memory_order_release);
    released_ = ccursor_;
}
```

把「消费者已经用到哪」交还给生产者。**只有游标真的前进时才写** `head_`——消费者空转时反复调用
`release()` 完全不产生原子操作，避免不断冲刷生产者正在读的缓存行、拖慢它的 `refill()`。

**参数**：无。**返回值**：无。

**内存序**：**0 或 1 次 release store，产生 E2 边**。本次 `release` 之前消费者对这些槽的读取与
`destroy_at` happens-before 生产者 `refill()` 里 acquire 到该 `head_` 值之后对这些槽的任何写入。
没有这条边，生产者就会在消费者还在读的时候重写槽位（GenMC 的 B4/B5 反例）。

**复杂度**：O(1)，**0 或 1 个原子操作**。

**前置条件 / 后置条件**：

- 前置：仅消费线程。
- 后置：`head_ == ccursor_`；生产者下次 `refill()` 之后可以复用 `[0, ccursor_)` 里的槽位。
- 可重复调用，只有第一次（游标有变化时）会真的 store。
- 零拷贝路径（`peek` + `advance`）同样要 `release()` 才归还空间；`drain` 已内置。

**示例**

```cpp
void demo_release() {
    spsc::spate<int> q(4);
    const int src[4] = {1, 2, 3, 4};
    (void)q.fill(src, 4);

    (void)q.prefetch();
    int v = 0;
    while (q.pop(v)) { }

    q.release();            // 一次 release store：归还 4 个槽
    q.release();            // 游标没动：0 个原子操作
    (void)q.push(9);        // 现在写得进去
}
```

**另见**：[`flush`](#87-flush)、[`drain`](#94-drain)、[`close_from_consumer`](#98-close_from_consumer)、
[3. 内存模型](#3-内存模型与-happens-before)。

### 9.8 `close_from_consumer`

**原型**

```cpp
void close_from_consumer() noexcept;
```

**效果**：`flags_.fetch_or(kConsumerClosed, std::memory_order_release)`。告诉生产者「消费者不会再取数据」。

**参数**：无。**返回值**：无。

**内存序**：**1 次 release RMW**，产生 E3 边；`consumer_closed()` 的 acquire load 一定能读到该位。

**复杂度**：O(1)，**1 个原子操作**（`lock or` 级别的 RMW，比 store 贵）。

**前置条件 / 后置条件**：

- 前置：仅消费线程。
- 后置：`consumer_closed() == true`；幂等、粘性；与 `producer_closed()` 互相独立。
- **不动数据通路**：它不 flush、不 release、不阻止生产者继续 `push`（用例
  `Close.ConsumerCloseDoesNotAffectProducerPath`）。要给生产者腾空间，仍须显式 `release()`。

**示例**

```cpp
void demo_close_from_consumer() {
    spsc::spate<int> q(4);
    q.close_from_consumer();

    const bool closed = q.consumer_closed();    // true
    const bool pclosed = q.producer_closed();   // false：两个标志独立

    (void)q.push(1);   // 仍可写：关闭标志不拦数据通路
    q.flush();
    (void)closed; (void)pclosed;
}
```

**另见**：[`close`](#88-close)、[`consumer_closed`](#105-consumer_closed)、[`release`](#97-release)。

---

## 10. 共享查询

这一组容易被误读：它们的名字都像「队列的全局状态」，但**只有 `capacity` / `producer_closed` /
`consumer_closed` / `size_approx` 是真正可以从任意线程调用的**。`empty()` 与 `available()` 读的是
消费者的私有游标，只能由消费线程调用（见 [2.1](#21-角色划分)）。

### 10.1 `capacity`

**原型**

```cpp
[[nodiscard]] size_type capacity() const noexcept;
```

**效果**：返回向上规整后的容量 `cap_`（构造参数向上取整到 2 的幂，下限 2）。

**参数**：无。**返回值**：`size_type`，等于构造参数向上规整到的 2 的幂（`>= 2`）。

**内存序**：不适用。**0 个原子操作**（`cap_` 构造后不再改变，读它不涉及跨线程通信）。

**复杂度**：O(1)，0 个原子操作。

**前置条件 / 后置条件**：无。构造完成后任意线程可调用。

**示例**

```cpp
#include <cstddef>

void demo_capacity() {
    spsc::spate<int> q(4096);
    const std::size_t cap = q.capacity();   // 4096
    (void)cap;
}
```

**另见**：[`spate(size_type capacity)`](#71-spatesize_type-capacity)、[`size_approx`](#106-size_approx)。

### 10.2 `empty`

**原型**

```cpp
[[nodiscard]] bool empty() const noexcept;
```

**效果**：返回 `ccursor_ == cwindow_`，即**当前窗口是否已被读尽**。

**参数**：无。**返回值**：`bool`。窗口里还有未读元素时为 `false`，否则为 `true`。

**内存序**：不适用。**0 个原子操作**（读两个消费者私有成员）。

**复杂度**：O(1)，0 个原子操作。

**前置条件 / 后置条件**：**仅消费线程**（读非原子的 `ccursor_` / `cwindow_`，从别的线程调用即 UB）。

> **它不是「队列空」。** `empty() == true` 至少有三种情况：
> (a) 环里其实有已发布数据，但还没 `prefetch()`（窗口仍是 0）；
> (b) 窗口刚被读尽，而生产者在 `prefetch` 之后又 `flush` 了新数据；
> (c) 队列真的空。想判断「还有没有数据可读」，用 `prefetch() > 0`；想观测全局水位，用 `size_approx()`。

**示例**

```cpp
void demo_empty() {
    spsc::spate<int> q(8);
    const int src[1] = {1};
    (void)q.fill(src, 1);        // 已发布 1 个

    const bool a = q.empty();    // true：还没开窗，窗口长度为 0
    (void)q.prefetch();
    const bool b = q.empty();    // false：窗口里有 1 个
    int v = 0;
    (void)q.pop(v);
    const bool c = q.empty();    // true：窗口已读尽
    q.release();
    (void)a; (void)b; (void)c;
}
```

**另见**：[`available`](#103-available)、[`prefetch`](#91-prefetch)、[`size_approx`](#106-size_approx)。

### 10.3 `available`

**原型**

```cpp
[[nodiscard]] size_type available() const noexcept;
```

**效果**：返回 `cwindow_ - ccursor_`，即当前窗口里还没读的元素数。

**参数**：无。**返回值**：`size_type`，`0 .. capacity`。

**内存序**：不适用。**0 个原子操作**。

**复杂度**：O(1)，0 个原子操作。

**前置条件 / 后置条件**：**仅消费线程**（同上）。

**示例**

```cpp
#include <cstddef>

void demo_available() {
    spsc::spate<int> q(8);
    const int src[3] = {1, 2, 3};
    (void)q.fill(src, 3);

    const std::size_t a = q.available();   // 0：未开窗
    (void)q.prefetch();
    const std::size_t b = q.available();   // 3
    q.release();
    (void)a; (void)b;
}
```

**另见**：[`empty`](#102-empty)、[`prefetch`](#91-prefetch)、[`read`](#93-read)。

### 10.4 `producer_closed`

**原型**

```cpp
[[nodiscard]] bool producer_closed() const noexcept;
```

**效果**：`(flags_.load(std::memory_order_acquire) & kProducerClosed) != 0`。

**参数**：无。**返回值**：`bool`。生产者调用过 `close()` 之后恒为 `true`（粘性，不会被清除）。

**内存序**：**1 次 acquire load，消费 E3 边**。返回 `true` 时，生产者 `close()` 之前的一切写入对本线程可见。

**复杂度**：O(1)，**1 个原子操作**。

**前置条件 / 后置条件**：无。**任意线程**可调用。

**示例**

```cpp
void demo_producer_closed() {
    spsc::spate<int> q(4);
    const bool before = q.producer_closed();   // false
    q.close();
    const bool after = q.producer_closed();    // true
    (void)before; (void)after;
}
```

**另见**：[`close`](#88-close)、[`consumer_closed`](#105-consumer_closed)。

### 10.5 `consumer_closed`

**原型**

```cpp
[[nodiscard]] bool consumer_closed() const noexcept;
```

**效果**：`(flags_.load(std::memory_order_acquire) & kConsumerClosed) != 0`。

**参数**：无。**返回值**：`bool`。消费者调用过 `close_from_consumer()` 之后恒为 `true`。

**内存序**：**1 次 acquire load，消费 E3 边**。

**复杂度**：O(1)，**1 个原子操作**。

**前置条件 / 后置条件**：无。**任意线程**可调用。与 `producer_closed()` 完全独立（两个不同的位）。

**示例**

```cpp
void demo_consumer_closed() {
    spsc::spate<int> q(4);
    const bool before = q.consumer_closed();   // false
    q.close_from_consumer();
    const bool after = q.consumer_closed();    // true
    (void)before; (void)after;
}
```

**另见**：[`close_from_consumer`](#98-close_from_consumer)、[`producer_closed`](#104-producer_closed)。

### 10.6 `size_approx`

**原型**

```cpp
[[nodiscard]] size_type size_approx() const noexcept;
```

**效果**：`t = tail_.load(relaxed)`、`h = head_.load(relaxed)`、`n = t - h`，返回 `min(n, cap_)`。
即「已发布但尚未被回收的元素数」。

两次 relaxed load 之间没有任何同步，所以它**既可能少算也可能多算**：

- 少算：生产者已写入但还没 `flush` 的元素（`tail_` 未动）；
- 多算：消费者已 `pop` 但还没 `release` 的元素（`head_` 未动）。
- `n > cap_` 时被夹到 `cap_`（正常情况下 `t - h <= cap_` 恒成立，这个夹取是防御性的，
  同时也挡住了「读顺序错乱导致 `h > t`、无符号减法回绕」这种情况）。

**参数**：无。**返回值**：`size_type`，`0 .. capacity`。

**内存序**：**2 次 relaxed load，不建立 happens-before**。不要用它做正确性判断（例如不要用它算「还能写多少」，
那要用 `push` / `write` 的返回值）。

**复杂度**：O(1)，**2 个原子操作**。

**前置条件 / 后置条件**：无。**任意线程**可调用，无副作用。

**示例**

```cpp
#include <cstddef>

void demo_size_approx() {
    spsc::spate<int> q(8);
    const int src[3] = {1, 2, 3};
    (void)q.write(src, 3);

    const std::size_t a = q.size_approx();   // 0：tail_ 还没动
    q.flush();
    const std::size_t b = q.size_approx();   // 3

    (void)q.prefetch();
    int v = 0;
    while (q.pop(v)) { }
    const std::size_t c = q.size_approx();   // 3：head_ 还没动
    q.release();
    const std::size_t d = q.size_approx();   // 0
    (void)a; (void)b; (void)c; (void)d;
}
```

**另见**：[`pending`](#89-pending)、[`empty`](#102-empty)、[`capacity`](#101-capacity)。

---

## 11. 与 GenMC 验证的对应关系

本节把文档里的每条语义映射到已被机器穷举验证的不变量。验证细节与原始日志见
[`formal/genmc/README.md`](../formal/genmc/README.md) 与
[`formal/genmc/README_bulk.md`](../formal/genmc/README_bulk.md)。

### 11.1 单元素与批量协议（`README.md`，6 条不变量）

| 本文的语义 | 已验证不变量 | 对应场景 / 驱动 | 破坏后 GenMC 报什么 |
| --- | --- | --- | --- |
| `push` / `push(T&&)` / `write` / `fill` 的元素部分只写 `buf_` 与私有游标，不发布 | **I1 未 flush 不可见** | `sc_inv1_noflush.cpp`（I1a/I1b）；主驱动 A01–A12 | B2（删掉 `flush`）→ `Assertion violation` |
| `flush()` 的 release store 是唯一发布点 | **I1** + **I6 配对** | 同上；`sc_inv6_sync.cpp`（I6a/I6b） | B1 / B6（改 `relaxed`）→ `Non-atomic race` |
| `prefetch()` 的 acquire load，以及 `cwindow_` 作为快照被 `pop`/`read` 复用 | **I2 窗口快照** | `sc_inv2_snapshot.cpp`（I2a/I2b） | B3（改 `relaxed`）→ `Non-atomic race` |
| `refill()` 的 acquire load，并用 `head_` 算 `plimit_ = head + cap` | **I3 无覆盖** | `sc_inv3_nooverwrite.cpp`（I3a/I3b）；纸面证明见 `README.md` §5 | B4 / B5（改 `relaxed`）→ `Non-atomic race` |
| `release()` 的 release store 让槽位可重用 | **I4 release 后可重用** | `sc_inv4_reuse.cpp`（I4a/I4b） | 同 B4/B5（回收侧失效即竞争） |
| `ccursor_ < cwindow_` 只指向已 flush 的元素，故 FIFO、无丢失、无重复 | **I5 无丢失** | `sc_inv5_noloss.cpp`（I5a/I5b）；自旋驱动 S01/S02（7140 / 50116 个执行） | B2 |
| 四条 release/acquire 两两配对（E1、E2） | **I6 无数据竞争 + 配对** | `sc_inv6_sync.cpp`；全部正确性用例输出 `No errors were detected` | B1/B3/B4/B5/B6 |

### 11.2 批量搬运与零拷贝（`README_bulk.md`）

| 本文的语义 | 验证方式 | 反例工程 |
| --- | --- | --- |
| `write` / `read` 的回绕处理（`(cursor + i) & mask` 等价于两段拷贝） | `sp_bulk_driver.cpp`，6 组 CAP × ROUNDS × BATCH 共 7,397 个完整执行，无断言失败、无竞争 | `SPATE_BUG_NO_TRUNCATE` → `Non-atomic race` |
| `reserve` / `peek` 返回的区间**不跨缓冲区末尾** | 同上（模型断言「返回区间不跨末尾」） | 同上——这条反例正是「截断不是可选优化，而是正确性前提」的证据 |
| `commit` / `advance` 只推进游标，不发布也不释放 | 同上（模型里 `commit`/`advance` 不改 `tail_` / `head_`） | — |
| `fill` ≡ `write` + `flush`、`drain` ≡ `prefetch` + `read` + `release` | 由组成操作的不变量覆盖（`README_bulk.md` 末节说明未单独做反例） | — |

### 11.3 未建模但已用其他手段覆盖的部分

| 本文的语义 | 覆盖方式 | 原因 |
| --- | --- | --- |
| `close()` / `close_from_consumer()` / `flags_` | gtest `Close.*` 用例 | 只用于退出协商，与数据可见性正交，模型里刻意不建模（`README.md` §1.2） |
| 非平凡类型的构造 / 析构配对、`~spate` 销毁未消费元素 | gtest `Lifetime.*`（`Tracked` 计数探针） | GenMC 模型用 `int` 赋值模拟，不覆盖对象生命周期 |
| 多次 `reserve` 覆盖 `reserved_`、`commit`/`advance` 的断言边界 | 本文档的行为探针 + 代码断言本身 | 属于单线程内部不变式，不需要并发模型 |
| 真实吞吐与批次成本 | `bench/`（头文件注释里的实测数字） | 性能属性不在内存模型范围内 |

> **编号提醒**：`test/spate_gtest_api.cpp` 文件头的 I1–I4 与 `formal/genmc/README.md` 的 I1–I6
> 不是同一套编号。对应关系：测试的 I1 = 本文 I1；I2 = I2；I3 = 本文 I4（release 后可复用）；
> I4 = 本文 I1 的一个特例（窗口已开时的追加写入仍不可见）。本文一律采用 `formal/genmc` 的编号。

---

## 12. 速查表

### 12.1 生产线程

| 函数 | 原子操作 | 复杂度 | 是否需要配对 |
| --- | --- | --- | --- |
| `push(const T&)` | 0（热路径）/ 1 次 acquire load（冷路径 `refill`） | O(1) | 需要随后 `flush()` 才发布 |
| `push(T&&)` | 同上 | O(1) | 同上 |
| `write` | 0（热路径）/ 每次 `refill` 1 次 acquire（≤ `⌈n/cap⌉+1`） | O(k) | 需要随后 `flush()` |
| `fill` | 同 `write`，**加** `k != 0` 时 1 次 release store | O(k) | 无（自带 `flush`） |
| `reserve` | 0（热路径）/ 1 次 acquire load | O(1) | 必须与 `commit` 一一配对（下一次 `reserve` 会覆盖） |
| `commit` | 0 | O(1) | 必须紧跟 `reserve`；之后仍需 `flush()` |
| `flush` | **1 次 release store** | O(1) | 无（但只有写了新数据才值得调用） |
| `close` | 1 次 release store + 1 次 release RMW | O(1) | 无（内含 `flush`） |
| `pending` | 1 次 relaxed load | O(1) | 无 |

### 12.2 消费线程

| 函数 | 原子操作 | 复杂度 | 是否需要配对 |
| --- | --- | --- | --- |
| `prefetch` | **1 次 acquire load** | O(1) | 与 `pop` / `read` 配对（开窗） |
| `pop` | 0 | O(1) | 需要先 `prefetch`；之后需要 `release` 才能归还空间 |
| `read` | 0 | O(k) | 需要先 `prefetch`；之后需要 `release` |
| `drain` | 1 次 acquire load + 0/1 次 release store | O(k) | 无（自带 `prefetch` + `release`） |
| `peek` | 0（窗口已开）/ 1 次 acquire load（窗口耗尽） | O(1) | 必须与 `advance` 一一配对 |
| `advance` | 0 | O(1) | 必须紧跟 `peek`；之后需要 `release` |
| `release` | 0（游标未动）/ **1 次 release store** | O(1) | 与生产者下一次 `refill` 配对 |
| `close_from_consumer` | 1 次 release RMW | O(1) | 无 |

### 12.3 查询与自由函数

| 函数 | 原子操作 | 复杂度 | 线程约束 |
| --- | --- | --- | --- |
| `capacity` | 0 | O(1) | 任意线程 |
| `empty` | 0 | O(1) | **仅消费线程** |
| `available` | 0 | O(1) | **仅消费线程** |
| `producer_closed` | 1 次 acquire load | O(1) | 任意线程 |
| `consumer_closed` | 1 次 acquire load | O(1) | 任意线程 |
| `size_approx` | 2 次 relaxed load | O(1) | 任意线程 |
| `spate_valid_capacity` | 0 | O(1)（`constexpr`） | 任意线程，无状态 |
| `spate(size_type)` | 0 | O(1) 次分配 | 必须在两条线程启动之前 |
| `~spate()` | 0 | O(1)（平凡析构）或 O(k) | 必须在两条线程结束之后 |

---

## 13. 常见误用与容量选取

### 13.1 九个真实的坑

| # | 误用 | 后果 | 正确做法 |
| --- | --- | --- | --- |
| 1 | `push` / `write` 返回失败后仍然 `flush()` | 实测每元素 37 ns → 55 ns（+35%） | 只在确实写了新数据时 `flush`；或用 `fill` |
| 2 | 消费完不 `release()` | 生产者永远看到环满（`push` 恒 `false`），吞吐塌陷 | 每批末尾 `release()`（空转时它 0 原子，免费） |
| 3 | `read()` 之前没 `prefetch()` | 永远返回 0，看起来像「生产者没发数据」 | 先 `prefetch`，或直接用 `drain` |
| 4 | 把 `empty()` 当「队列空」 | 有数据时也返回 `true`（未开窗） | 判断可读用 `prefetch() > 0`；观测用 `size_approx()` |
| 5 | 容量取太小（`cap < 4 × batch`） | 生产者频繁撞满、吞吐塌陷：实测 `cap=256` 为 2.6–4.4 ns/元素，`cap=4096` 为 0.6–0.9 ns/元素 | `capacity >= 4 × batch`；实测甜点 4096 + 批 256–512（约 0.6 ns/元素） |
| 6 | 从错误的线程调用一侧的函数 | data race，UB（见 [2.2](#22-违反角色划分的后果)） | 严守角色；共享查询也只有那四个是安全的 |
| 7 | 假设 `close()` 之后消费者一定立刻退出 | `close` 只置标志，队列里剩下的数据仍可读 | 消费者先 `prefetch`/`drain` 读干净，再检查 `producer_closed()` |
| 8 | 对非 trivially copyable 的 `T` 用 `reserve` / `peek` | 编译失败（`requires` 拦住） | 用 `write` / `read` / `push` / `pop` |
| 9 | 在 `NDEBUG` 构建里 `commit(k > out_n)` 或 `advance(k > out_n)` | 断言消失，游标越过窗口，后续长度全部错乱 | 只用 `reserve`/`peek` 返回的 `out_n` 作为上界 |

### 13.2 选型速记

- 生产端：单元素用 `push`；批量用 `fill`（省掉一次分支）；只有在大批量、`T` 平凡时用 `reserve` + `commit`
  + `flush`（省掉一次 `memcpy`，实测 `u64` 1.9x、64 字节 1.5x、128 字节 1.2x）。
- 消费端：能用 `drain` 就用 `drain`（一次调用 = 开窗 + 读 + 归还）；需要原地处理时用 `peek` + `advance`
  + `release`。
- 退出协商：生产者结束用 `close()`（自动 flush），消费者结束用 `close_from_consumer()`，两端都用
  `producer_closed()` / `consumer_closed()` 判断，而不是靠超时。

### 13.3 本文档的校验方式

- 所有结论逐条由 [`include/spsc/spate.hpp`](../include/spsc/spate.hpp) 的代码推出，未做推测；
- 所有 `cpp` 示例片段都被抽取出来，以 `g++ 16.2 -std=c++23 -Wall -Wextra -Werror` 编译通过；
 - `SPSC_SPATE_NO_EXCEPTIONS` 路径以 `-DSPSC_SPATE_NO_EXCEPTIONS -fno-exceptions` 单独编译并运行验证（无法规整的容量 → 进程终止）；
- 行为断言（`empty`/`available`/`prefetch` 返回值、`peek` 的惰性开窗、`drain` 空窗口仍 `release`、
  `reserve` 覆盖 `reserved_`、`size_approx` 忽略未 flush 与未 release、`~spate` 销毁未消费元素）
  以独立探针程序逐条验证；
- 并发语义与[11. 与 GenMC 验证的对应关系](#11-与-genmc-验证的对应关系)所列的穷举验证一致。
