# 各语言高性能 SPSC 实现综述：共识、分歧与已验证的做法

这份文档只谈 **SPSC**（单生产者、单消费者）这一种队列，覆盖 C/C++、Rust、Java、C#、Go、Python、
JavaScript、Swift、Zig 九个生态里**被广泛使用**的实现。目的不是收集 API，而是回答三个问题：

1. 这些实现**真正共享**的设计约束是什么（哪些是数学上必须的，哪些只是习惯）？
2. 它们在哪些地方**故意做了不同选择**，各自的代价与证据是什么？
3. 哪些"业界常识"其实**是误传**（本文用源码与文档逐条核实过）？

> 一句话结论：SPSC 的骨架在所有语言里是同一个（单写者索引 + 单调游标 + release/acquire 两条边 + 槽位与索引分行），
> 真正的分歧只在四处——**要不要缓存对端索引、要不要每槽序号、批量放在哪一层、阻塞怎么做**。
> 而"被广泛使用"和"被验证过"是两件事，第 5 节把各家的验证手段分开列。

---

## 0. 证据分级：什么叫"经过验证"

本文给每个实现标一个证据等级，只标有据可查的：

| 等级 | 含义 | 例子 |
|---|---|---|
| **E1** | 有单元/集成测试 | folly、boost、moodycamel、Agrona、.NET、Go |
| **E2** | E1 + 动态分析（TSan/ASan/Miri）或并发模型检验（loom/jcstress/GenMC） | rigtorp（GenMC + MC/DC 覆盖）、rtrb（Miri + TSan）、JCTools（jcstress + JMH） |
| **E3** | E2 + 大规模生产部署 | DPDK rte_ring、Disruptor（LMAX 交易所）、Agrona/Aeron、Go `chan`、.NET Channel |
| **E4** | E3 + 可复现的形式化/有界模型检验 | rigtorp（GenMC 有界 RC11）、本库（TLA+ 模型的 TLC 穷举） |

两个提醒：

- **"生产在用"不等于"并发正确性被证明过"**。Disruptor、Aeron、DPDK 都是 E3，但它们没有公开的机器检验证明；
  反过来 rigtorp 是 E4，却只是个单头文件小库。
- **loom 不是万能的**：它把 `SeqCst` 按 `AcqRel` 处理（会误报），也不探索 load buffering（会漏报）；
  它只检查用 loom 类型跑在 `loom::model` 下的代码。crossbeam 的 loom 测试只覆盖 `crossbeam-epoch`，
  **没有覆盖 `crossbeam-queue`**——这一点常被误传。

---

## 1. 五条共识：所有 lock-free 实现都这么做

这五条在下面每一个 lock-free 实现里都能找到对应代码，不是本库的私货。

1. **单写单读要被类型系统或结构约束**。Rust 用 `split()` 返回 `(Producer, Consumer)` 且各自 `!Sync`；
   C++ 用两个只暴露一半方法的句柄；Java 靠类名（`OneToOne`、`Spsc`）与文档。
   Go/C#/Python 不做这个约束，因为它们本来就是锁实现，多写也不会坏。
2. **单调游标，不做"读写指针回绕"**。索引只增不减（64 位几乎永不溢出），取槽时才 `& (capacity-1)` 或取模。
   好处是"已用条数 = 写游标 − 读游标"这一句恒成立，空/满判定不需要额外标志位，也不存在 ABA。
3. **两条 happens-before 边，方向相反**：生产者"先填槽、后发布写游标"（release）；消费者"先读发布值、后读槽"（acquire）。
   反过来消费者"先读槽、后发布读游标"（release），生产者"先读读游标、后复用槽"（acquire）。
   自己的游标只 relaxed 读写——多一次 acquire 不会更正确，只会更慢。
4. **槽位就地构造（或明确的所有权转移）**，且"已发布"之前绝不能碰。C++ 用 placement new / `construct_at`，
   Rust 用 `MaybeUninit` + `assume_init`，Java 用预分配对象数组或 off-heap 字节。
5. **索引行与数据区分行**。索引行被两个核反复写，数据行只被一方写；混在一条缓存行里就是伪共享。
   这一点所有实现都做了，只是手段不同（`alignas(128)`、`@Contended`、`PaddingFor32`、手写 7 个 long）。

## 2. 六个实现家族

按"同步代价落在哪里"分类。同一家族的代码形状高度相似，跨家族则连 API 都长得不一样。

### F1 双游标 + 缓存对端索引（最主流）

生产者私有一个"消费者读到哪"的缓存，消费者私有一个"生产者写到哪"的缓存；
只有缓存判断"看起来满/空"时才去 acquire 读对方的原子变量。

