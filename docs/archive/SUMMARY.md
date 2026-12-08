# frb::spsc_ring —— 设计与实测总结

> 一份可独立阅读的收尾总结：做了什么、怎么保证正确、和参考库比到什么程度、瓶颈到底在哪。
> 所有数字都来自本机实测（Intel i7-4700MQ，4 核 8 线程，2.4 GHz，MinGW GCC 16.2 `-O3 -march=native`），
> 复现命令在文末。**数据是量的结论，不是小数点后面的结论**——这台机器上单条路径的噪声有 ±15%。
>
> 只想先看"设计为什么这么长"：读 [docs/OVERVIEW.md](docs/OVERVIEW.md)（设计总览 + 通读顺序），本文是它的数据版。


---

## 0. 一分钟版

| 问题 | 结论 |
|---|---|
| 实现 | C++23 header-only，SPSC，单调游标 + 每边物理游标；`spsc_ring<T>` **只拥有存储**，`std::move(ring).split()` 消耗环、交出两个 move-only 句柄 `producer`/`consumer`（共同拥有存储）；容量任意且精确，构造时一次对齐分配 |
| 正确性 | 95 个用例 / 17 suite；TSan / ASan+UBSan+LSan / Clang TSan / C++20 四套（容器快照 69/69）；TLA+ 与 Python 模型穷举交叉校验一致 |
| 对比参考库（吞吐，单条） | 本设计 ~174 Mops/s，**≈ rigtorp master（约 1.0×，本机噪声 ±15%）** |
| 对比参考库（批量 32） | 本设计 `try_push(span)` ~350 Mops/s；`write(32)`+`commit` ~520 Mops/s（零拷贝） |
| 对比参考库（p50 时延） | 本设计 ~60–85 ns（严格 1 条在途）；mutex 基线在 µs 级 |
| 瓶颈 | **不是索引、不是指令数，是每 64B 一条缓存行的跨核迁移**；吞吐随 `sizeof(T)` 反比下降，1.2 GB/s 左右见顶 |
| 最大杠杆 | 批量（32 条 ~2.9 ns/条，`write(32)`+`commit` ~1.9 ns/条，逐条 ~5.7 ns/条）；其次是 128B 索引间距（单条 +40~90%）与槽位预取（+37~42%） |

---

## 1. 交付物

| 路径 | 内容 |
|---|---|
| `src/frb/spsc_ring.hpp` | 全部实现（约 1300 行，含注释）：`frb::spsc_ring<T, Allocator>`（只拥有存储）/ `producer` / `consumer` / `write_span` / `make_ring_pair` |
| `src/test/spsc_ring_test.cpp` | 主体用例（语义、批量、容量、等待、storage/claim/split、分配器） |
| `src/test/spsc_ring_runtime_test.cpp` | 运行期容量、精确分配、移动、线程完整性、阻塞 |
| `src/bench/spsc_ring_bench.cpp` | Google Benchmark：吞吐 / 时延 / 逐 API / 载荷扫描 / 单线程微基准 |
| `examples/01..10` | 十个可编译的最小示例（README §3 的前 8 段由 `tools/check_readme_examples.ps1` 校验） |
| `third_party/` | 四个真实库（rigtorp、moodycamel、folly PCQ、LFQueue）+ 两个诊断程序 + `PATCHES.md` |
| `formal/` | 正确性契约与不变量、`explore.py`（Python 穷举）、`SpscRing.tla`（TLC 验证）、`README.md` |
| `tools/` | 容器内一键验证矩阵（TSan/ASan/Clang/C++20/TLC）+ 日志 |
| `DESIGN.md` | 34 章设计文档（含每一处为什么这样选；§34 是统一类型重构） |
| `README.md` | 用法、接口表、验证矩阵 |
| `docs/SPSC_SURVEY.md` | 跨语言 SPSC 综述（17 个实现、8 个争点、误传纠正） |

---

## 2. 设计与协议

### 2.1 一个环，两条游标

```
            生产者线程                                  消费者线程
         写 slots[write_phys_]                      读 slots[read_phys_]
         然后 head.store(head+1, release)           然后 tail.store(tail+1, release)
                    │                                        │
                    ▼                                        ▼
  [head_]  ← 消费者 acquire 读            [tail_]  ← 生产者 acquire 读
```

