# frb::spsc_ring 设计总览

> 一页纸看懂这个库"为什么是这样长成的"，并给出通读顺序。
> 细节在 `DESIGN.md`（34 节，按时间顺序）、`docs/API.md`（逐接口参考）、
> `docs/MEMORY_MODEL.md`（内存序论证）、`SUMMARY.md`（数据汇总）。
> 本文只做**地图**：设计决定、它们的理由与代价、验证方式、以及从哪儿开始读。

---

## 0. 一句话

**一个 header-only 的 C++23 SPSC 环，用"单调游标 + 每边物理游标 + 双侧索引缓存 + 两条 release/acquire 边"实现，
在保证零数据竞争的前提下，单条通路与 `rigtorp::SPSCQueue` 同级（约 1.0×，噪声 ±15%），
批量 32 条约 350 Mops/s，`write(32)+commit` 约 520 Mops/s。**

它不追求"比所有人都快"：单条档位在噪声内与 rigtorp 并列，
真正的结构性优势在**批量与零拷贝的 `write_span` 路径**（省掉一次拷贝、每批一次发布），
以及**可验证性**（模型穷举 + 四套 sanitizer 全绿）。

---

## 1. 适用边界

| 是 | 不是 |
|---|---|
| 恰好一生产、一消费的**线程间**数据通路 | 多生产者 / 多消费者（留了扩展点，没做） |
| 单条延迟敏感（p50 约 60–85 ns，环空时直接走自旋） | 跨进程共享内存（要额外的生命周期管理） |
| 批量/零拷贝/`write_span` 就地构造（行情、日志、任务分发） | 容量按需无限增长（环容量固定，满了由调用方决定背压策略） |
| `T` 满足 nothrow 构造/析构/赋值（编译期检查） | 会抛异常的析构（C++ 本来也不允许） |
| `T` 是值类型，不含跨线程共享的可变状态 | 载荷内联 `std::atomic`/`std::mutex`（类型不可移动，编译期拒绝）；对象需要归还生产者、消费者是类型擦除回调、多生产者（见 DESIGN §29 实测） |

线程约定：生产者线程只碰生产侧接口，消费者线程只碰消费侧接口。
**`split()` 交出的两个句柄把这条约定写进类型**（`producer<T, Allocator>` 只有写方法，`consumer<T, Allocator>` 只有读方法），
而 `spsc_ring` 本身**只拥有存储**——读写方法根本不在环上，所以“绕过句柄直接 `q.try_push`”是编译错误，而不是靠纪律。

---

## 2. 结构一图

```
                 生产者线程                                消费者线程
        ┌──────────────────────┐                 ┌──────────────────────┐
        │ head_  (release 写)  │ ─── 发布 ────►  │ head_  (acquire 读)  │
        │ prod_tail_cache_     │                 │ cons_head_cache_     │
        │ pending_ / write_span 态│                 │                      │
        └──────────┬───────────┘                 └──────────┬───────────┘
                   │ 写 slots[write_phys_]                │ 读 slots[read_phys_]
                   ▼                                        ▼
        ╔═══════════════════════════════════════════════════════════════╗
        ║  slots_[0 .. capacity-1]   ← 原始存储 + construct_at/start_lifetime_as ║
        ╚═══════════════════════════════════════════════════════════════╝
                   ▲                                        ▲
        ┌──────────┴───────────┐                 ┌──────────┴───────────┐
        │ tail_  (acquire 读)  │ ◄─── 释放 ────  │ tail_  (release 写)  │
        │ （只在判满时刷新）    │                 │ （每次成功取走发布）  │
        └──────────────────────┘                 └──────────────────────┘

内存布局（套用 `FRB_FALSE_SHARING_RANGE`：x86-64 / aarch64 / ppc64 128B、s390x 256B、其它 64B）：
  行A head_ | 行B tail_ | 行C has_waiter_ | 行D 生产者私有 | 行E 消费者私有 | 行F 数据区句柄 slots_ | 数据区 slot<T>[]
```