| 实现 | 关键事实（源码核实） |
|---|---|
| **rigtorp/SPSCQueue**（C++20，单头文件） | 多分配 1 个 slot 区分空/满；回绕靠 `idx + 1 == capacity` 比较而**不是** mask，所以**容量任意**；两侧各缓存对端索引；索引行按 128B（x86-64/aarch64/ppc64；s390x 256B）对齐，slot 区首尾再填充；发布 release、获取 acquire。API 只有 `emplace/try_emplace/push/try_push/front/pop/try_pop`，**没有批量、没有阻塞**。验证：单线程测试 + 多线程 fuzz + **GCC MC/DC 覆盖率 100% + GenMC 有界 RC11 检验**。 |
| **folly::ProducerConsumerQueue**（C++） | 当前 main 已重构为每侧一个 `Side{records, mask, size, localIndex, remoteIndexCache}`，**每侧整体占一条缓存行**；`uint64` 单调游标，只在索引入数组时 `& mask`；容量取整到 2 的幂，但 `capacity()` 返回请求值，且**没有保留 slot**（容量 3 可写满 3 条，测试里明确断言）；只支持 try 语义，无批量、无阻塞。支持非平凡类型。 |
| **rtrb**（Rust） | 位置在 `0..2×capacity` 区间维护，**不要求容量是 2 的幂**；`Producer` 缓存 `cached_head`、`Consumer` 缓存 `cached_tail`，都允许过期；API 有 `push/pop`、**`write_chunk`（声明式批量写）**、`write_chunk_uninit`（直接给 `&mut [MaybeUninit<T>]` 原地构造）、`read_chunk`、`push_partial_slice`。验证：**Miri（`-Zmiri-preemption-rate=0`）+ TSan**；README 未提 loom。 |
| **ringbuf**（Rust） | `LocalRb` / `SharedRb` / `HeapRb` / `StaticRb`，`split()` 得到两端；缓存是**可选包装** `CachingProd` / `CachingCons`（README 明说"避免反复取对端索引"）；批量 `push_slice/pop_slice`；容量任意。验证仅单测/CI。 |
| **Agrona `OneToOneRingBuffer`**（Java，off-heap） | 三元组：`tailPosition`（写）、`headCache`（生产者私有普通读）、`headPosition`（消费者 volatile 发布）；消息式——8B 头（length + type），**两阶段发布**：先写负长度（release），再写 payload，最后把长度改成正数（release）；读侧见 `length <= 0` 即停；环尾写 padding 记录跳过；容量 = 2 的幂 + `TRAILER_LENGTH`（768B，5 个计数器各隔 2 条缓存行）。 |
| **本库 `spsc_ring`** | 与 F1 同构（双侧缓存、单向低估，缓存对端索引**无条件启用**）；额外提供 `write(n)`/`write_span` 声明式批量、构造时一次对齐分配、`atomic::wait` 阻塞。验证：95 用例（17 suite）、四套 sanitizer、TLA+ 模型 TLC 穷举。 |

**共同点**：每批操作只付一次"对端缓存行传输"；批量越大越接近"无同步"。
**分歧**：容量是否必须 2 的幂（只有 folly 要求）、空/满靠"多一个 slot"（rigtorp）还是"距离比较"（其余）。

### F2 双游标、不缓存对端（每次操作都读对方）

| 实现 | 关键事实 |
|---|---|
| **boost::lockfree::spsc_queue** | 内部 **N+1** 个槽（所以 `capacity<2>` 能连续 push 2 条），**不缓存对端索引**，每次操作直接 acquire 读；`buffer` / `write_index_` / `read_index_` 三段各自 `alignas(cacheline)`；有批量 `push/pop`、`consume_one/consume_all`、range；无阻塞；`T` 需默认构造。测试 22 个用例，随 Boost 多平台回归。 |
| **DPDK `rte_ring`**（SP/SC 模式） | 四游标 `prod.head/prod.tail/cons.head/cons.tail`（32 位，访问时 `& mask`）；SP/SC 路径：自己的 head 用 relaxed、对端 tail 用 acquire、发布 tail 用 release；**默认 count−1 可用**，`RING_F_EXACT_SZ` 才是精确容量；burst 批量 API（一次拿 N 个，天然摊薄对端读）。 |

**为什么它们敢不缓存**：boost 的 API 本来就是"一次一条"，省一条私有行不如省一次判断；
DPDK 全是 burst 接口，一次 burst 只读一次对端，缓存没有意义。

### F3 每槽序号（per-slot sequence）