* `head_` / `tail_` 是**单调递增**的 `uint64_t`，从不回绕（2^64 次操作才溢出）；
* 槽位下标 = 每边私有的物理游标 `write_phys_`/`read_phys_`（`phys += n; if (phys >= capacity) phys -= capacity;`），容量就是请求值，不取整；
* `size() = head - tail`，**不浪费槽**（对比 folly PCQ 的哨兵槽设计，可用容量是 N-1）；
* 内存序：自己的游标 `relaxed`，读对方的 `acquire`，发布自己的 `release`。生产者的 `head` 释放写、
  消费者的 `tail` 释放写，构成两条 happens-before 边：
  写入槽位 → 生产者的 head 发布 → 消费者看到 head → 消费槽位；
  消费槽位 → 消费者的 tail 发布 → 生产者看到 tail → 复用槽位。

### 2.2 缓存布局：为什么是 6 条行

```
行 0  head_                    生产者写、消费者读      (共享，热点)
行 1  tail_                    消费者写、生产者读      (共享，热点)
行 2  has_waiter_              生产者每次发布读、消费者罕见写 (几乎只读)
行 3  prod_tail_cache_, pending_phys_ / pending_bytes_  (生产者私有)
行 4  cons_head_cache_, read_phys_                      (消费者私有)
行 5  slots_（数据区句柄）      生产者运行时读、消费者只读 (数据区基址)
行 6+ 数据区（Allocator 一次对齐分配）
```

* 共享行必须分开：`head_` 和 `tail_` 同行会让两个核写得互相打断。
* **私有字段必须单独一行**：如果把 `prod_tail_cache_` 和 `head_` 放一起，生产者每次刷新缓存都会
  让消费者正在读的行失效——这正是 §19.4 那个"内存摆放彩票"的由来（同算法，内联存储 355~447
  Mops/s 波动到 152~183）。
* **数据区句柄 `slots_` 也必须独占一行**：它曾与消费者的 `read_phys_` 同线，单条吞吐掉到
  **52 Mops/s**；现在用 `alignas(detail::separation_size)` 单独一行（回归测试
  `SpscRingStorage.DataHandleSitsOnItsOwnCacheLine`，探针 `tools/probe_pingpong.cpp`）。
* 间距由 `FRB_FALSE_SHARING_RANGE` 按平台取：s390x 256B；x86-64 / aarch64 / ppc64 128B；
  其它 64B。可用 `-DFRB_FALSE_SHARING_RANGE=N` 覆盖，理由见 §6.2。

### 2.3 缓存对端索引

生产者把"消费者已经消费到哪"缓存在自己私有的 `tail_cache` 里，只在"看起来满了"时回读一次 `tail_`；
消费者对称地缓存 `head_cache`。缓存值**只会低估可写空间 / 高估已写空间**（读到的是过去的快照），
因此判定"满/空"可能偏保守，但**不会假阴性**——安全性不依赖它。

### 2.4 阻塞与唤醒（Dekker 配对）

```cpp
// 消费者
has_waiter_.store(true, relaxed);
atomic_thread_fence(seq_cst);              // 关键：把"置标志"提到"读 head"之前
if (head_.load(acquire) != tail) { has_waiter_.store(false, relaxed); continue; }
head_.wait(tail, relaxed);                 // Linux: futex；MinGW: mutex+condvar 代理

// 生产者（notify_waiter，每次发布后都调）
if (has_waiter_.load(relaxed)) {
    has_waiter_.store(false, relaxed);
    head_.notify_one();
}
```

消费者侧一个 `seq_cst` 全屏障，生产者侧只要一次 `relaxed` 读 + 通知：丢唤醒的兜底是
`atomic::wait` 的**原子复查**（消费者复查 `head_` 时若已有数据就不会睡）。`explore.py` 里把
fence 去掉立刻能穷举出丢唤醒反例（§4.3），这条不是仪式；早期版本在生产者侧也放了一个全屏障，
每次通知白付一次 `mfence`，已删除（见 §3.4）。

### 2.5 API 约定