两条 happens-before 边承担全部正确性：

1. 生产者：`构造 slots[head]` → **`head_.store(head+1, release)`**；消费者：**`head_.load(acquire)`** → 读槽位。
2. 消费者：`读走 slots[tail]` → **`tail_.store(tail+1, release)`**；生产者：**`tail_.load(acquire)`** → 复用槽位。

其余读写全是 `relaxed` 或普通访问；`seq_cst`（一次 store + 一次 fence）只出现在**唤醒慢路径**。

---

## 3. 六个核心设计决定

### D1 单调游标判空满，每边一条物理游标寻址，而不是"回绕的索引 + 牺牲一个槽"

- **问题**：文章的实现用 `size_t` 回绕索引并保留一个空槽区分满/空。
- **选择**：`head`/`tail` 是**单调递增的 64 位游标**，`size = head - tail`；
  槽位下标由每边私有的物理游标给出（`phys += n; if (phys >= capacity) phys -= capacity;`）。
- **理由**：①可用容量就是 `capacity`，不浪费槽位（对 96B 载荷=白送 1 条）；②"满/空"用差值判定，判定逻辑是一个减法；
  ③单调游标天然无 ABA（消费者看到 `head` 只增不减）；④容量任意，不需要是 2 的幂、也不做除法（D1′）。
- **代价**：每次推进物理游标多一次比较（2 的幂容量下比掩码版多一条 cmp/cmov，实测在噪声内）；
  `T` 的槽位按 `alignas(T)` 排布。

### D1′ 容量任意：物理游标取代 `& (capacity-1)`

- **问题**：`& (capacity-1)` 要求容量是 2 的幂，`bit_ceil` 取整最多浪费一半槽位（`1025 → 2048`）；
  精确容量若用 `% capacity`，静态版编译器能生成乘倒数，运行期版本则是真除法。
- **选择**：每边一条物理游标，取值恒在 `[0, capacity)`；推进时"加完再判断是否越界、越界减一次"。
  关键观察是每次最多推进 `capacity`，所以减一次一定回到范围内 —— 无循环、无除法、无分支（编译成 cmp + cmov）。
- **代价**：每个槽位访问多一次 compare；批量路径每个批次只推进一次，几乎不付。
  与 rigtorp 的做法（保留一个 slack 槽、`nextWriteIdx == capacity` 即回绕）相比，我们不浪费槽位，容量语义就是请求值。

### D2 六条缓存行分离，128B 间距

- **问题**：`head`/`tail` 被两个线程同时读写，若与对方的私有缓存同行，每次写都会把对方正在读的行打回 shared/modified 迁移。
- **选择**：`head_`、`tail_`、`has_waiter_`、生产者私有（`prod_tail_cache_`+`pending_` 态）、消费者私有（`cons_head_cache_`）、
  数据区句柄 `slots_` **各占一行**，且行间用 `separation_size`（= `FRB_FALSE_SHARING_RANGE`；x86-64/aarch64/ppc64 默认 128）隔开。
- **理由**：私有缓存只被自己写，若与共享行同行，对方的写会让它失效——V5 的收益就没了。
  128 而不是 64 是实测：x86 相邻行预取器按 128B 块取，64B 间距下实测慢 **2.3×**（DESIGN §19.3、§21）。
  数据区句柄单独一行同样是实测要求：它曾与消费者私有行同线，单条从 174 掉到 52 Mops/s（DESIGN §34.5）。
- **代价**：每个环多占 6 行（x86 上 ~768B）；对单条路径是净赚，对"小对象 + 超高频率"也是赚。

### D3 双侧缓存对端索引（只在判定满/空时刷新）

- **问题**：每次 push 都要 acquire 读对端游标 = 每次一条缓存行跨核迁移（40–100 cycles）。
- **选择**：两侧各自缓存对方的游标；**缓存值只可能低估可用空间**，所以"判定成功"永远不会越界，
  只有在缓存说"满了/空了"时才真正 acquire 读一次对端。