| 实现 | 关键事实 |
|---|---|
| **crossbeam `ArrayQueue`**（Rust） | **它是有界 MPMC，不是 SPSC**（源码注释："based on Dmitry Vyukov's bounded MPMC queue"）。每个槽 `Slot{stamp: AtomicIndex, value: UnsafeCell<MaybeUninit<T>>}`，`stamp` 高位 lap、低位 index；`one_lap` 取"大于容量的最小 2 的幂"，所以**容量可以不取整**。入队 CAS head + 写槽 + release 存 stamp；出队对称。因为它要解决"多个生产者抢同一格"，必须每槽一个序号。 |
| **JCTools `SpscArrayQueue`**（Java） | **SPSC 版并不带每槽序号**：只有 `producerIndex`/`consumerIndex` + 批量用的 `producerLimit`，槽位是否为空靠 `null` 判断；`offerSlowPath` 先看 `index + lookAheadStep` 那个槽，再回看当前槽（用"提前看一格"换掉序号）。写侧 `putOrderedLong`（lazySet）发布、`getLongVolatile` 获取，**SPSC 路径无 CAS、无 getAndAdd**。逐槽 `long[] sequenceBuffer` 在 `ConcurrentSequencedCircularArrayQueue` 里，是 MPSC/Vyukov 变体才用的。 |
| **JCTools 的填充** | 继承 `L0Pad…L3Pad` 等类，每段 128B（等价于 `@Contended`），把 head/tail 分到不同行。验证：jcstress 并发测试 + JMH。被 Netty **shade** 进 `netty-common`，RxJava/Reactor **vendored** 同名类（都不是 Maven 依赖）。 |

**结论**：每槽序号是 **MPMC 的必需品**，SPSC 里两种做法都能正确：
"序号"把判定摊到槽位（多一次原子读），"双游标"把判定摊到索引行（多一次缓存行传输）。
SPSC 下后者通常更便宜，因为批量时判定可以摊薄。

### F4 序列屏障 + 声明式批量（Disruptor / Aeron）

| 实现 | 关键事实 |
|---|---|
| **LMAX Disruptor** | 不是"队列"而是"预分配事件环 + 屏障"：`Sequencer` 维护 `cursor`（已发布最大序号），每个消费者有自己的 `Sequence`，`SequenceBarrier.waitFor` 取一组 gating sequence 的最小值。生产者 `next(n)` 一次声明 n 个槽、填完再 `publish(seq)` 一次性释放整批。**`SingleProducerSequencer` 只做一次 volatile store，没有 CAS**（多生产者版 `MultiProducerSequencer` 才 CAS 认领槽）。填充：`LhsPadding`/`RhsPadding` 各 7 个 `long`。3.x 用 `UNSAFE.putOrderedLong`，**4.x 已迁到 `VarHandle` 的 release/acquire fence**。验证：JUnit + 性能测试，无形式化证明。 |
| **Aeron** | log buffer = **3 个 term** + 末尾 metadata 的 mmap 文件，term 状态 clean→active→dirty，term 长度必须是 2 的幂（64KB–1GB）。**不是纯 SPSC**：`ExclusivePublication` 是单线程、`ConcurrentPublication` 多线程安全；每个 subscription image 单读者。帧式（变长消息 + 单调 position），面向 IPC/网络而非线程间队列。生产用于交易所类低延迟系统。 |
| **两者共同的可抄点** | ① 批量"声明—填充—发布"三段式（本库 `write(n)`/`write_span` 就是它的线程间版本）；② 生产者不需要 CAS（单写者时）；③ 预分配 + 消费者零拷贝传递。 |

### F5 锁 + 等待队列（语言标准库的主流选择）

| 实现 | 关键事实 |
|---|---|
| **Go `chan`** | `hchan` 有 `qcount/dataqsiz/buf/sendx/recvx` + `recvq/sendq`，**全部由一把 `lock mutex` 保护**；空/满时把 goroutine 包成 `sudog` 入队并 `gopark`，对端 `goready` 唤醒。**不是 lock-free**。`sync/atomic` 没有 acquire/release 参数，原子操作统一 seq-cst，chan 的 happens-before 靠锁。验证：runtime 测试 + `-race`，生产使用极广。 |
| **.NET `Channel<T>`** | `BoundedChannel` = `Deque<T>` + `lock` + `TaskCompletionSource` + 阻塞读写链表；`CreateUnbounded` 默认用 `ConcurrentQueue`，只有 `SingleReader=true` 才用 `SingleConsumerUnboundedChannel` + `SingleProducerSingleConsumerQueue<T>`（分段链表，每段 32 槽的 2 的幂数组，`volatile` head/tail，生产者/消费者各留私有副本，**快路径没有 Interlocked**）——但写侧仍加锁（多写者）。 |
| **Python** | 标准库没有原子类型/内存序。`queue.SimpleQueue` 的 C 实现仍是锁（3.13 用 `PyThread_type_lock` + list）；`multiprocessing.Queue` 走 pickle + 管道 + feeder 线程。**没有被广泛使用的真 lock-free SPSC**，第三方只有小众实现（`spsc-ring-threadsafe`、`ringbuf`），验证薄弱。 |

### F6 分块/分段（不追求单一连续数组）

