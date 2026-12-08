# 并发正确性：契约、不变量与形式化验证准备

这个目录放三样东西：

| 文件 | 作用 | 状态 |
|---|---|---|
| `explore.py` | 抽象模型的穷举检查器（纯 Python，无依赖） | **已跑通**，见下方结果 |
| `README.md` | 正确性契约、不变量清单、happens-before 义务、工具路线 | 本文 |
| `SpscRing.tla` | 与 `explore.py` 模型 A 平行的 TLA+ 规格（给 TLC/Java 环境用） | 未跑（本机无 java） |

原则：**形式化验证不是替补测试，而是把"为什么这样就对"写成机器可查的义务。**
测试覆盖"实现是否照着设计做"，模型检查覆盖"设计本身对不对"。

---

## 1. 正确性契约

`frb::spsc_ring<T, Allocator>` 对外承诺（线性化点写清楚，争议才有依据）：

| # | 承诺 | 线性化点 |
|---|---|---|
| C1 | 单生产者单消费者、且生产者只调生产者方法、消费者只调消费者方法时，元素 FIFO 且不丢不重 | `head_.store(head+1, release)`（生产）/ `tail_.store(tail+1, release)`（消费） |
| C2 | `try_push` 返回 `true` ⇒ 该元素此后可被 `try_pop` 取到 | 同上 |
| C3 | `try_push` 返回 `false` ⇒ 那一刻环确实满（`head - tail == capacity`） | `tail_.load(acquire)` 的返回值 |
| C4 | `try_pop` 返回 `false` ⇒ 那一刻环确实空 | `head_.load(acquire)` 的返回值 |
| C5 | 未被取走的元素，在环析构时被析构恰好一次 | `destroy_remaining()` |
| C6 | `wait_pop` 不会在"环非空"的情况下永久睡下 | 见 §3 |
| C7 | 容量语义：**请求多少就是多少**，`max_size()` 返回请求值（任意容量，不取整） | 编译期/构造期 |

明确**不**承诺：多生产者、多消费者；`size()` 的精确性（快照，可能抖）；`T` 抛出构造异常时除 `push_bulk` 外的强异常保证（`try_emplace` 构造抛异常时环状态不变，元素未发布；但 `T` 的构造函数必须 nothrow 才能通过编译期断言）。

---

## 2. 不变量（I1–I7）

记 `H = head_`、`T = tail_`、`PH = prod_tail_cache_`、`CH = cons_head_cache_`、`C = capacity`。

| 编号 | 不变量 | 谁维护 | 怎么破的 |
|---|---|---|---|
| I1 | `T ≤ H` 且 `H - T ≤ C` | 双方 | 生产者写槽前必判满 |
| I2 | `PH ≤ T`（生产者缓存只可能低估已消费量） | 生产者只在满时 `acquire` 刷新 | 若把 `PH` 写成 `H`（乐观）就会破 |
| I3 | `CH ≤ H`（消费者缓存只可能低估已生产量） | 消费者只在空时 `acquire` 刷新 | 同上 |
| I4 | 索引 `i` 的槽，只在 `T ≤ i < H` 时可被读；`i == H` 时可被写 | I1 + I2 | — |
| I5 | 槽 `i` 的写入发生在 `H` 递增发布之前；读取发生在 `T` 递增之前 | release/acquire 配对 | 把发布改成 relaxed 即破 |
| I6 | `pending_` 为真时 `pending_index_ == H`，且该槽已构造未发布 | `reserve/publish/discard` | 重复 release 槽 |
| I7 | `has_waiter_` 为真 ⇒ 消费者要么在 `wait` 里，要么正在从 `wait` 返回 | 消费者写标志后必在屏障后复查 | 去掉屏障即破（见 §3） |

`explore.py` 的模型 A 就是在 I1–I4 + "生产者缓存可能任意滞后"的抽象上做穷举，验证 I1/I2/I3 的**组合**不会产生覆盖写或幻读。