- **理由**：省掉绝大多数跨核行传输；而缓存的过期性只带来"多读一次"，不带来错误。
  ping-pong 场景（队列几乎空/满）下依然净赚——实测关掉缓存后单条 92→35 Mops/s、p50 79→89 ns（DESIGN §23，回应 nexus-queue 的批评）。
- **代价**：读者看到的 `size()`/`empty()` 是**近似值**（文档里明确写"观测接口"）。

### D4 release/acquire 是最小充分集，唤醒只是"提示"

- **问题**：什么时候需要 `seq_cst`？
- **选择**：数据通路只用 release/acquire；唤醒路径用"`has_waiter_` relaxed 读 → 若有人在等则 store(false) + `notify_one()`"，
  消费者侧是 `store(true, relaxed)` + `fence(seq_cst)` + 复查 `head_`，再 `wait`。
- **理由**：`atomic::wait(old)` 在阻塞前会对 `head_` 做一次原子复查（Linux `FUTEX_WAIT` 比较 expected），
  所以"生产者读到过期 false 漏通知"不会造成永久睡眠——**标志只是减少系统调用次数的提示**。
  原注释里"标志与屏障缺一不可"是过度断言，已在 DESIGN §6 / `docs/MEMORY_MODEL.md` 更正。
- **代价**：Windows 上 `atomic::wait` 是 libstdc++ 的 mutex+condvar 代理（等待期间 0% CPU，唤醒约 200µs），
  Linux 上是真 futex（1~3µs）。超时等待见 `wait_pop_for` / `wait_pop_until`。

### D5 零拷贝写：`write()` / `write_span`，一次提交

- **问题**：构造 `T` 之后再发布，意味着"对象在环里被构造了一次、在环外又被拷贝/移动了一次"。
- **选择**：`write(n)` 一次拿 n 个槽位的**写视图** `write_span`，`emplace` 顺序就地构造，`commit(k)` 发布前 k 条，
  不 commit 就析构 = 自动 `abort()`（已构造的元素销毁、游标不动）；单条零拷贝就是 `write(1)` + `emplace` + `commit()`。
- **理由**：省掉"调用方缓冲区 → 环"的一次拷贝；批量场景下每批只做一次 release 发布。实测 write32 **约 520 Mops/s** vs bulk32 **约 350**。
- **代价**：`write_span` 是 RAII 对象，必须"用完提交或让它析构"；`size()` 是**已构造条数**，能写多少看 `capacity()`（`docs/API.md` 列为常见坑）。

### D6 单一类型 + 分配器 + 句柄 + 命名纪律

- **问题**：静态容量（编译期 N）与动态容量曾是两套类型，算法要共用就得 CRTP，用户还要记住两个名字；
  更早的形态还让“环自己 push/pop”与“split 出句柄”并存，生产线程可以绕过句柄直接 `q.try_push`，所有权约定形同虚设。
- **选择**：**只有一个环类型** `spsc_ring<T, Allocator>`，容量是运行期的一个数；绕回靠每边私有的**物理游标**
  （`phys += n; if (phys >= capacity) phys -= capacity;`）而不是 `pos & mask`，所以容量不必取整。
  数据区由 `Allocator` 提供（默认 `std::allocator<T>`），构造时**一次对齐分配**，环只负责持有它直到交出。
  推荐入口是 `std::move(ring).split()`（也可以 `frb::make_ring_pair<T>(n)` 或静态 `spsc_ring<T>::split(n)`）：
  环被消耗成空壳，存储由两个 move-only 句柄共同拥有（rtrb / Disruptor 的做法）。