| 实现 | 关键事实 |
|---|---|
| **moodycamel `ReaderWriterQueue`** | **不是单调游标环**：分块队列（`MAX_BLOCK_SIZE` 默认 512），块内 front/tail 环形索引，每块浪费 1 槽；块对象里 `front+localTail`、`tail+localFront` 各占一条缓存行。同步以 **acquire/release fence** 为主，而不是逐操作内存序。`enqueue` 可扩容、`try_enqueue` 不分配；Blocking 版用 `LightweightSemaphore`（默认自旋 1024 次后阻塞）。**没有批量 API**。测试 18 个用例 + 稳定性测试 + 基准；README 自述只在 x86 实测。 |
| **.NET `SingleProducerSingleConsumerQueue<T>`** | 分段链表（每段一个 2 的幂大小的环形数组，初始 32，满了链上新段）：没有"容量上限"，也没有"整批发布"；快路径无 Interlocked，靠 `volatile` 写 + 私有副本。 |

**分块的意义**：把"一次分配大数组"换成"按需增长"，代价是每次操作多一次指针追（可能 miss），
以及"批量"只能在块内做。没有容量上限的场景它会赢，有硬实时要求的场景它不合适。

## 3. 逐语言速查表

| 语言 | 代表实现 | 索引方案 | 缓存对端 | 填充 | 批量 | 阻塞 | 容量 | 证据 |
|---|---|---|---|---|---|---|---|---|
| C++ | rigtorp/SPSCQueue | 单调游标，比较回绕 | 是 | 128B 双侧 | 无 | 无 | 任意 | E4（GenMC） |
| C++ | folly::PCQ | 单调游标 + mask | 是（Side 结构） | 每侧一条线 | 无 | 无 | 2 的幂 | E1/E3 |
| C++ | boost::spsc_queue | 单调游标 + mask | **否** | 三段 cacheline | 有 | 无 | N+1 槽 | E1/E3 |
| C++ | moodycamel RWQ | 分块，块内环形 | 是（块级） | 块内分行 | 无 | 信号量 | 无上限 | E1 |
| C++ | 本库 | 单调游标 + 每边物理游标 | 是（无条件） | `FRB_FALSE_SHARING_RANGE`（x86 128B） | `try_push(span)`/`write(n)` | `atomic::wait` | 任意（无 slack 槽） | E4（TLC+4 套 sanitizer） |
| C | DPDK rte_ring | 四游标（SP/SC 用两对） | 否 | 独立 cacheline | burst | 无 | 2 的幂（可精确） | E3 |
| Rust | rtrb | 2×cap 位置区间 | 是 | 有 | `write_chunk` | 无 | 任意 | E2（Miri+TSan） |
| Rust | ringbuf | 单调游标 | 可选 | 有 | slice | 无 | 任意 | E1 |
| Rust | crossbeam ArrayQueue | 每槽 stamp（**MPMC**） | 否 | 有 | 无 | 无 | 任意 | E1（loom 只覆盖 epoch，队列没有） |
| Java | JCTools SpscArrayQueue | 单调游标 + lookahead | 否 | 128B 继承填充 | 无 | 无 | 2 的幂 | E2（jcstress+JMH） |
| Java | Agrona OneToOne | 三元组 + 消息头 | 是 | 768B trailer | 消息批 | 无 | 2 的幂+trailer | E3 |
| Java | Disruptor | cursor + Sequence | 屏障 | 2×7 long | `next(n)` | 自旋/屏障 | 2 的幂 | E3 |
| C# | Channel/SPSCQueue | 分段链表或 Deque+锁 | 是（SPSCQueue） | PaddingFor32 | 无 | TCS | 无上限/有界 | E1/E3 |
| Go | `chan` | 环形 buf + sendx/recvx | 否 | 无（锁） | 无 | sudog 队列 | 任意 | E3 |
| JS | IREE `proactor_ring.mjs` | 4 个 int32 头 + 2 的幂 | 否 | 无（Int32Array） | 否 | `Atomics.wait` | 2 的幂 | E1 |
| Swift | 社区 SPSC | 单调游标 | 是 | 有 | 无 | 无 | 任意 | E1（个人项目） |
| Zig | 社区 spsc-queue | 单调游标 | 视实现 | 有 | 无 | 无 | 可 2 的幂/任意 | E1 |

## 4. 八个真分歧

### 4.1 缓存对端索引 vs 每槽序号

**反方主张**（`nexus-queue` 0.x 文档，标题 "Why Per-Slot Sequencing Wins"）：ping-pong 场景下缓存永远过期，
传统实现要碰 3 条缓存行，不如每槽一个序号。

