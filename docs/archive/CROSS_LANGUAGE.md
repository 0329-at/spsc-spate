# 别的语言怎么做队列

> 这是按"设计哲学"分类的**旧版综述**。要一份只讲 SPSC、逐实现核实、带验证强度与误传纠正的版本，
> 读 [SPSC_SURVEY.md](SPSC_SURVEY.md)（更新、更准确；本文中 crossbeam/JCTools 的若干说法已在那边更正）。

按"谁在付同步的代价"分类，主流实现只有四种哲学。本库是第 2 种。这份文档记录调研结果，
以及哪些做法可以在 C++ 里用、哪些不能。

| 哲学 | 代表 | 同步点 | 代价落在 |
|---|---|---|---|
| ① 槽位戳（per-slot sequence） | Rust `crossbeam::ArrayQueue`、Java `JCTools` | 每个槽位一个序号，`CAS`/`load` 槽位 | 每条消息多一次原子操作，但多生产者也能用 |
| ② 双游标 + 缓存索引 | Rust `rtrb`、Java `Agrona`、本库 | 两个原子游标 + 私有缓存 | 每条消息一次行转移；批量时几乎免费 |
| ③ 锁 + 条件变量 | Go `chan`、C# `Channel<T>`、Python `queue.Queue` | `mutex` + 等待队列 | 每次进出各一次锁；阻塞语义天然正确 |
| ④ 单写者 + 序列屏障 | Java LMAX Disruptor、Aeron | `Sequence` + `SequenceBarrier` | 预分配 + 批量，消费者之间靠屏障排序 |

## 1. Rust

**`crossbeam-queue::ArrayQueue`** —— 直接移植 Dmitry Vyukov 的有界 MPMC 队列。
每个槽位带一个 `stamp = (lap << index_bits) | index`：`stamp == head` 表示"下一条该写这里"，
`stamp == head + 1` 表示"可以读了"。入队是 `CAS(head)` + 写槽 + `store(stamp)`；
它是 MPMC，所以必须每槽一个序号，否则没法解决"两个生产者同时抢同一格"。
**容量其实不必取整**：`one_lap` 取"大于容量的最小 2 的幂"，低位照样能切出 index（这是新版 array_queue 的做法）。

**`rtrb`（以及 `subms-spsc-ring-buffer` 等 SPSC 库）** —— 和本库同构：
生产者缓存消费者头指针、消费者缓存生产者尾指针，**只有缓存说"满/空"时才重新读对方的原子变量**；
发布用 release、读对方用 acquire、读自己用 relaxed；满了就返回错误而不是阻塞。
`rtrb` 还在 API 上区分了 `push`/`write_chunk`（拿一段连续可写内存）——这就是本库 `write()` 的批量版。

**`nexus-queue` 的批评值得记下**：它指出在 ping-pong 场景里"缓存对方索引"永远是**过期的**
（本机实测 `mean_depth` 从 33 到 780 剧烈波动，正是这个原因），于是主张改成 per-slot 序号。
它的理由是"少读一条缓存行"，代价是每条消息多一次槽位原子读。本库的选择相反：
SPSC 下缓存索引几乎总能把原子读摊到"每批一次"，而批量路径下这个优势会放大。
**补记（2026-12 核实）**：该仓库原地址已失效，当前 1.3.1 的 README 已**改回缓存索引**（`local_tail` + `cached_head`/`cached_tail` + 128B 填充），并给出自己的 SPSC 基准——即"逐槽序号优于缓存索引"这个结论已被作者撤回。详见 [SPSC_SURVEY.md](SPSC_SURVEY.md) §4.1。