---

## 3. 唤醒协议：为什么必须是 `seq_cst` 屏障

`wait_pop` 与 `notify_waiter` 是经典的 Dekker 互斥（两个线程各写自己的标志、再读对方的标志）。
只靠 release/acquire 不够，因为 **release store 不阻止后续 load 被提前**（StoreLoad 重排）：

```
消费者                                    生产者
has_waiter_ = true   (relaxed)        head_ = H+1            (release)
fence(seq_cst)                            ── 没有 fence 时这里可能被重排 ──
if (head_ == T) 复查                       if (has_waiter_) 读
    → 空，睡下                              → false，不通知
```

两边都读到"对方的写还没发生"，于是数据在环里、消费者已睡，永久挂起。
加 `seq_cst` 屏障后，两个屏障之间建立全序，至少一侧能看到对方，这是 Dekker 算法的经典结论。

`explore.py` 的模型 B 把这条协议穷举了两遍：

```
模型 B（带 fence）：穷举 58 个状态，无丢失唤醒 ✓
模型 B（去掉 fence）：1 个丢失唤醒反例 —— 屏障确实承重
例如 StateB(flag=True, data=True, prod_read=False, cons_read=False, phase='sleeping', ...)
```

也就是说：**这个 fence 不是防御性代码，去掉它模型检查立刻给出反例。**
另外实测 corroboration：临时去掉 `notify_waiter()` 的整段逻辑后，`SpscRingWait.*` 测试直接挂死到超时（曾在一次 mtime 事故中无意复现）。

---

## 4. 已跑通的穷举结果

```text
$ python formal/explore.py --capacity 2
模型 A：容量 2，穷举 41 个可达状态；无覆盖写、无幻读，prod_view<=tail 与 cons_view<=head 始终成立
模型 B（带 fence）：穷举 58 个状态，无丢失唤醒 ✓
模型 B（去掉 fence）：1 个丢失唤醒反例 —— 屏障确实承重
```

| 容量 | 模型 A 可达状态数 |
|---|---|
| 2 | 41 |
| 3 | 141 |
| 4 | 417 |
| 5 | 1125 |

状态增长约 `O(C³)`（游标差值 × 槽内容组合），容量 8 已经上十万级；这个模型的目的是验证**判定逻辑**，不是验证容量，所以 2–5 足够。

模型 A 的抽象与**局限**（必须明说）：

* 内存序被抽掉（每个位置顺序一致），只保留"缓存可能滞后"；
* 因此它证明的是"**判定逻辑 + 索引缓存**"没有覆盖/幻读，**不**证明内存序正确；
* 内存序由 §2 的 I5 与 §3 的 Dekker 论证覆盖；两者合起来才是完整的正确性论证；
* 槽位用数学取模 `Idx(i) = i % Capacity` 建模，对**任意容量**都成立。实现里没有取模：
  每条边各持一条物理游标，`advance_phys(phys, n, cap) = (phys + n >= cap) ? phys + n - cap : phys + n`
  维持 `write_phys_ == head_ % capacity`、`read_phys_ == tail_ % capacity` 这两个不变量，
  所以模型里的 `i % Capacity` 与实现的 `slot_at_phys(phys)` 是同一个映射（见 `DESIGN.md` §32.2）。

同一个模型还有一份 **TLA+ 版本**（`formal/SpscRing.tla` + `.cfg`），用 TLC 独立跑过一遍。
两者状态空间完全一致，等于两次独立实现互相校验：

| 容量 | Python 穷举 | TLC（归一化后 distinct） | TLC 搜索深度 |
|---|---|---|---|
| 2 | 41 | **41** | 10 |
| 3 | 141 | **141** | 14 |
| 4 | 417 | **417** | 18 |