**事实核查**：该仓库原地址已 404，当前 1.3.1 的 README **已经回到缓存索引**（`local_tail`、`cached_head`、
`cached_tail` + 128B padding），并给出 SPSC p50 200 cycles、113M msg/s 的基准。
所以"逐槽序号优于缓存索引"是一个**已被作者自己撤回**的结论。

**本库的 A/B**（历史开关 `-DFRB_CACHE_PEER_INDEX=0`，该宏已删除、缓存索引现在无条件启用；Haswell 2.4GHz，绑核）：关掉缓存后单条 `92 → 35 Mops/s`，
p50 `79 → 89 ns`，p99.9 `135 → 153 ns`。原因是缓存检查落在**自己私有行**（~1ns），
省掉的是对端刚 store 过的 M 态行（40–100 cycles）。且缓存只可能**低估**可用空间/可读条数，
过期最坏是多读一次对端行，永不越界——这是它安全的根据（DESIGN §23）。

**结论**：SPSC 下缓存对端索引通常值；它的前提是"检查不引入额外原子操作"（读私有副本即可）。

### 4.2 SPSC 要不要每槽序号

**不需要**。JCTools 的 `SpscArrayQueue` 就没有（用 `null` 判空 + lookahead），crossbeam 有是因为它是 MPMC。
每槽序号解决的是"多个生产者抢同一格"，单写者下不存在这个问题。

**代价对比**：每槽序号 = 每条消息多一次槽位原子读（且槽位和索引不在同一行）；
双游标 = 每条消息多一次索引行传输，但**可以摊到一批**。批量越大，双游标优势越大。

### 4.3 容量必须 2 的幂吗

**不是**。真正要求 2 的幂的只有：folly（内部 mask）、JCTools、Agrona（2 的幂 + trailer）、Disruptor、DPDK（默认）。
可以任意容量的：rigtorp（多 1 个 slot + 比较回绕）、rtrb（2×cap 位置区间）、boost（N+1 槽）、crossbeam（one_lap）、moodycamel（分块）、
**本库**（每边一条私有物理游标 `phys += n; if (phys >= cap) phys -= cap;`，不取整、也不牺牲 slack 槽）。

**代价**（本库实测，`tools/idx_probe.cpp`，2 亿次链式依赖）：`& (cap-1)` = **2.01 cycles/次**，
`% 1000`（编译期常量）= 3.73、`% cap`（运行期）= 3.62、分支版物理下标 = 3.87、落地版无分支物理游标 = 4.72。
这是**最坏形状**的上界（循环被地址依赖链绑死）；真实环里这条链与缓存行传输重叠，库级 A/B（临时宏换回掩码）**测不出系统差别**。
见 DESIGN §32。

### 4.4 填充：64B、128B，还是"每侧一条线"

- rigtorp：按架构取 128/256/64（x86-64/aarch64/ppc64 128、s390x 256、其它 64）；
- folly：把每侧**所有字段**（records/mask/size/localIndex/remoteIndexCache）塞进一条线；
- JCTools：继承 `L0Pad…L3Pad`，每段 128B；
- Disruptor：7 个 `long`（56B）左右各一组；
- .NET：`PaddingFor32`（32B，为 64B 行服务）；
- 本库：`FRB_FALSE_SHARING_RANGE`（s390x 256 / x86-64、aarch64、ppc64 128 / 其它 64，可 `-D` 覆盖），
  不用 `std::hardware_*_interference_size`（各实现口径不一，且会让 ABI 随 `-mtune` 漂）。

**本库实测**：间距 64B 时吞吐比 128B 慢 **2.3×**（DESIGN §19.3）。
原因在 Intel 上 L2 的相邻行预取器（spatial prefetcher）把"相邻两条 64B 行"当成一对，
索引行与数据行即便不在同一行，也会被当成同一对互相拖拽。**这条是平台相关的**，不是普适真理：
AArch64 上 64B 往往够用，但本库为了不随编译选项漂移，AArch64 也取 128（可用 `-DFRB_FALSE_SHARING_RANGE=64` 覆盖）。

### 4.5 批量放在 API 还是藏在内部

三种层次：

1. **接口级批量**（Disruptor `next(n)`、DPDK burst、boost `push(range)`）：调用方一次给 N 条，库内部只发布一次；
2. **声明式预留**（rtrb `write_chunk`、Agrona 消息批、本库 `write(n)`）：返回一段可写区间 `write_span`，调用方原地构造，再 `commit`；
3. **内部攒批**：接口仍是单条，库自己攒。**没人这么做**——因为发布延迟不可控。

**本库实测**（同机、同容量、同批量 32）：`write(32)`+`commit` **~520 Mops/s** vs `try_push(span)` **~350 Mops/s**，
差约 1.5×。原因很直接：`try_push(span)` 要求调用方先有"源缓冲区"，多一次"调用方缓冲 → 环槽位"的拷贝；
`write(n)` 直接在环槽位上构造。这和 rtrb 提供 `write_chunk_uninit` 是同一个动机。