环对象只提供构造 / 移动 / `capacity()` / `get_allocator()` / `split() &&` / 静态 `split(n)`；
下面的**写侧方法属于 `producer`，读侧方法属于 `consumer`**，由 `std::move(ring).split()` 或
`frb::make_ring_pair<T>(n)` 得到。句柄 move-only、共同拥有存储，最后一个句柄销毁时才释放存储并析构剩余元素。

```cpp
// 写侧：try_* 非阻塞，裸名自旋；批量只有 try_ 版
bool  try_push(Args&&...);             std::size_t try_push(std::span<const T>);
void  push(Args&&...);                 // 满则自旋
write_span write(std::size_t max = npos);   // capacity/size/at/emplace/try_emplace/commit/abort

// 读侧
bool  try_pop(T&);                     std::optional<U> try_pop<U=T>();
std::size_t try_pop(std::span<T>);     void  pop(T&);   // 空则自旋
const T* front();   std::span<const T> read(max = npos);
void  pop_front(std::size_t n = 1);    std::size_t consume(F&&);  consume(max, F&&);
void  clear();
void  wait_pop(T&);                    bool wait_pop_for(T&, std::chrono::nanoseconds);
bool  wait_pop_until(T&, time_point);  std::optional<T> wait_pop_for(std::chrono::duration);

// 观测
std::size_t size(); remaining_capacity(); bool empty(); full(); capacity();
```

三条约定：

1. **`try_` = 非阻塞，裸名 = 自旋**。`try_push`/`try_pop` 失败即返回 `false`/`nullopt`；`push`/`pop` 满/空时自旋。
   拷贝/移动/就地构造都走 `try_push` 同一个入口，没有第二套 `emplace_push`。批量是 `try_push(span)`/`try_pop(span)`，
   零拷贝两阶段是 `write(n)` + `commit`。**批量只有 `try_` 版，阻塞版只覆盖单条。**
2. **批量接口只收 `std::span`**。左值容器可直接传（`span<const T>` 隐式构造），可写视图 `span<T>`
   拒绝右值容器——`try_pop(std::vector<int>{})` 在编译期被拒绝，正好是我们要的生命周期约束。
3. `T` 要求 nothrow 析构/构造/移动赋值（`static_assert`），因为这些操作发生在环里、没有回滚路径。

---

## 3. 正确性

### 3.1 测试（95 例 / 17 suite，`xmake run frb_test`）

| 类别 | 代表 suite | 覆盖 |
|---|---|---|
| 语义 | `SpscRing` / `SpscRingRuntime` / `TypedRing` | 空/满、FIFO、回绕、`std::deque` 模型对拍、`optional<T>` 版 `try_pop`、move-only、析构丢弃未消费元素 |
| 批量/零拷贝 | `SpscRingBulk` / `SpscRingClaim` / `SpscRingApi` | `try_push(span)` 部分写入与异常前缀、`write_span` 原地构造、`commit(k)`、`abort`、空间截断、绕环尾 |
| 容量/存储/分配 | `SpscRingCapacity` / `SpscRingStorage` / `SpscRingAllocator` | 任意精确容量（奇数/极小也精确）、`FRB_FALSE_SHARING_RANGE` 一致性、数据区基址对齐、隐式生命周期、自定义分配器只分配一次 |
| 并发/等待/句柄 | `SpscRingConcurrency` / `SpscRingWait` / `SpscRingSplit` / `SpscRingCxx26` | 2^18 条完整性、批量线程完整性、`wait_pop*`、`split()` 两侧类型级隔离、P2643 探测 |
| 生命周期 | `SpscRingLifecycle` | 构造/析构计数、未消费元素销毁 |

### 3.2 跨工具链矩阵（容器 `my-ubuntu24`，`tools/verify_matrix.sh` 一条命令）

| 环境 | 工具 | 结果 |
|---|---|---|
| Windows MinGW GCC 16.2 / C++23 | GoogleTest | 95/95 |
| Linux GCC 14.2 / C++23 | ThreadSanitizer（`setarch x86_64 -R`） | 69/69，**0 告警**（容器历史快照） |
| Linux GCC 14.2 / C++23 | ASan + UBSan + LeakSanitizer | 69/69，**0 报告** |
| Linux Clang 18.1 / C++23 | TSan | 69/69，0 告警 |
| Linux Clang 18.1 / **C++20** | 实跑 | 69/69 |