**这条批评我们做过直接 A/B**（历史开关 `-DFRB_CACHE_PEER_INDEX=0` 已删除，缓存索引现在无条件启用；结论见 [DESIGN.md](../DESIGN.md) §23）：
在本库的代码形态下，关掉它**三种档位全部更慢**，连 ping-pong 的 p50 也从 81ns 退到 89ns
（`frb_single` 吞吐 92→35 Mops/s）。原因是检查落在**自己私有行**（~1ns），省掉的是**对端刚改过的行的
跨核传输**（40–100 cycles）；且缓存只可能低估空间/可读条数，过期只会多读一次对端行，永不越界。
结论：批评成立的前提是"缓存检查要额外原子"，在双侧缓存 + 单向低估的写法下不成立；
`mean_depth` 的剧烈波动是生产者/消费者相对速度的**结果**，不是缓存过期造成的**原因**。


**Rust 的语言红利**：所有权让 `push` 之后生产者拿不到槽位引用，零拷贝的"借用"用生命周期表达；
C++ 里等价物是 `write_span::emplace` 返回 `T*` + 约定"`commit` 前不得再碰环"。

## 2. Java

**LMAX Disruptor** —— 架构上不是"队列"而是"预分配事件环 + 序列屏障"：
`Sequencer` 维护 `cursor`（已发布的最大序号），每个消费者（`EventProcessor`）有自己的 `Sequence`；
`SequenceBarrier` 把"上游必须发布到哪"表达成一组 `Sequence` 的最小值。
生产者先 `next(n)` 拿一段序号（CAS），填事件，再 `publish(seq)`；
多生产者时 `serialisePublishing()` 保证按序号顺序发布（否则消费者可能看到空洞）。
它的卖点全在**批量 + 预分配 + 消费者之间零拷贝传递**上，而不是"入队出队快"。

**JCTools** —— `MpscArrayQueue` 每个槽位一个 `long` 序号（继承 `ConcurrentSequencedCircularArrayQueue`），
`offer` 用**单次 CAS** 抢序号，槽位序号兼作"是否可写/可读"的标记；类名里的 `Mpsc`/`Spsc`/`Spmc` 是四种不同算法，
不是同一份代码加锁。填充靠继承一串 `L0Pad…L3Pad` 超类，每段 128B（效果等价于本库的 `alignas(128)`）。
注意 `SpscArrayQueue` **没有**逐槽序号：它只有两个索引 + lookahead，用 `null` 判空。

**Agrona / Aeron** —— `OneToOneRingBuffer` 是**消息式**的：每条消息带 length/type/correlation id，
消费者按"读 4 字节长度 → 读消息体 → 提交"推进；`OneToOneConcurrentArrayQueue` 才是对象队列。
Aeron 的环还处理"消息跨越 ring 末尾"（padding 记录）——这是本库 `try_push(span)` / `write(n)` 分两段写入的同款问题。

**Java 的语言债务**：没有值类型（直到 Valhalla）、没有布局控制、GC 会移动对象，
所以它们必须把"填充"和"对象分配"当成一等公民来设计；`long` 序列号 + 数组下标 + 填充，
本质是在模拟 C++ 的 `T*`。

## 3. Go

`chan` 是**带锁的环形缓冲**：`hchan` 里有 `buf` + `sendx`/`recvx` + `qcount`，
一把 `lock` 保护所有字段，阻塞靠 `sudog` 等待队列（发送队列、接收队列）。
所以 Go 的 channel 在语义上等价于"mutex + 条件变量"，性能上远不如无锁环——
但它的 API 设计（`select` 多路复用、缓冲/非缓冲、关闭语义）是别的语言都想抄的。
Go 社区要高性能时会绕开 `chan`，用 `sync/atomic` 手写 SPSC。

**对 API 的启发**：`select` 的"多路等待"我们没有；本库用 `wait_pop_for` 的返回值让调用方自己组多路。

## 4. C# / .NET