### 4.6 阻塞：锁+队列、旗标+wait、还是纯自旋

| 做法 | 代表 | 代价 |
|---|---|---|
| 锁 + 等待队列 | Go `chan`、.NET `BoundedChannel`、Python | 每次进出一次锁；但空/满阻塞语义天然正确，还免费获得"多路等待" |
| 旗标 + 内核等待 | 本库 `wait_pop`（`atomic::wait`）、JS `Atomics.wait` | 无锁快路径 + 真睡眠；需要处理"丢了唤醒"（我们靠 `wait` 前对 `head_` 的原子复查） |
| 纯自旋 | Disruptor（消费端 `BusySpinWaitStrategy`）、rigtorp（满时自旋） | 延迟最低，但浪费核；只适合绑核场景 |
| 信号量 + 自旋后阻塞 | moodycamel Blocking 版（自旋 1024 次） | 折中：短等待不吃内核，长等待不烧 CPU |

**本库的两条细节**：
① `has_waiter_` 旗标**只是提示**，正确性锚点是 `atomic::wait(old)` 阻塞前对 `head_` 的原子复查
（Linux `FUTEX_WAIT` 会比较期望值，不等就返回；JS 侧同样如此，IREE 的注释独立印证）。
② C++26 P2643 的 `try_wait/wait_for/wait_until` 在 libstdc++ 16.2 还没实现，
所以 `wait_pop_for` 写成"探测到就用标准定时等待，否则退回自旋 + yield"（见 `docs/CXX26.md`）。

### 4.7 数据区放哪：与索引同一个对象，还是单独分配

绝大多数实现把槽位数组和索引放在**同一次分配**里（folly、rigtorp、boost、本库）。
但也有"索引在栈/堆上，数据区单独分配"的（Agrona 的 off-heap buffer）。
本库当前只有一种形态：构造时把索引与数据区一次分配出来，数据区基址再按 `FRB_FALSE_SHARING_RANGE` 上对齐；
早期版本暴露过两种数据区策略（内联 / 单独分配），已在统一类型重构中删除（DESIGN §34）。

**本库历史实测**（`tools/data_layout_probe.cpp`，同算法、同工作量、8KB 缓冲内 7 个 128B 相位）：
内联环的吞吐随相位在 **92–155 Mops/s** 波动（1.4–1.7×），且"哪个相位快"每轮都不同；
单独分配版稳定在 **153–180**，从没掉到 90 那一档。代价是低负载下多碰一个页，p50 约 +30–40 ns（DESIGN §30）。

**为什么**：分配器一次性决定了"元数据与数据区的页内相位、4K 别名、L1/L2 组索引"，调用方无法控制。
内联的好处是"小对象一次分配、缓存局部性好"；单独分配的好处是"摆放可复现"。

### 4.8 内存序：逐操作最小集，还是 fence 派

- **逐操作**（rigtorp、folly、rtrb、boost、Agrona、本库）：自己的 relaxed、对方 acquire、发布 release；
- **fence 派**（moodycamel 的 `atomic_thread_fence(acquire/release)`、crossbeam 的 `fence(SeqCst)` 空/满判定、nexus 1.3.1）：
  用 fence 包住普通读写，代码更短、更容易讲清"这一段是一个临界区"。

两者都能正确。但有一个工程差别：**TSan 不建模 `atomic_thread_fence`**（GCC 会直接给
`-Wtsan: atomic_thread_fence is not supported`），所以 fence 派的代码在 TSan 下有盲区；
逐操作派可以被 TSan 完整检查。本库选逐操作，一部分原因就是为了让工具能兜住。

## 5. 验证手段对照（谁真的验证过）

| 实现 | 单测 | sanitizer | 模型检验/形式化 | 生产 |
|---|---|---|---|---|
| rigtorp | 功能 + 多线程 fuzz | 未声明 | **GenMC**（有界 RC11）+ MC/DC 100% | 广泛使用（头文件库） |
| rtrb | 有 | **Miri + TSan** | 无 loom | crates.io 常用 |
| ringbuf | 有 | 未声明 | 无 | 常用 |
| crossbeam | 有 | 有 | loom **只覆盖 epoch**，队列没有 | 事实标准库 |
| JCTools | 有 | 有 | **jcstress** + JMH | Netty/RxJava/Reactor（shade/vendor） |
| Agrona | JUnit | 未声明 | 无 | **Aeron 生产（交易所）** |
| Disruptor | JUnit + 性能测试 | 未声明 | 无 | **LMAX 交易所** |
| DPDK rte_ring | `test_ring.c` + 性能/MT/peek 多套 | 未声明 | 无 | **主流数据面** |
| Go chan | runtime 测试 | **-race** | 无 | 极广 |
| .NET Channel | 有 | 有 | 无 | 广泛 |
| **本库** | **95 用例 / 17 suite** | **TSan + ASan + UBSan + LSan（四套）** | **TLA+ 模型 TLC 穷举（41/141/417 状态）** | 未发布 |