两个已知限制：**TSan 不建模 `atomic_thread_fence`**（编译时即有 `-Wtsan` 警告），
所以 Dekker 那一步的可信度来自模型 B 与 TLC，不来自 TSan；`std::atomic::wait` 在 Linux 走 futex
（容器里确实走到），Windows/MinGW 走 libstdc++ 的 mutex+condvar 代理（实测 0% CPU、唤醒约 200µs，见 `docs/CXX26.md` §3）。

### 3.3 模型与形式验证

* `formal/explore.py`：把判定逻辑抽成"只关心游标相对值"的模型，规范化后**穷举可达状态**：
  容量 2/3/4 → 41/141/417 个状态，无覆盖写、无幻读；Dekker 模型 58 状态无丢失唤醒，
  去掉 fence 立刻得到 1 个反例。
* `formal/SpscRing.tla`：同一模型的 TLA+ 版本，TLC 跑出 **41/141/417 distinct states**，与 Python
  逐值吻合；`TypeOK / ViewsBound / Bounded / PendingOK / SlotsExact / PublishedAreReal` 全部成立。
* 这套东西的价值不是"证明了这个实现"，而是把**哪几条性质在什么前提下成立**写成了机器可查的形式；
  下一步接 GenMC（容器里拉取失败，见 `formal/README.md` §5.4）才能真正吃到 happens-before 层面。

### 3.4 过程中修掉的真 bug

| 问题 | 后果 | 修法 |
|---|---|---|
| `try_push(span)` 对可能抛异常的拷贝不设防 | 已构造的元素永久泄漏 | `is_nothrow_copy_constructible` 走 memcpy，否则逐条 `try/catch` 只发布成功的部分 |
| 旧动态版构造抛异常时基类析构读未初始化 `slots_` | 未定义行为（`-Wmaybe-uninitialized` 抓到） | `storage_ready_` 守卫 + 成员默认初始化（统一类型后数据区也走同一条路径） |
| 旧动态版的数据区先于基类析构释放 | 元素在已释放内存上析构 | 派生类析构先 `destroy_remaining()`，基类那次变成幂等空操作 |
| `= delete("原因")` 只有 GCC 15+ 支持 | GCC 13/14 编译失败 | `__cpp_deleted_function_with_reason` 探测宏降级 |
| Windows 上临时文件带 BOM 传给 TLC | `parameter Values is not assigned a value` | 统一 `UTF8Encoding($false)` 无 BOM |
| `write()` 未收尾时再 `try_push`/`try_push(span)`/`write` | 覆盖"已构造、未发布"的对象，漏掉一次析构 | 三处加 `pending_` 守卫（生产者私有状态，无需原子） |
| `slots_` 句柄与消费者私有行同一缓存行 | 单条吞吐从 174 掉到 **52 Mops/s** | `alignas(detail::separation_size)` 独占缓存行 + 回归测试 |
| `notify_waiter()` 里"读标志 → 全屏障 → 再读标志" | 屏障放在两次读之间，挡不住任何重排；每次通知白付一次 `mfence` | 改成单次 `relaxed` 读 + 通知；正确性锚点是 `wait` 的原子复查（见 `docs/MEMORY_MODEL.md`） |

---

## 4. 性能

### 4.1 与参考库的横向对比（吞吐，Mops/s，本机绑核 0/2）

| 实现 | 吞吐 | 说明 |
|---|---|---|
| `std::mutex` + `deque` | 12.8 | 锁基线 |
| **本设计** 单条 `try_push`/`try_pop` | **~174** | 严格 ping-pong，最好值；**≈ rigtorp master（约 1.0×，噪声 ±15%）** |
| rigtorp master（真实库） | ~174 | 同档；本机单条档不可分辨 |
| **本设计** `try_push(span)`/`try_pop(span)` 32 | **~350** | 每批只发布一次 |
| **本设计** `write(32)`+`commit` | **~520** | 零拷贝，少一次"调用方缓冲 → 环"的拷贝 |
| LFQueue SPSC batch 32 | ~390 | AVX2 批量拷贝（历史同机数据） |