TLC 版本比 Python 多验了两点：①`PublishedAreReal`（已发布槽里不能是"空"或"占了没写"的占位值）；
②`SlotsExact` 把 `pending` 槽也算作已占用——这正好对应实现里 `reserve()` 立刻 placement new 的语义。
TLC 需要 `VIEW Normalized`（四游标同减最小值 + 槽数组旋转）才能封闭状态空间，否则游标无界、
BFS 永远停不下来（第一次跑就直接冲到了 3.5 亿个状态）。

---

## 4.1 已在本机 Docker 容器里实跑的验证（`my-ubuntu24`，Ubuntu 24.04 + GCC 14.2 + Clang 18）

| 验证 | 命令（见 `tools/`） | 结果 |
|---|---|---|
| GoogleTest 全量 | `tools/run_tsan.sh` | **49/49 通过** |
| ThreadSanitizer | 同上（`-fsanitize=thread`） | **0 条 TSan 告警**，futex 路径生效 |
| ASan + UBSan + LeakSanitizer | `tools/run_asan.sh` | **49/49 通过，0 报告**（dyn 的 slot 数组与元素析构都干净） |
| TLC 模型检查 | `tools/run_tlc_caps.sh` | 容量 2/3/4 全部 `rc=0`，不变量成立 |
| TLA+ 语法/语义（SANY） | `tools/run_tlc.sh` | 通过 |

两个必须记住的限制：

1. **TSan 不支持 `atomic_thread_fence`**（编译期就有 `-Wtsan` 警告：`atomic_thread_fence is not supported with -fsanitize=thread`）。所以 TSan 证明的是"槽位访问与索引协议没有数据竞争"，
   `wait_pop` 的 StoreLoad 顺序**不在它的能力范围**——那部分只能靠模型 B / TLC / GenMC。
2. 容器里跑 TSan 必须关 ASLR（否则 `FATAL: ThreadSanitizer: unexpected memory mapping`）：
   `setarch x86_64 -R ./test_tsan`。脚本里已经这么做了。

另外这次容器验证顺手抓到一个**可移植性缺陷**：`= delete("原因")` 是 C++26（P2572），
GCC 15 才有，GCC 14/13 直接编译失败。头文件现在用特性宏探测：

```cpp
#if defined(__cpp_deleted_function_with_reason) && __cpp_deleted_function_with_reason >= 202403L
#    define FRB_DELETE_MSG(msg) delete(msg)
#else
#    define FRB_DELETE_MSG(msg) delete
#endif
```
高版本编译器保留可读诊断，低版本优雅退化——这条是"换编译器实测"才暴露出来的，静态审查看不出来。

---

## 5. 剩余的形式化路线（按性价比排序）