**最被验证的三个**：`rigtorp/SPSCQueue`（GenMC + 覆盖率）、`DPDK rte_ring`（生产 + 大规模压测）、
`Agrona/Aeron`（生产 + 单测）。**本库的独特点是"模型 + 工具链"两边都做了**，但没有生产部署。

## 6. 误传纠正（逐条核过源码）

1. **"crossbeam `ArrayQueue` 是 SPSC"** —— 错，它是**有界 MPMC**（Vyukov），源码注释写明；
   SPSC 用法只是"只用两个线程"，算法本身仍要 CAS + 每槽 stamp。
2. **"crossbeam 用 loom 验证了队列"** —— 错，`crossbeam-queue` 的 dev-deps 里没有 loom；
   全仓 loom 测试只有 `crossbeam-epoch/tests/loom.rs`。
3. **"JCTools `SpscArrayQueue` 每槽一个 sequence"** —— 错，SPSC 版只有两个索引 + lookahead，用 `null` 判空；
   每槽 `long[] sequenceBuffer` 在 `ConcurrentSequencedCircularArrayQueue`（MPSC/Vyukov 变体）里。
4. **"boost `spsc_queue` 容量 N−1 可用"** —— 错，它内部是 N+1 槽，`capacity<2>` 能 push 2 条。
5. **"moodycamel `ReaderWriterQueue` 是单调游标环"** —— 错，它是**分块队列**（默认 512/块），块内环形。
6. **"x264 / FFmpeg 里有 lock-free SPSC 环"** —— 未找到。x264 的线程池任务队列用 mutex + cond；
   FFmpeg 的 `AVFifo` 没有任何原子操作，需调用方自己同步。
7. **"nexus-queue 证明每槽序号优于缓存索引"** —— 0.x 的文档这么说，1.3.1 已改回缓存索引。
8. **"Disruptor 单生产者也要 CAS"** —— 错，`SingleProducerSequencer.next(n)` 只有一次 volatile store。
9. **"Go `chan` 是无锁的"** —— 错，一把 `lock mutex` 保护所有字段，阻塞靠 `sudog` 队列。
10. **"`Atomics.wait` 会丢唤醒"** —— 错，`wait` 会比较期望值，不匹配立刻返回；这也是本库唤醒协议的基础。

## 7. 可以直接抄的 8 条，以及不要抄的 5 条

**值得抄**：

1. **`split()` 返回两个角色句柄**（rtrb / ringbuf / Disruptor）：把线程约定写进类型，编译期就排除误用。
   本库的 `std::move(ring).split()` 还额外**消耗环、把存储所有权交给两个 move-only 句柄**，句柄能比环对象活得久。
2. **声明式批量写**（rtrb `write_chunk` / Disruptor `next(n)`）：`write(n)` → 原地构造 → `commit(k)`，省一次拷贝。
3. **多一个 slot 区分空/满**（rigtorp）：不想为 2 的幂付代价时的最简做法（换一次比较）。
4. **每侧一个 `Side` 结构**（folly）：把一侧要用的所有字段放同一条线，比"逐字段填充"更难写错。
5. **消息式帧头 + 两阶段发布**（Agrona）：变长消息、跨环尾 padding、`length` 符号位当提交标记——跨进程 IPC 必备。
6. **屏障/序号表达"消费者之间"的顺序**（Disruptor）：多个消费者要按上游进度推进时，比"再开一条环"更省。
7. **可选缓存包装**（ringbuf 的 `CachingProd/CachingCons`）：让使用者在"低延迟单条"与"高吞吐批量"之间选。
8. **填充按架构选值**（rigtorp）：x86-64/aarch64/ppc64 128B、s390x 256B、其它 64B，而不是写死 64。

**不要抄**：

1. **per-slot stamp 用在 SPSC**：多一次原子读，换不到任何正确性（SPSC 没有抢格问题）。
2. **把阻塞藏在"队列内部自旋"**：调用方无法区分"空"与"忙"，也没法设超时。要么返回失败，要么给 `wait_for`。
3. **GC 语言里把对象引用长期放在环里**（Java/C#）：延长对象寿命、加重 card marking；要么 off-heap，要么预分配。
4. **用 fence 包住所有东西**：TSan 看不到，且容易把"某一段的顺序"误当成"全局顺序"。
5. **无上限扩容的"队列"当 SPSC 用**（moodycamel `enqueue` / .NET 无界 Channel）：扩容路径会分配、会变慢，
   硬实时场景需要固定容量 + 背压。

## 8. 本库在谱系里的位置