> 口径：生产者/消费者各绑一核，容量 1024，`probe_pingpong` 取 9 轮里的最好值。
> 单条档在这台 2.4GHz Haswell 上噪声有 ±15%，所以只声称"与 rigtorp 同档"，不声称超越。
> 早期文章复刻（V1–V5）已在 2026-12 从基准代码中全部删除，真实库以 rigtorp master 为那一档的原始实现。

### 4.2 时延（单条在途，ns）

| 实现 | p50 | 说明 |
|---|---|---|
| **本设计** 单条 | **~60–85** | 严格 1 条在途、3 次取最好；与 rigtorp 同档 |
| rigtorp master | 同档 | 本机单条档不可分辨（±15%） |
| `std::mutex` + `deque` | ~1.3 µs | 锁基线（空队列口径） |
| **本设计** `wait_pop` 真睡再唤醒 | ~5.1 µs | 比轮询贵两个数量级，只在确实空闲时用 |

> 早期表格里的 55.1 / 105.2 / 146.6 ns 与动态版行是统一类型重构前的快照，已不再引用；
> 完整时延表见 `BENCHMARKS.md`。

### 4.3 逐 API 成本（单线程，成对操作，ns/次）

| API | ns | 读数 |
|---|---|---|
| `try_pop` 空环拒绝 | 0.65 | 一次 acquire 读 + 比较，失败几乎免费 |
| `size()+remaining_capacity()+empty()` | 0.48 × 3 | 全内联，无原子 RMW |
| `try_push` 满环拒绝 | 1.05 | 一次 acquire 读 + 距离计算 |
| `try_push`+`try_pop` | 2.7~2.9 | 同线程成对，无跨核流量 |
| `write(1)`+`commit`+`front`+`pop_front` | 3.0~3.5 | 零拷贝两段式，比逐条略慢（多一次索引写） |
| `try_push`+`try_pop`（`std::string` SSO） | 6.7 | 成本在字符串构造/析构 |
| `try_pop<T>() -> optional<T>` | 7.9~8.1 | 比引用版贵约 5 ns |
| `consume`（16 条一次） | 1.2/条 | 只发布一次 `tail_` |
| `try_push(span)`+`try_pop(span)`（32 条，单线程成对） | **0.63/条** | 比逐条快 4 倍以上 |
| `wait_pop` 真睡再唤醒 | p50 5.1 µs | 比轮询贵两个数量级，只在确实空闲时用 |

### 4.4 载荷大小扫描（同算法，只改 `sizeof(T)`，单条路径）

| 载荷 | Mops/s | ns/条 | GB/s（单向） |
|---|---|---|---|
| 8 B | 155.1 | 6.45 | 1.24 |
| 16 B | 78.5 | 12.75 | 1.26 |
| 32 B | 22.0 | 45.40 | 0.70 |
| 64 B | 19.4 | 51.53 | 1.24 |
| 128 B | 17.1 | 58.36 | 2.19 |
| 256 B | 15.7 | 63.88 | 4.01 |

**8B → 16B 吞吐精确减半**，说明这一档完全是数据搬运主导（每 8 条 64B 消息搬一次缓存行，16B 就是
每 4 条搬一次，单位时间的行数不变）；再往上 `ns/条` 在 45~64 ns 之间趋平，说明瓶颈从"载荷字节数"
转到"每行的固定成本"（行迁移延迟、拷贝指令、RFO），而此时有效带宽从 1.2 GB/s 涨到 4 GB/s ——
也就是**索引协议的固定开销被更大的载荷摊薄了**。

把这条合成一句可操作的结论：**小载荷（≤16B）瓶颈是数据行，必须靠批量摊薄索引流量；
大载荷（≥64B）瓶颈是行迁移本身，批量的收益回到"每行一次"的水平。**

### 4.5 真实场景（`scenario/` 分组，两个绑核线程 + 手动计时）

裸载荷扫描回答"环本身多快"，场景基准回答"把它放进管线里会怎样"。三个更接近生产的形状：