`System.Threading.Channels` 的 `BoundedChannel<T>`：`Deque<T>` 存数据 + `TaskCompletionSource` 排队等待者，
`BoundedChannelFullMode` 决定满了是**等**、**丢最旧**还是**丢最新**——这三个模式值得 C++ 库借鉴
（本库只支持"等/失败"，丢旧值要用户自己 `pop` 一次）。
`Channel<T>` 的 API 是 `WriteAsync`/`ReadAsync`/`TryWrite`/`TryRead`/`Completion`，
把"阻塞"表达成 `Task`，天然支持超时与取消（`CancellationToken`）——这正是 `wait_pop_for` 想解决的问题。

## 5. JavaScript

`SharedArrayBuffer` + `Atomics` 是浏览器里唯一的共享内存原语，`Atomics.wait/notify` 就是 futex 的
JS 版本，而且**必须先 `Atomics.load` 拿到期望值再 `wait`**——和本库"拿旧值去 `wait`、内核复查"的形状一样。
IREE 的 JS 后端就在 `SharedArrayBuffer` 上手写了 SPSC 环（`[0]=head, [1]=tail, [2]=futex`，容量必须是 2 的幂），
注释里明确写"`Atomics.wait` 的期望值不匹配会立刻返回，因此不会丢唤醒"——这是对本库 `docs/MEMORY_MODEL.md`
第 4 节结论的独立印证。

JS 的限制很硬：没有指针、没有真实线程可见性控制（只有 `Atomics` 那几个操作），所以只能做
"索引 + 固定长度数组"，这也是为什么它的环基本都是 `Int32Array`。

## 6. 其它

- **Python**：`queue.Queue` 用 `threading.Lock` + `Condition`；GIL 让"无锁"没有意义，
  真并行要走 `multiprocessing`（共享内存 + 管道），那是另一套语义。
- **Swift**：`Atomics` 包提供 `ManagedAtomic`，社区 SPSC 环的写法和 Rust 一致（缓存索引 + acquire/release）。
- **OCaml 5**：`Domain` + `Atomic`，同样有 SPSC 环的库，思路相同；OCaml 的 GC 让"槽位里放对象"比 C++ 便宜
  （没有析构），但也就没法预分配。

## 7. 综合：本库的位置

| 维度 | 本库的做法 | 与谁一致 | 与谁不同 |
|---|---|---|---|
| 同步 | 双游标 + 双侧缓存索引，release/acquire | `rtrb`、`Agrona`、rigtorp、folly | boost / JCTools SPSC / DPDK（不缓存对端） |
| 阻塞 | `wait`/`wait_pop_for`，标志只是提示 | JS `Atomics`、C++20 `atomic::wait` | Go/C#（锁 + 等待队列） |
| 载荷 | 槽内就地构造，`write(n)`/`commit` 两阶段 | Disruptor（预分配事件） | Java/C#（对象引用，需要额外包装） |
| 批量 | `try_push(span)`/`try_pop(span)`/`read`/`consume` | Disruptor、`rtrb` 的 chunk | Go/C# 最多有 `TryWrite` 单条 |
| 内存布局 | `FRB_FALSE_SHARING_RANGE`（x86 128B）分离 6 条索引行，槽位紧凑 | `@Contended`、`CachePadded` | GC 语言无法控制槽位生命周期 |
| 容量 | 运行期构造参数，**就是请求值**（任意精确，不取整、留哨兵槽） | rigtorp、`rtrb`、boost、crossbeam | JCTools、Agrona、Disruptor、DPDK（必须 2 的幂） |

一句话：**API 像 `rtrb`/Go `chan` 一样直白，语义像 Disruptor 一样支持零拷贝与批量，实现像 Agrona 一样抠缓存行。**

## 8. 落地：这份调研直接改了什么