| 维度 | 本库选择 | 与谁一致 | 与谁不同 |
|---|---|---|---|
| 索引 | 单调 64 位游标判空满 + 每边物理游标寻址 | rtrb、rigtorp 的"判空满与寻址分离" | folly、JCTools、Agrona、Disruptor（mask） |
| 缓存对端 | 双侧，无条件启用 | rigtorp、folly、rtrb、Agrona | boost、JCTools、DPDK（不缓存） |
| 容量 | 任意，不取整、不留哨兵槽 | rigtorp、rtrb、boost、crossbeam | folly、JCTools、Agrona、Disruptor（必须 2 的幂） |
| 填充 | `FRB_FALSE_SHARING_RANGE`（s390x 256 / x86-64、aarch64、ppc64 128 / 其它 64，可覆盖） | rigtorp（按架构） | .NET（32B）、写死 64 的实现 |
| 批量 | `write(n)`/`write_span` + `try_push(span)` | rtrb、Disruptor | boost（只有 push 批量）、moodycamel（无批量） |
| 阻塞 | `atomic::wait` + 旗标提示 + 定时等待 | JS `Atomics.wait`、C++20 `atomic::wait` | Go/C#（锁 + 等待队列）、Disruptor（自旋） |
| 载荷 | 槽位就地构造，支持非平凡类型 | folly、boost、rtrb | Agrona（off-heap 字节）、.NET（对象引用） |
| 验证 | 95 用例 + 四套 sanitizer + TLA+ 模型 | rigtorp（GenMC）、rtrb（Miri+TSan） | 多数实现只有单测 |

## 9. 参考

**C/C++**
- rigtorp/SPSCQueue — <https://github.com/rigtorp/SPSCQueue>（`include/rigtorp/SPSCQueue.h`，README "Testing" 节）
- folly::ProducerConsumerQueue — <https://github.com/facebook/folly/blob/main/folly/ProducerConsumerQueue.h>
- boost::lockfree::spsc_queue — <https://github.com/boostorg/lockfree/blob/develop/include/boost/lockfree/spsc_queue.hpp>
- moodycamel::ReaderWriterQueue — <https://github.com/cameron314/readerwriterqueue>
- DPDK rte_ring — <https://github.com/DPDK/dpdk/blob/main/lib/ring/rte_ring_core.h>

**Rust**
- rtrb — <https://github.com/mgeier/rtrb>
- ringbuf — <https://github.com/agerasev/ringbuf>
- crossbeam ArrayQueue — <https://github.com/crossbeam-rs/crossbeam/blob/main/crossbeam-queue/src/array_queue.rs>
- loom 的局限 — <https://github.com/tokio-rs/loom>
- triple_buffer（最新值交换，非队列）— <https://docs.rs/triple_buffer>

**JVM**
- JCTools — <https://github.com/JCTools/JCTools/blob/master/jctools-core/src/main/java/org/jctools/queues/SpscArrayQueue.java>
- Agrona OneToOneRingBuffer — <https://github.com/aeron-io/agrona/blob/master/agrona/src/main/java/org/aeron/concurrent/ringbuffer/OneToOneRingBuffer.java>
- Disruptor — <https://github.com/LMAX-Exchange/disruptor/blob/master/src/main/java/com/lmax/disruptor/SingleProducerSequencer.java>
- Aeron log buffers — <https://aeron.io/docs/aeron/log-buffers-images/>

**.NET / Go / Python**
- .NET `SingleProducerSingleConsumerQueue<T>` — <https://github.com/dotnet/runtime/blob/main/src/libraries/Common/src/System/Collections/Concurrent/SingleProducerSingleConsumerQueue.cs>
- Go `runtime/chan.go` — <https://github.com/golang/go/blob/go1.27.0/src/runtime/chan.go>
- CPython `_queuemodule.c` — <https://github.com/python/cpython/blob/v3.13.0/Modules/_queuemodule.c>

**Web / Swift / Zig**
- IREE JS proactor ring — <https://github.com/iree-org/iree/blob/main/runtime/src/iree/async/platform/js/proactor_ring.mjs>
- `Atomics.wait`（MDN）— <https://developer.mozilla.org/en-US/docs/Web/JavaScript/Reference/Global_Objects/Atomics/wait>
- swift-atomics — <https://github.com/apple/swift-atomics>
- Zig `std.atomic.Value` — <https://github.com/ziglang/zig/blob/0.14.0/lib/std/atomic.zig>

**本库内部**
- 设计总览 — [OVERVIEW.md](OVERVIEW.md)
- 内存序与缓存行 — [MEMORY_MODEL.md](MEMORY_MODEL.md)
- 跨语言调研（上一版，按"哲学"分类）— [CROSS_LANGUAGE.md](CROSS_LANGUAGE.md)
- C++26 并发设施 — [CXX26.md](CXX26.md)