| 场景 | 吞吐 | 每条约 | 说明 |
|---|---|---|---|
| 行情推送：32B tick，64 条一簇突发 | 96 – 187 M ticks/s（3.1 – 4.9 GB/s，4 轮漂移大） | 5 – 21 ns | 突发让生产者一次占住 64 个槽，索引流量被摊薄，比逐条推快 3~5× |
| 日志事件：96B，消费者逐字读完整条 | 19 – 37 M events/s（0.7 – 1.4 GB/s） | 134 – 137 ns | 这条的 ns/条 ≈ 消费者自己的成本，环不是瓶颈 |
| 任务移交：16B + 轻量哈希 | 137 – 800 M tasks/s | 6 – 20 ns | 抖动最大的一档（处理太轻，调度噪声占比高） |
| 突发时延：空闲 200µs 后推 16 条，消费者**睡** | p50 **9.4 – 12.8 µs** / p99 475 – 664 µs | — | 量的是"睡下去 → 被唤醒 → 出队"；这部分几乎全是内核唤醒成本（MinGW 上是 mutex+condvar 代理，唤醒 ~200µs） |
| 突发时延：同形状但消费者**纯自旋**（`scenario/6`） | p50 **300 ns** / p99 27 – 172 µs | — | 对照基线：环本身"空闲后第一条"就是 300 ns，与 `4` 相减即唤醒成本 |
| 反压：消费者 150ns/条 | 19 – 20 M items/s | 157 – 162 ns | 与纯消费成本几乎相同 ⇒ 环没有额外加价，只是把生产者压回消费端节奏 |

结论：**环的协议开销在真实形状里基本被消费端的成本淹没**；真正会咬人的是"空闲后突发"这一档，
而它的抖动来源是操作系统的唤醒路径，不是环形缓冲的实现。

早期版本 `scenario/4` 曾报 `p50 0.1 – 33 µs`，一度让我以为"Windows 唤醒更快"。真相是
MinGW 把 `sleep_for(200µs)` 退化成了 `Sleep(0)`（定时器粒度 1 ms），生产者根本没停，空闲从未发生 ——
改成忙等 `idle_wait()` 之后，两平台才真正可比。**这也是我加 `scenario/6` 的原因**：没有"不睡"的基线，
就没法把"环慢"和"内核慢"分开。

### 4.6 跨平台：Windows 原生 vs Linux 容器

同一份代码、同一台机器，Linux 侧跑在 `my-ubuntu24`（Docker Desktop，GCC 14.2）：

| 指标 | Windows（MinGW 16.2） | Linux 容器（GCC 14.2） |
|---|---|---|
| 单条吞吐 | 176 – 181 Mops/s | **204 – 232 Mops/s** |
| 批量 32（`try_push(span)`） | 348 – 366 Mops/s | **579 – 656 Mops/s** |
| 批量 32（`write(32)`+`commit`） | **~520 Mops/s** | 同档或更高 |
| 单条时延 p50 | 79 ns | **54 – 80 ns** |
| 空闲唤醒（睡） | 9.4 – 12.8 µs | 23 µs（futex 在虚拟机里） |
| 空闲唤醒（自旋） | 300 ns | 300 ns |

反差最大的是第三方库：`moodycamel` 在 Windows 上 142 Mops/s、Linux 上只有 36；
`rigtorp/SPSCQueue` 反过来（159 → 118）。这类"分块 + 自旋重试"的实现对调度粒度极敏感，
正好说明**把重试策略留在环外面**（`try_push`/`try_pop` 返回失败、调用方自选自旋/阻塞）是对的。

完整表格、容器构建命令与口径陷阱见 [BENCHMARKS.md](BENCHMARKS.md) 与 `tools/run_bench_linux.sh`。


---

## 5. 瓶颈分析：把开销记在账上

### 5.1 每条约 5.7 ns（174 Mops/s）花在哪

| 项目 | 估计 | 依据 |
|---|---|---|
| 槽位写入 + 读回（同一行，跨核） | ~3 ns/条 | 8B 载荷时 6.45 ns/条 vs 单线程 2.7 ns/对 |
| `head_` release 发布 + 消费者 acquire 读 | ~1 ns | 空环/满环拒绝只要 0.65~1.05 ns，说明单次 acquire 读很便宜 |
| 索引缓存刷新 | 摊薄后 <0.5 ns | 深度 33~55 时几乎不触发 |
| 预取 | 省下 ~1.5 ns/条 | 开/关 A/B：109 → 149 Mops/s |