| 来源 | 采纳 | 落地形态 |
|---|---|---|
| `rtrb` / Disruptor 的角色分离 | ✅ | `std::move(ring).split()` 消耗环、交出存储 → `producer<T>` / `consumer<T>`，两个句柄共同拥有存储、方法集互斥（`consumer` 上根本没有 `try_push`/`push`），SPSC 角色写进类型 |
| Disruptor 的 `next(n)` / `publish` | ✅ | `write_span` / `write(n)`：一次占 n 槽，`emplace` 就地构造，`commit(k)` 只发布前 k 条；`size() > k` 的尾巴立即销毁；`write(n)` 与单条 `try_push`/`push` 共用 `pending_` 互斥 |
| `rtrb` 的 `write_chunk` / `read_chunk` | ✅ | 写入侧是 `write(n)` → `emplace` → `commit`/`abort`；读取侧沿用 `read(max)` + `pop_front(n)`（句柄上同名） |
| C# 的 `BoundedChannelFullMode` | ❌ | 丢旧值需要"生产者能安全回收消费者尚未读的槽"，在无锁 SPSC 里要么加协议要么靠调用方 `try_pop` 一次；留给使用方组合 |
| 每槽序号（crossbeam MPMC / JCTools MPSC） | ❌ | 它是为多生产者付的代价（每槽 CAS/原子读）；SPSC 用双侧缓存索引即可，实测批量下多读一条行更亏 |
| Disruptor 的 `SequenceBarrier` | ❌ | 那是"多个消费者按序处理"的机制；单消费者下 `tail_` 本身就是屏障 |
| Go `chan` 的 `select` | ❌ | C++ 里没有等价的语法原语；用 `wait_pop_for` 的超时返回值让调用方自己组多路 |

### 实测：`write(32)` 比 `try_push(span)` 快多少

同一批量（32）、同容量、同一机器（Haswell 2.4GHz，绑核 0/2，`probe_pingpong` 口径）：

| 变体 | 吞吐 |
|---|---|
| `try_push(span)` + `try_pop(span)` | ~350 Mops/s |
| `write(32)` + `commit`，`read`/`pop_front` | **~520 Mops/s** |

差的不是原子操作，而是**一次多余的拷贝**：`try_push(span)` 要先把消息攒进调用方的缓冲区、再整体拷进环；
`write(n)` 让对象直接构造在最终位置。这也解释了为什么 Disruptor 把 `next(n)` 当主入口而不是 `publish(T)`。

## 参考

- crossbeam `ArrayQueue`（Vyukov bounded MPMC，槽位 stamp）：<https://docs.rs/crossbeam-queue/latest/crossbeam_queue/struct.ArrayQueue.html>
- Vyukov 的有界 MPMC 队列原文：<http://www.1024cores.net/home/lock-free-algorithms/queues/bounded-mpmc-queue>
- `rtrb`（SPSC，缓存索引）：<https://docs.rs/rtrb/latest/rtrb/>
- `nexus-queue` 0.x 对"缓存索引"的批评（**1.3.1 已改回缓存索引**，见 [SPSC_SURVEY.md](SPSC_SURVEY.md) §4.1）：<https://docs.rs/nexus-queue/0.2.3/nexus_queue/>
- LMAX Disruptor 用户指南（Sequence / SequenceBarrier）：<https://lmax-exchange.github.io/disruptor/user-guide/>
- JCTools `MpscArrayQueue`：<https://javadoc.io/doc/org.jctools/jctools-core/latest/org/jctools/queues/MpscArrayQueue.html>
- Agrona 并发数据结构（OneToOneRingBuffer）：<https://aeron.io/docs/agrona/concurrent/>
- Go `hchan` 源码：<https://github.com/golang/go/blob/master/src/runtime/chan.go>
- .NET `BoundedChannel`：<https://github.com/dotnet/runtime/blob/main/src/libraries/System.Threading.Channels/src/System/Threading/Channels/BoundedChannel.cs>
- IREE 的 JS SPSC 环（`Atomics.wait` + 期望值复查）：<https://github.com/iree-org/iree/blob/main/runtime/src/iree/async/platform/js/proactor_ring.mjs>