- **理由**：一个名字、任意精确容量；数据区基址在构造时按 `FRB_FALSE_SHARING_RANGE` 上对齐，把"内存摆放彩票"压到最小（DESIGN §30、§34）。
- **代价**：运行期容量比 `constexpr N` 每次寻址多一条归约（约 2–3 cycle，批量路径摊平）；不再有"编译期全常量折叠"的版本。
- 命名与可见性：写侧 `try_push`（非阻塞）/ `push`（满则自旋）/ `try_push(span)` / `write`，读侧对应 `try_pop`（非阻塞）/ `pop`（空则自旋）/ `try_pop(span)`；`try_` 前缀统一表示“非阻塞、失败即返回”，裸名表示“自旋等待”；
  **这些方法只在句柄上**（写方法在 `producer`、读方法在 `consumer`），环上已经没有读写方法；
  两侧句柄给出同一组五个观测方法（`size` / `empty` / `full` / `remaining_capacity` / `capacity`）；
  内部调优项（行间距、预取、等待自旋、`detail` 常量）不对外暴露。DESIGN §25 / §34 是改名表的来历。
- 数据区摆放：由 `Allocator` 决定；标准分配器只保证 `alignof(T)`，所以构造时多要一点 padding 再手动上对齐。
  同一份代码换相位差 1.4–1.7×（DESIGN §30、§32），池/arena 分配器可以把基址固定住。

---

## 4. 正确性靠什么

| 层 | 手段 | 结果 |
|---|---|---|
| 语义 | 95 个 GoogleTest 用例（17 suite），含 `std::deque` 模型对拍、异常前缀、生命周期计数、线程完整性 | 95/95 |
| 数据竞争 | GCC 14 TSan（`setarch x86_64 -R`）、ASan+UBSan+LSan、Clang 18 TSan、Clang 18 编译 | 容器四套快照 69/69、0 告警（P2643 重写前，未随本轮改名重跑）；Windows 侧现为 95/95 |
| 协议 | Python 穷举（`formal/explore.py`）+ TLA+/TLC（`formal/SpscRing.tla`） | 容量 2/3/4 的可达状态数 **41/141/417**，两次独立实现逐值吻合 |
| 论证 | 槽位所有权不变式 + 两条 HB 边 + 唤醒协议 | `DESIGN.md` §5/§6、`docs/MEMORY_MODEL.md` |

**不变式**：`有活对象 ⟺ 下标 ∈ [tail, head)`。
证明要点：生产者只在 `head - tail < capacity` 时写；判满读的是 `prod_tail_cache_`，它**只可能低估**（消费者推进后才更新缓存），
所以"判成功 ⇒ 真的没满"；消费者只在 `tail != head` 时读；两者对槽位的访问被两条 release/acquire 边隔开。

**已知限制**（写进 `docs/MEMORY_MODEL.md`）：
- TSan **不建模 fence**（编译时会警告 `atomic_thread_fence is not supported`），唤醒路径的 fence 由模型穷举覆盖，不由 TSan 覆盖；
- 形式验证只覆盖"判定逻辑 + 唤醒协议"的抽象模型（容量 ≤ 4，数据值抽象），不是 C++ 全语义；
- x86 上没有 TSO 之外的弱序机器可测，ARM 移植需要重新审一遍内存序（已按标准写，理论上可移植）。

---

## 5. API 的四种用法

| 你想要的 | 用法 | 典型成本 |
|---|---|---|
| 一条一条来 | `try_push` / `try_pop`（`try_push(args...)` 同时覆盖拷贝、移动、就地构造；`push`/`pop` 是自旋版） | ~5.7 ns/对；p50 约 60–85 ns（环空自旋） |
| 成批搬 | `try_push(std::span<const T>)` / `try_pop(std::span<T>)` | ~2.9 ns/条（32 条一批） |
| 零拷贝写 | `write(n)` → `emplace(...)` → `commit(k)` / `abort()` | ~1.9 ns/条，约 520 Mops/s |
| 零拷贝读 | `front()` / `read(n)` → `pop_front(n)` | 段内几乎免费 |
| 等数据 | `wait_pop(out)` / `wait_pop_for(out, 50ms)` | 命中自旋 128 次，未命中进内核（Linux futex） |