关键读数：**单次 acquire 读约 0.65 ns，一次 release 发布约 1 ns，一次数据行跨核迁移 5~6 ns。**
所以当载荷 ≤16B 时，钱几乎全花在"行"上；索引维护不是瓶颈——这也解释了为什么
"缓存对端索引"在低负载下反而是负优化（V5 的 p50 比 V4 差，但 p99.9 更好）。

### 5.2 为什么批量能到 2.9 ns/条（`write(32)` 到 1.9 ns/条）

32 条一起走：一次 `head_` 发布、一次 `tail_` 发布、8 条消息共用一次行迁移（64B/行）。
于是每条分摊到的"索引 + 行"成本从 ~5.7 ns 掉到 ~2.9 ns；`write(32)` 再去掉"调用方缓冲 → 环"
的一次拷贝，降到 ~1.9 ns。单线程成对操作时没有跨核行迁移，批量成本还能低到 0.63 ns/条（§4.3）。

### 5.3 为什么 `consume` 在这个基准里只有 93 Mops/s

它本身不慢（单线程 1.2 ns/条），慢在**它在回调里把"发布 tail"推迟到整批处理完**：
本基准的消费者在回调里做 `sink += v`，形成依赖链，于是"处理"和"发布"被串行化，
消费者追不上生产者。`try_pop(span)` 先把数据取进数组、再在数组上求和，处理与下一批发布可以重叠。
**结论：要吞吐用 `try_pop(span)`，要"取干净且简单"用 `consume`；两者不是替代关系。**

### 5.4 换成"通用"用法会掉多少（§29 的实测）

| 用法 | 结果 |
|---|---|
| 载荷内联 `std::atomic` | 编译期拒绝（类型不可移动） |
| 原子放外部、载荷持指针（32B） | 21 Mops/s（moodycamel 93） |
| `unique_ptr` 所有权转移 | 4.4 Mops/s |
| 对象回归还生产者（第二条环） | 167–295 → 65–85 Mops/s |
| 两个生产者 + 外部 `mutex` | 1.9–4.1 Mops/s（`deque`+`mutex` 10.6–12.8） |
| 消费者是 `std::function` 每条回调 | 108 Mops/s（模板 `consume` 288） |

教训：**通用的是类型，不是线程模型**；载荷里不要放就地可变状态；消费者要能跟环紧耦合。
基准在 `src/bench/general_bench.cpp`（`--benchmark_filter=general/`），分析见 DESIGN §29。

### 5.5 128B 间距为什么比 64B 好（+40~90%）

实测（内联版，交替编译）：64B 66~77 Mops/s，128B 138~186 Mops/s；数据区单独分配时几乎不受影响
（因为槽位数组离索引很远）。这与 disruptor-cpp 用 `alignas(128)` 的理由一致：
相邻两条索引行落在同一个 128B 预取块里，一侧写、另一侧读时预取器会把"对方的脏行"一起拉过来。
把间距拉到 128B 后两者分属不同预取块，索引行的 ping-pong 才真正隔离。本库现在按
`FRB_FALSE_SHARING_RANGE` 取平台值（x86-64 / aarch64 / ppc64 128B）。

### 5.6 内存摆放这笔隐性账（§19.4）

同一套算法、只改"槽位数组放在哪里"：内联（同一对象里，紧随元数据）155~447 Mops/s，
单独分配 391~447 Mops/s。原因是内联数组的起始地址取决于 `sizeof(对象)`，
可能正好落在让索引行与数据行共享同一组 L2 set/预取块的位置上。
**这不是算法差异，是地址差异**——本库的收法是把数据区在构造时一次对齐分配，
并把基址按 `FRB_FALSE_SHARING_RANGE` 上对齐；`slots_` 句柄再单独占一条缓存行。

---

## 6. 优化历程（每一项都有 A/B）