### 5.1 relacy（Windows 可跑，无需 WSL）—— 首选
[relacy](https://github.com/dvyukov/relacy) 是 header-only 的 C++11 原子操作模型检查器，用调度器穷举线程交错，支持
`relaxed/acquire/release/seq_cst`、fence、`std::atomic::wait` 的替代。
本项目的头文件直接依赖 `std::atomic`，所以要跑 relacy 需要一个**薄适配层**：

```cpp
// formal/relacy_spsc.cpp（待写）
#include <relacy/relacy.hpp>
template <class T> using atomic = rl::atomic<T>;   // 用宏把头文件里的 std::atomic 换掉
#define FRB_ATOMIC rl::atomic
#include "../src/frb/spsc_ring.hpp"
```
做法：给 `spsc_ring.hpp` 加一个 `FRB_ATOMIC` 宏（默认 `std::atomic`），relacy 侧改成 `rl::atomic`，
再用 `rl::simulate<test>()` 跑 2 线程、容量 2、几百步的场景。工作量约半天，**能在本机出反例**。

### 5.2 GenMC（本机有 Docker）—— 语义最贴近标准
GenMC 是 C11/C++ 内存模型的无状态模型检查器（MPI-SWS），直接吃**未改动的 C++ 源码** + `-DVGENMC`，
前提是把线程换成 pthread，且不用 `std::atomic::wait`（GenMC 不支持 wait/notify，用自旋替代）。

```bash
# 在 Linux 容器里（本机 docker 29.9.3 可用，本目录未实际执行过，属于"待跑"）
docker run --rm -it -v "E:/fast_ring_buffer:/src" -w /src ubuntu:24.04 bash
apt-get update && apt-get install -y g++ clang-18 llvm-18-dev cmake git \
  && git clone --depth 1 https://github.com/MPI-SWS/genmc /opt/genmc \
  && cmake -S /opt/genmc -B /opt/genmc/build -DCMAKE_BUILD_TYPE=Release \
  && cmake --build /opt/genmc/build -j
/opt/genmc/build/genmc --max-steps=20000 -- ./test_genmc
```
（GenMC 需要 LLVM 开发库，镜像里要装 `llvm-18-dev`；这一步本机没有验证过。）

### 5.3 TLA+ / TLC —— **已跑通**
`SpscRing.tla` 是模型 A 的 TLA+ 版本，容器里装了 JRE 21 + `tla2tools.jar`（TLC 2.19）后即可跑：

```bash
curl -fsSL -o /opt/tla2tools.jar https://github.com/tlaplus/tlaplus/releases/latest/download/tla2tools.jar
java -XX:+UseParallelGC -jar /opt/tla2tools.jar formal/SpscRing.tla -config formal/SpscRing.cfg -workers 4
# 结果：rc=0，163 states generated / 41 distinct / depth 10（Capacity=2）
```
注意 cfg 里必须有 `VIEW Normalized`，否则状态空间不封闭。写规格时踩过的三个坑：
①文件头那行 `--------` 分隔线会被当成语法错误（TLA+ 注释只认 `\*`）；
②负数字面量需要 `EXTENDS Integers`；
③TLC 要求一个函数的所有取值同类型，所以"空槽"不能用字符串 `"empty"` 混在整数里，
统一用 `0 = 空 / -1 = 已占未写 / k>0 = 值`。

### 5.4 GenMC（已试，镜像拉取失败）
想跑的话：`docker pull genmc/genmc` 在本机**失败**（registry 缺层：`could not fetch content descriptor ... not found`），源码构建需要 `llvm-18-dev + cmake`（命令如下，未验证）：

```bash
apt-get install -y clang-18 llvm-18-dev cmake git
git clone --depth 1 https://github.com/MPI-SWS/genmc /opt/genmc
cmake -S /opt/genmc -B /opt/genmc/build -DCMAKE_BUILD_TYPE=Release && cmake --build /opt/genmc/build -j
/opt/genmc/build/genmc --max-steps=20000 -- ./test_genmc
```
GenMC 的价值在于它是**唯一能同时验证内存序与 fence** 的工具（TSan 明确不支持 fence）。

### 5.5 工业界现实：ThreadSanitizer —— **已在容器里跑过**
Windows 上没有 TSan（MinGW 无 TSan 运行时），所以要用容器（见 §4.1）：

```bash
g++-14 -std=c++23 -fsanitize=thread -O1 -g -pthread -I src \
    src/test/spsc_ring_test.cpp src/test/spsc_ring_runtime_test.cpp -lgtest -lgtest_main -o test_tsan
setarch x86_64 -R ./test_tsan          # 必须关 ASLR，否则 TSan 起不来
```
注意 TSan 只能发现"实际执行到"的竞争，对 `wait_pop` 的丢失唤醒这类时序问题基本无感，
而且**不支持 `atomic_thread_fence`**——所以它是**补充**，不是替代。

---

## 6. 维护约定

1. 改 `try_push/try_pop/wait_pop` 的判定逻辑 → 同步改 `explore.py` 模型 A/B，跑通再提交。
2. 改内存序 → 同步改 §2 的 I5 表格与 §3 的论证；模型 B 的 `fenced=False` 必须仍然出反例，否则说明模型没抓住要点。
3. 新增派生类（如 MPSC）→ 新建模型，不要往模型 A 里塞。