观测接口（`size`/`empty`/`remaining_capacity`/`full`/`capacity`）是**近似值**，只应作为决策启发式，不要当同步手段。
`clear()` 要求两侧线程都空闲（它会读生产者私有状态，清理未提交的 `write_span`）。

---

## 6. 性能模型：钱花在哪

稳态下每条消息的成本几乎全是**一次 64B 缓存行的跨核迁移**（写方把行拉到 M，读方再拉到自己的 cache）加上两次索引更新：

| 路径 | ns/条 | 说明 |
|---|---|---|
| 单条 `try_push` / `try_pop`（紧耦合 ping-pong） | ~5.7 | 每条一次行迁移，索引开销无法摊 |
| 批量 32 条 `try_push(span)` / `try_pop(span)` | ~2.9 | 每 32 条一次行迁移，索引摊平 |
| `write(32)` + `commit` | ~1.9 | 省掉"调用方缓冲区 → 环"的一次拷贝，仍是每批一次 release |

优化手段按收益排序（每项都有 A/B，见 DESIGN §19、§21）：
批量化（~5.7 → ~2.9 ns/条）> 128B 间距（+40–90%）> 槽位预取（单条 +37–42%）> 索引缓存（关掉 92→35 Mops/s）。
**已经排除的方向**：改内存序（没有更松的了）、去掉索引缓存（更慢）、改对象放栈/堆（无差别）。

---

## 7. 关键数字（本机：i7-4700MQ 4C8T 2.4 GHz，MinGW GCC 16.2 `-O3 -march=native`，绑核 0/2）

| 路径（同机，容量 1024） | Mops/s | 折算 |
|---|---|---|
| **本库 单条 `try_push`/`try_pop`** | **~174** | ~5.7 ns/对 |
| **本库 批量 32 条** | **~350** | ~2.9 ns/条 |
| **本库 `write(32)`+`commit`** | **~520** | ~1.9 ns/条 |
| rigtorp::SPSCQueue 单条 | 同档（≈1.0×，噪声 ±15%） | — |

口径：`probe_pingpong.cpp` 绑核 0/2、单条 ping-pong、取每路 9 轮里的**最好一次**；吞吐是稳态值，不能与文章里带积压的 5.9 µs 混比。
四套 sanitizer 与跨平台数字见 `BENCHMARKS.md`、`SUMMARY.md`。

---

## 8. 通读路线

按兴趣挑一条，每条 20–40 分钟：

**A. 只想用（30 分钟）**
`README.md` §1–§3（设计与 8 段完整示例）→ `docs/API.md` §0–§6（逐接口）→ `examples/07_api_tour.cpp`（可执行文档）。

**B. 想理解设计（1 小时）**
`DESIGN.md` §0（结论先行）→ §4（内存布局）→ §5（索引缓存为什么正确）→ §6（内存序论证）→
§9（阻塞与唤醒）→ §22（句柄与 `write_span`）→ §23（缓存索引的辩护）→ §25（命名与可见性）→ §34（统一类型重构）。
跳过 §10（早期接口草案，已被 `docs/API.md` 取代）、§11（C++26 特性清单）、§12–§15（基准/测试/里程碑的原始计划）。

**C. 想验证它（1 小时）**
`docs/MEMORY_MODEL.md`（谁写谁读、每条原子操作的必要性）→ `formal/README.md`（契约 C1–C7、不变量 I1–I7）→
`formal/SpscRing.tla` + `SpscRing.cfg`（读 20 行核心动作）→ 跑 `bash tools/verify_matrix.sh`（容器内四套，脚本是旧快照）。

**C′. 想知道"学术界怎么看"（30 分钟）**
`docs/SPSC_ACADEMIA.md` §0（七条结论）→ §3.4（本库依赖的顺序 × RCpc 自查表）→ §5（GenMC/Verus/TSan 各证明到哪一步）。