| 优化 | 手段 | 实测效果 |
|---|---|---|
| 缓存行隔离 | 6 条独立行 + `FRB_FALSE_SHARING_RANGE` 间距 | 单条 +40~90%（对比 64B）；`slots_` 独占行后从 52 回到 174 Mops/s |
| 槽位预取 | 发布后 `prefetch(slot_at(head+1))`，读前 `prefetch(slot_at(tail+1))` | 单条 109 → 149~155 Mops/s（+37~42%），批量持平 |
| 批量发布 | `try_push(span)`/`try_pop(span)` 一次发布；`write(n)`+`commit` 零拷贝 | 逐条 5.7 → 2.9 ns/条；`write(32)` 到 1.9 ns/条 |
| 等待自旋 | `wait_pop` 先 128 次 `pause` 再进 futex | 热路径不再进内核；真睡眠 5.1 µs vs 轮询 55 ns |
| 分配器 | `Allocator` 模板参数，构造时一次对齐分配 | 基址避开"摆放彩票"，批量最好成绩 ~520 Mops/s |
| 异常安全 | 批量拷贝失败只发布成功前缀 | 正确性 + 无性能损失（编译期分支） |

**没有做的事（写下来避免重复讨论）**：粘滞位（"上次空就直读 head_"）、为预取拆分槽位布局、
AVX2 显式批量拷贝。理由都是"收益 < 本机噪声"，且第二条会破坏 `front()` 的语义（槽位指针即数据指针）。

---

## 7. 设计取舍

| 取舍 | 选择 | 代价 | 换取 |
|---|---|---|---|
| 槽位 vs 与容器 | 不用哨兵槽（folly 式） | 需要一次下标归约（4 条 vs 2 条指令，见 DESIGN §32.3） | 容量全部可用，`size()` 精确，容量任意 |
| 容量 | 运行期一个数（每边物理游标处理绕回） | 每次寻址多一条归约（DESIGN §32.3） | 一个类型、任意精确容量 |
| 缓存对端索引 | 生产者/消费者各自缓存 | 低负载下多一次读 | 稳态几乎不回读对端行 |
| 批量 vs 逐条 | 都提供 | 两套代码路径 | 吞吐/简单性各取所需 |
| `optional<T>` 版 `try_pop<T>()` | 提供 | 比引用版贵约 5 ns | 调用点不必先声明 `T` |
| `wait_pop` 的两条路 | 自旋 + `atomic::wait` | Windows 上走 condvar 代理（唤醒约 200µs） | 无第三方依赖 |

---

## 8. 复现

```powershell
# Windows（MinGW GCC 16.2 + xmake）
xmake f -c -m release -y
xmake build frb_test frb_bench
xmake run frb_test                                              # 95/95
build\windows\x64\release\frb_bench.exe --benchmark_filter=throughput --benchmark_min_time=0.3s
build\windows\x64\release\frb_bench.exe --benchmark_filter=latency    --benchmark_min_time=0.2s
build\windows\x64\release\frb_bench.exe --benchmark_filter=api        --benchmark_min_time=0.3s
```

```bash
# Linux 容器（TSan/ASan/Clang/C++20 四套）
docker cp src my-ubuntu24:/work/
docker cp tools/verify_matrix.sh my-ubuntu24:/tmp/v.sh && docker exec my-ubuntu24 bash /tmp/v.sh
```

口径提醒：吞吐是"2 线程手递手、队列处于半饱和"的**饱和吞吐**；时延是"严格 1 条在途的 ping-pong"。
两者不能混着比——文章里 mutex 的 5.9 µs 是"带积压排队"的口径，本表 mutex 的 1.3 µs 是"空队列"的口径。

---

## 9. 下一步（按性价比排序）

1. **换一台干净机器重测**：本机单条档噪声 ±15%，小幅优化无法证伪；128B 与预取的收益需要在
   Xeon/EPYC 上复核（那里 L2 更大、双 socket 的缓存行迁移更贵）。
2. **粘滞位与 `head_`/`tail_` 的 offload 读**（`pause` + 重读）在新机上验证。
3. **MPSC 版本**：沿用本设计的"单调游标 + 每边物理游标"，把 `head_` 换成 `fetch_add`，槽位加 per-slot 序列号
   （Disruptor 的 gating sequence 思路），代价是每槽 8B 额外开销。
4. **GenMC 真跑起来**：容器里 registry 拉取失败，源码构建需要 LLVM 18；跑通后可以验证
   "所有交错下不变量成立"，把 §3.3 的模型验证升级成代码级验证。
5. **AVX2 bulk 拷贝**（学 LFQueue）：现在批量拷贝走 `memcpy`，显式 `_mm256_loadu/storeu` 可能再快一点，
   但预期收益 < 噪声，需在有 AVX2 且噪声小的机器上做。