**D. 想看它到底多快（40 分钟）**
`SUMMARY.md` §4–§6（四张数据表 + 记账 + 优化历程 A/B）→ `BENCHMARKS.md`（跨平台）→
自己跑 `xmake run frb_bench -- --benchmark_filter='throughput/2_frb_single|throughput/26_frb_write32'`。

**E. 想接着改（30 分钟）**
`DESIGN.md` §20.1（构造/析构顺序与所有权）、§25（命名纪律）→ `src/frb/spsc_ring.hpp` 的
`has_room_for` / `readable_count` / `write` / `abort_span` 四处私有函数（全库的"骨架"就这四个）→
`SUMMARY.md` §9（下一步清单：粘滞位、offload 读、MPSC、AVX2 批量拷贝）。

---

## 9. 常见误解

| 误解 | 实际 |
|---|---|
| "缓存对端索引会读到过期的满/空判断，导致丢数据" | 不会。缓存只会**低估**可用空间，判定成功即真的可用；过期最多让你多读一次 |
| "为什么不用 CAS？无锁队列不该有 CAS 吗" | SPSC 不需要 CAS：每个游标只有一个写者，release/acquire 就够；CAS 是给多生产者抢同一个位置用的 |
| "容量必须取整成 2 的幂" | 不需要。`spsc_ring<int> r{1000}` 就是 1000 条，`capacity()` 返回 1000；代价是每次寻址多一条物理游标归约（DESIGN §32） |
| "`wait_pop` 靠标志位唤醒，标志丢了就挂死" | 标志只是提示；真正的锚点是 `atomic::wait` 对 `head_` 的原子复查 |
| "`size()` 是精确值" | 近似值（读的是自己的缓存），只适合做启发式 |
| "`write_span::size()` 就是还能写多少条" | 不是。`size()` = 已构造条数，`capacity()` = 本次拿到的槽位数 |
| "通用 = 什么用法都行" | 通用指**类型**：任意载荷都能放，但线程模型固定为 SPSC；多生产者、对象回传、虚回调消费者都有明确代价（DESIGN §29 有实测） |

---

## 10. 文件地图

| 文件 | 内容 |
|---|---|
| `src/frb/spsc_ring.hpp`（约 1300 行） | 全部实现：`spsc_ring`（只拥有存储）/ `producer` / `consumer` / `write_span` / `make_ring_pair` |
| `src/test/*.cpp` | 95 个用例（17 suite） |
| `src/bench/spsc_ring_bench.cpp` | 吞吐 / 时延 / 逐 API / 载荷扫描 + 第三方实现对照 |
| `src/bench/scenarios_bench.cpp` | 6 个真实场景（行情/日志/任务/突发时延/背压/空闲自旋） |
| `examples/01–07` | 每个特性一个最小可运行例子；`07` 是逐接口的可执行文档 |
| `examples/08–10` | 三个复杂示例：行情管道、背压策略、三阶段流水线 |
| `DESIGN.md`（34 节） | 设计与实现的完整决策记录（按时间顺序，越往后越新） |
| `docs/API.md` | 逐接口参考：签名/参数/返回/noexcept/线程归属/示例 |
| `docs/MEMORY_MODEL.md` | 内存序与缓存行论证 |
| `docs/SPSC_SURVEY.md` | 跨语言 SPSC 专项综述（17 个实现、8 个争点、误传纠正） |
| `docs/SPSC_ACADEMIA.md` | 学术视角：Lamport 1977 的真实形状、WeakRB、下界缺失、GenMC/TSan 能力边界、RCpc 警告 |
| `docs/CROSS_LANGUAGE.md` | 跨语言（Rust/Java/Go/C#/JS）同类库的架构对照 |
| `SUMMARY.md` | 数据汇总与优化历程 |
| `BENCHMARKS.md` | 跨平台基准报告 |
| `formal/` | Python 穷举模型、TLA+ 规格、工具路线 |
| `tools/` | 容器验证矩阵、基准运行脚本、README 示例检查脚本 |
