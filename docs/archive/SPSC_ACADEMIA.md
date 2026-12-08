# 学术界怎么看 SPSC：模型、算法、可移植性与验证

这一页回答两个问题：

1. **有没有比"双游标环"更好的 SPSC 算法？** —— 没有找到同行评审的替代品；真正有增量的方向是
   批量语义、无界/可扩容、以及验证方法。
2. **本库的正确性主张到哪一步为止？** —— x86-TSO（以及 C11 的 RC11 模型）下有论证与工具证据；
   **ARMv8.3 的 RCpc 是一个已知的边界**，我们没有实机证据，文档不能外推。

标注约定：**[已核实]** 读过原文或可信一手材料；**[待核实]** 只有二手资料、检索结果或未读全文。

---

## 0. 结论速览

- 有界 SPSC 的"两个计数器 + 数据槽"形状来自 Lamport 1977；2005 年之后没有被取代。
  学术界对它的增量主要在**弱内存正确性论证**（Lê 等 2013 的 WeakRB）、**批量语义**（futures linearizability）
  和**验证工具**，而不是换算法。
- 本库的**缓存对端索引**不是工程野路子：WeakRB 明确采用（并归功于 Lee 等 2009 的软件缓存），
  而且论文给了三平台实测（SC 直译只有峰值吞吐的 0.6%–1.25%，加了缓存与批量后达标）。
- **没有** SPSC 有界队列的下界结果（"最少几次原子操作/多少个槽"都没有证明）；
  也**没有**"每消息只用 1 个原子操作"的同行评审 SPSC 算法 —— 标准答案是每操作一 release store + 一 acquire load，
  缓存让它只在必要时才读对方行。
- **没有**任何已发表工作对"有界 SPSC 环 + ARMv8 RCpc"给出正确性证明。
  ARMv8.3 的 `LDAPR` 允许"先 STLR、后 LDAPR"在不同地址上交错，即 C11 的 R→A 顺序不保；
  x86 上验证通过**不能**直接外推到 ARM。
- TSan 只建模 SC 执行、不建模 `atomic_thread_fence`（POPL'17 与 TSan 作者本人都确认），
  所以"TSan 通过"只说明按 happens-before 没有数据竞争，不等于弱内存下正确。
- 能覆盖弱内存的实用工具是 **GenMC**（无状态模型检验，SC/TSO/RA/RC11/IMM）；
  它验证的是**有界客户端**（固定线程数 + 循环展开），不是"任意长度都正确"的证明。

---

## 1. 时间线

| 年份 | 工作 | 与本库的关系 |
|---|---|---|
| 1977 | Lamport, *Proving the Correctness of Multiprocess Programs* | 双计数器环的原型；**用 mod k 计数器，b 个槽就能用满**，没有 N−1 |
| 1983 | Lamport, *Specifying Concurrent Program Modules* | 只给 QUEUE 的时序规约，没有实现 |
| 1991 | Herlihy, *Wait-Free Synchronization* | FIFO 队列共识数 = 2；纯读写寄存器上不能 wait-free 实现队列 |
| 1996 | Jayanti–Tan–Toueg | n 进程非阻塞实现需要 ≥n−1 个对象（不适用于 SPSC） |
| 2005 | Fich–Hendler–Shavit | n 进程队列的 Ω(n) 单操作下界（不适用于 SPSC） |
| 2005 | Chase–Lev | 工作窃取双端队列（不同语义，见 §4.6） |
| 2008 | Giacomoni 等, FastForward | temporal slipping：放宽"写必须落在读之后"的耦合 |
| 2013 | Lê–Guatto–Cohen–Pop, *Correct and Efficient Bounded FIFO Queues* | **WeakRB**：本库缓存索引 + 批量的学术版；C11 下的纸笔证明 + 三平台实测 |
| 2012 | Aldinucci 等, uSPSC | 无界 SPSC 的块池方案（单消费者可安全释放旧块） |
| 2013 | Morrison–Afek, LCRQ | FAA 取票 + 逐槽链接（面向 MPMC） |
| 2017 | RC11（Lahav 等） | C++11 内存模型的修正版；本库文档用的就是它 |
| 2018 | Milman-Sela 等, BQ | 批量队列的形式语义（futures linearizability） |
| 2018 | Pulte 等, ARMv8 多拷贝原子模型 | 解释 ARM 上 `ldar/stlr` 的真实语义 |
| 2019 | Kokologiannakis 等, GenMC（PLDI'19 / CAV'21） | 可对 C11 代码做弱内存模型检验 |
| 2019 | Maffione–Lettieri–Rizzo | Lamport/FastForward 族的 cache-miss 解析模型 + 实测 |
| 2020 | Wang 等, EQueue | 预分配数组内的弹性环（不搬元素） |
| 2021 | Mével–Jourdan, Cosmo | Coq 机器验证的 **MPMC** 有界队列（不是 SPSC） |
| 2024 | Nagar 等, RoboCop | 在 RC20 下检验 Boost `spsc_queue` 的**鲁棒性**（不是证明） |
| 2025–26 | CXL 上的 cMPI、Shadix | 新硬件上"用多条 SPSC 替代 MPMC"的实证 |

---

## 2. 经典模型：Lamport 1977 的真实形状

### 2.1 原文

Lamport 1977（TSE SE-3(2):125–143）给出两个计数器 `s`（写）与 `r`（读），都按 `mod k` 递增（`k > b`），
数据在 `B[0..b-1]`：

- 满：`s - r ≡ b (mod k)`；
- 空：`s - r ≡ 0 (mod k)`。

**容量就是 b，槽位全部可用。** 论文明文假设对 `s`、`r` 的读与写是"不可分割"的（原子寄存器、顺序一致），
完全没有讨论 fence。满时 `goto L` 自旋（阻塞语义）；改成"满/空即返回 false"后每操作有界步数。

### 2.2 "N−1 个槽"是后来的工程变体

把两个索引压进同一个 `[0, N)` 空间、用 `(back+1) % N == front` 判满，就必须留一个空槽 —— 这是
**为了省两个计数器**而做的工程选择，不是 Lamport 的模型。Lê 等 2013 的 Fig.1 采用这种写法并称之为
"Lamport queue"，于是很多资料把它当成"Lamport 队列需要 N+1"。**本库不采用**：单调 64 位游标 +
差值判空满，容量就是 N（任意值，不需要是 2 的幂），可以写满 N 条（见 `docs/MEMORY_MODEL.md` §3）。

### 2.3 为什么两个寄存器就够

SPSC 的每个操作只写**自己的**索引、只读**对方的**索引：

- 生产者写槽位 → `release` 发布 `head`；消费者 `acquire` 读 `head` → 读槽位（消息传递，W→R）；
- 消费者写 `tail` 只需要让生产者知道"这些槽空了"，不需要与数据写有任何顺序。

因此**不需要 CAS**：没有两个线程同时写同一个变量。Herlihy 1991 从另一侧解释了这一点：
FIFO 队列的共识数是 2（能解 2 进程共识，不能解 3 进程），所以它不能用纯读写寄存器做 **wait-free**，
但 SPSC 里两个线程的分工让它只需要"各自写、读对方"，不需要 RMW。 [已核实]

### 2.4 下界：没有针对 SPSC 的结果

检索到的下界都是 n 进程的：

- Jayanti–Tan–Toueg（PODC'96）：n 进程非阻塞实现需要 ≥ n−1 个对象；
- Fich–Hendler–Shavit（FOCS'05）：n 进程队列的单操作时间是 Ω(n)；
- N+1 槽**不是**下界 —— Lamport 原版就能用满 b 槽。

**没有**找到"SPSC 有界队列最少需要几个共享寄存器/几次原子操作/几个槽"的严谨下界。 [已核实检索面]

### 2.5 "每消息只用一次原子操作"？

没有同行评审的 SPSC 算法做到这点。标准形态是：**发布自己索引 = 1 次 release store，读对方索引 = 1 次
acquire load**；缓存对端索引（WeakRB、rtrb、本库）把后者降为"只在判定满/空时才读"。
x86-TSO 下这一对就是普通 `mov`（store-store / load-load 由 TSO 保证），ARM 上要 `stlr`/`ldar`。
只有 CXL 场景（cMPI, SC'25）因为共享内存本身带一致性，才敢完全去掉原子操作。 [已核实摘要]

---

## 3. 弱内存：WeakRB 与本库

### 3.1 C11 公理模型

证明"这段代码在弱内存下正确"的现代做法，是在 C11/RC11 的公理模型里给出 happens-before 与
reads-from 关系，再证明不变式。RC11（Lahav 等, PLDI'17）修正了 C++11 的 SC 一致性问题，
是当前引用最多的模型。

### 3.2 Lê–Guatto–Cohen–Pop 2013（WeakRB）

论文：SBAC-PAD'13, pp.144–151（扩展版 INRIA RR-8365）。它不是"每个 ISA 一个算法"，而是**一份 C11 代码**
靠 acquire/release 在三套 ISA 上生成不同指令。WeakRB 的要点：

| 做法 | 本库对应 |
|---|---|
| 自己的索引用 relaxed 读写 | `head_`/`tail_` 的 relaxed load |
| 对方的索引用 acquire 读 | `head_.load(acquire)` / `tail_.load(acquire)` |
| 发布自己的索引用 release store | `head_.store(release)` / `tail_.store(release)` |
| **软件缓存对方的索引**（归功 Lee 等, ANCS 2009），只在判定失败时刷新 | `prod_tail_cache_` / `cons_head_cache_`，`FRB_CACHE_PEER_INDEX` |
| 批量摊薄同步 | `push_bulk` / `pop_bulk` / `try_claim`+`commit` |

论文的结论（纸笔证明 + 实机）：**SC 直译只能到峰值吞吐的 1.25%（ARM）/ 0.6%（x86）**；WeakRB 三个平台都达到峰值；
批量超过缓存行大小后超过 MCRB（ARM 上 1024B、POWER 上 256B 的批量就 >75% 峰值）。
**没有**"每算法几次原子操作/几条缓存行"的计数型结论。

> 本库的缓存索引此前只能引 rtrb/Agrona；现在可以引 WeakRB + Lee 等 2009，这是"广泛验证"的一部分。

### 3.3 RCpc：ARMv8.3 上 C11 acquire 的真实代价

ARMv8 现为多拷贝原子模型（Pulte 等, POPL'18）。ARMv8.3 的 RCpc 允许 C11 acquire 编译成 `LDAPR`，
而 `LDAPR` **可以与在前的 `STLR`（不同地址）交错误序**：Geeson 的博士论文（UCL, 2026, §3.4.6）用
Téléchat 生成 5200 个 litmus 测试，实测把 `LDAR` 换成 `LDAPR` 后 Store-Buffering 出现 `0-0` 结果
（C11 允许该结果，所以不是 bug），并指出**尚无该映射等价性的形式化证明**。

含义：`release store` → `acquire load` 的 **R→A 顺序在 x86-TSO 有保证，在 RCpc 不保证**。
专门的"某 SPSC 在 ARMv8 上正确/错误"的论文**没有找到**；最接近的是 RoboCop（OOPSLA'24），
它在 RC20 下对 Boost `spsc_queue` 做**鲁棒性检验**（ARMv8.4 实机、每线程 100 万操作），不是正确性证明。

### 3.4 本库依赖哪些顺序（自查表）

| 场景 | 需要的顺序 | 实现 | RCpc 下是否成立 |
|---|---|---|---|
| 生产者发布槽位 | 槽写 → `head` store（W→W，且写可见于读） | `head_.store(release)` | 成立（release store 排序之前的访问） |
| 消费者读槽位 | `head` load → 槽读（R→R） | `head_.load(acquire)` | 成立（acquire 排序之后的访问） |
| 生产者判满 | 读 `tail` → 写槽（R→W） | `tail_.load(acquire)` | 成立（acquire 排序之后的访问） |
| 消费者判空 | 读 `head` → 读槽（R→R） | `head_.load(acquire)` | 成立 |
| 唤醒（Dekker） | `has_waiter_` store → 读 `head`（**R→A**） | 中间有 `atomic_thread_fence(seq_cst)` | 成立（`dmb ish` 是全屏障） |
| 自己发布的索引再读 | 无需与任何访问排序 | `head_.load(relaxed)` | 成立 |

结论：本库**没有**裸依赖"STLR 之后再 LDAPR"的顺序；唯一需要 R→A 的地方是唤醒路径，那里有显式全屏障。
所以按语义推断 RCpc 下应当仍然正确 —— 但这是**推理，不是证据**：我们没有 ARM 实机、也没有 GenMC 的
ARMv8 模型（GenMC 官方只支持 SC/TSO/RA/RC11/IMM，没有 ARMv8/RISC-V）。文档继续保留 **x86-only** 的表述，
并在此处说明边界。 [推理]

---

## 4. "更好"的算法：逐类评估

| 方向 | 代表 | 核心思想 | 对本库的价值 | 代价 |
|---|---|---|---|---|
| 缓存对端索引 | WeakRB、rtrb、本库 | 少读对方缓存行 | **已有** | ping-pong 下缓存会过期（无害，只低估） |
| 批量摊薄 | WeakRB、FastForward、BQ、本库 | 一次发布 k 条 | **已有**（`commit(n)`） | 延迟换吞吐 |
| temporal slipping | FastForward (PPoPP'08) | 写者写到"影子区"，读者按时间戳追 | 高缓存压力流水线可考虑 | 内存翻倍、语义复杂 |
| 无界/可扩容 | uSPSC (Euro-Par'12) | 块池，写满换块，消费者释放旧块 | `spsc_ring_dyn` 的未来方向 | 需要分配器；跨块不连续 |
| 预分配内弹性 | EQueue (IEEE Access'20) | 在大数组内翻倍/减半，不搬元素 | 容量可预估但波动大时有用 | 预分配上限 |
| 批量语义形式化 | BQ (SPAA'18/TOPC'22) | futures linearizability，线性化点=链接整批 | 给 `commit(n)` 一个可引用的语义 | 仅语义，无实现收益 |
| 工作窃取 | Chase–Lev (SPAA'05) | owner 端不同步、只有 thief 用 CAS | 不适合 FIFO 队列 | 需 hazard pointer/epoch |
| 票据 + 逐槽链接 | LCRQ (PPoPP'13) | FAA 取票，槽带 (safe,idx,val) | MPMC 才需要 | 复杂度高 |
| 单生产者多消费者 | FFQ (IPDPS'17)、BLQ (CC'24) | 索引 CAS/批量 | 不是 SPSC 语义 | — |
| 完全去原子 | cMPI (SC'25, CXL) | 共享内存一致性替代原子 | 未来硬件 | 依赖 CXL 语义 |

**结论**：有界 SPSC 没有"更快"的替代算法；能带来数量级收益的只有两件事 —— 批量（已做）和
在弱内存上把同步指令降到最少（已做，WeakRB 同款）。真正的增量在**语义扩展**（无界、弹性、批量形式化）
与**验证**。

---

## 5. 验证：谁证明了什么

### 5.1 GenMC

- 论文：PLDI'19（*Model Checking for Weakly Consistent Libraries*）、CAV'21（工具论文）、TACAS'24（可用性/性能）。
- 支持 SC/TSO/RA/RC11/IMM；**没有** ARMv8/RISC-V 模型（IMM 是面向 ARMv8/POWER 片段的中间模型）。
- **无状态模型检验（SMC）**：必须固定线程数、展开循环（`-unroll`）；PLDI'19 明言只有 loop-free 程序的执行集有限；
  CAV'21 的 flat-combining 队列也要 loop bounding。
- 能穷举**定长 SPSC**上所有执行、检查断言与数据竞争；**不是**任意长度环形缓冲的正确性证明。
- rigtorp/SPSCQueue 就用它验证 RC11 下的有界客户端（`verification/genmc/run.py`），配合 GCC `-fcondition-coverage`
  做 MC/DC 100%。这是目前工业界最接近"完整方法学"的做法。

### 5.2 Verus

官方教程有一节 [producer-consumer queue](https://verus-lang.github.io/verus/state_machines/examples/producer-consumer-queue.html)：
用 `tokenized_state_machine!` 证明**内存安全**（出队返回的 `T` 合法、无 UB），没有证明 FIFO/线性化。
机制见 SosP'24 Verus 论文 §3.4。

### 5.3 其它框架

| 框架 | 队列证明 | 说明 |
|---|---|---|
| Iris | 主教程无 SPSC；[gpfsl 仓库](https://gitlab.mpi-sws.org/iris/gpfsl/-/blob/master/theories/examples/queue/proof_producer_consumer.v) 有"SPSC 客户端"队列证明 | 是否对应已发表论文**[待核实]** |
| RefinedC | 有顺序队列案例（PLDI'21 图 7 "Queue: list segments"） | 并发案例只有 spinlock 与 one-time barrier |
| Perennial | 论文与示例中**无**队列案例 | 全文检索 "queue" 为 0 次 |
| CN | **未找到** | — |
| Cosmo | Mével–Jourdan（ICFP'21）机器验证 **MPMC** 有界队列 | 对象是 MPMC，不是 SPSC |

**未找到任何框架对"有界 SPSC 环形缓冲"发表过完整功能正确性证明**（FIFO + 线性化）。

### 5.4 工业界

- RoboCop（OOPSLA'24）：在 RC20 下检验 Boost `spsc_queue` 的鲁棒性 —— 证伪式，不是证明。
- rigtorp：单线程测试 + 多线程 fuzz + MC/DC + GenMC（见 §5.1）。这是仓库文档，**未见论文记载**。

### 5.5 TSan 的边界

- Lidbury & Donaldson, POPL'17（*Dynamic Race Detection for C++11*）：TSan "只考虑顺序一致的执行，
  没有正确建模 C/C++11 原子操作之间的同步"。
- TSan 作者 Dmitry Vyukov（tsan-dev, 2020-02）确认：独立的 `atomic_thread_fence` 尚未实现，
  TSan 只建模原子 load/store 的 ordering。
- 所以本库的 TSan 结果只覆盖"槽位与索引协议没有数据竞争"；`wait_pop` 的 Dekker 顺序**不在** TSan 能力范围内，
  那部分靠 TLA+/GenMC/纸笔。

---

## 6. 对本库的四条可执行结论

### 6.1 文献引用要补齐（文档改动）

- 缓存对端索引 → 引 WeakRB（Lê 等 2013）与 Lee 等 2009；不要再说"rtrb 的做法"。
- 批量提交 `commit(n)` → 引 BQ 的 futures linearizability 作为语义背书（我们不做形式化，但语义一致）。
- 纠正"Lamport 队列需要 N−1 槽"的说法：那是工程变体（Lê 2013 Fig.1），原文用 mod k 计数器可写满。

### 6.2 可移植性：保留 x86-only，写明 RCpc 边界

在 `docs/MEMORY_MODEL.md` 与 `README` 的可移植性段落里加上 §3.4 的依赖表与结论：
本库不依赖裸 R→A；唯一需要它的唤醒路径有 `seq_cst` fence；但**没有** ARM/RCpc 的实机或工具证据，
所以不声称可移植。要声称时可做两件事：

1. 在 ARMv8 实机上跑 TSan（只证明无数据竞争）与 litmus 级测试；
2. 若 GenMC 未来支持 ARMv8 模型，对 `wait_pop` 的 Dekker 形状做有界检验。

### 6.3 可选：给 `spsc_ring_dyn` 加 uSPSC 式块池

EQueue/uSPSC 能解决"容量要涨"而不搬元素的问题，且单消费者释放旧块的论证很干净（生产者离开旧块后独占）。
**本轮不做**，但它比"再分配 + 迁移"更接近学术界结论；若做，先在 `DESIGN.md` §30 之后记录取舍。

### 6.4 可选：用 GenMC 检验 `try_claim`/`commit` 的有界客户端

本库已有 TLA+ 模型（容量 ≤4、线性化点=游标推进）；GenMC 能补上 **C11 弱内存**这一层。
可行步骤：固定线程 2、容量 4、客户端展开到 4 条、断言"消费序列 = 生产序列"，跑 RC11 模型。
Docker 可用时做（脚本放 `tools/genmc/`），与 rigtorp 的做法一致。

---

## 7. 参考文献

**经典队列**
- L. Lamport. *Proving the Correctness of Multiprocess Programs.* IEEE TSE SE-3(2):125–143, 1977. doi:10.1109/TSE.1977.229904
- L. Lamport. *Specifying Concurrent Program Modules.* ACM TOPLAS 5(2):190–222, 1983. doi:10.1145/69624.357207
- M. Herlihy. *Wait-Free Synchronization.* ACM TOPLAS 13(1):124–149, 1991. doi:10.1145/114005.102808
- P. Jayanti, K. Tan, S. Toueg. *Verifying Implementation Correctness of Non-blocking Data Structures.* PODC'96. doi:10.1145/248052.248105
- F. E. Fich, D. Hendler, N. Shavit. *Linear Lower Bounds on Realistic Implementations of Concurrent Objects.* FOCS'05. doi:10.1109/SFCS.2005.47
- D. Chase, Y. Lev. *Dynamic Circular Work-Stealing Deque.* SPAA'05. doi:10.1145/1073970.1073974
- A. Morrison, Y. Afek. *Fast Concurrent Queues for x86 Processors.* PPoPP'13. doi:10.1145/2442516.2442527

**弱内存与 SPSC**
- P. E. McKenney 等（RC11 前身）与 S. Lahav, V. Vafeiadis, J. Kang, C.-K. Hur, D. Dreyer. *Repairing Sequential Consistency in C/C++11.* PLDI'17. <https://plv.mpi-sws.org/scfix/>
- C. Pulte 等. *Simplifying ARM Concurrency: Multicopy-atomic Axiomatic and Operational Models for ARMv8.* POPL'18.
- L. Geeson. *PhD thesis*, UCL, 2026, §3.4.6（LDAPR 的 litmus 实测）。<https://discovery.ucl.ac.uk/id/eprint/10224678/1/Luke_Geeson_thesis.pdf>
- M. Higham, J. Kawash. *Weak Memory Models and Producer/Consumer Queues.* ISPAN'97. doi:10.1109/ISPAN.1997.645055
- D. J. Aldinucci 等. *Correct and Efficient Bounded FIFO Queues.* SBAC-PAD'13, pp.144–151. doi:10.1109/SBAC-PAD.2013.8（扩展版 INRIA RR-8365, hal-00862450）
- 同组. *uSPSC: An Efficient, Unbounded Single-Producer Single-Consumer Queue.* Euro-Par'12. doi:10.1007/978-3-642-32820-6_65（arXiv:1012.1824）
- J. Giacomoni, T. Moseley, M. Vachharajani. *FastForward for Efficient Pipeline Parallelism.* PPoPP'08. doi:10.1145/1345206.1345215
- T. Maffione, G. Lettieri, L. Rizzo. *Cache-aware design of general-purpose Single-Producer–Single-Consumer queues.* SPE 49(5):748–779, 2019. doi:10.1002/spe.2675
- H. Wang 等. *EQueue: Elastic Ring Queue.* IEEE Access 8, 2020. doi:10.1109/ACCESS.2020.2997071

**批量语义**
- G. Milman-Sela 等. *BQ: A Lock-Free Queue with Batching.* SPAA'18, pp.99–109；TOPC 9(1):5, 2022. doi:10.1145/3512757
- A. Kogan, M. Herlihy. *The Future(s) of Shared Data Structures.* PODC'14.

**验证**
- M. Kokologiannakis, A. Raad, V. Vafeiadis. *Model Checking for Weakly Consistent Libraries.* PLDI'19. doi:10.1145/3314221.3314609
- 同组. *GenMC: A Model Checker for Weak Memory Models.* CAV'21；TACAS'24（可用性与性能）。
- B. Lidbury, A. Donaldson. *Dynamic Race Detection for C++11.* POPL'17. doi:10.1145/3009837.3009857
- K. Nagar 等. *RoboCop: A Robustness Checker for Weak Memory Models.* OOPSLA'24. doi:10.1145/3689802
- Verus 团队. *Verus: Verifying Rust Programs using Linear Ghost Types.* SOSP'24. doi:10.1145/3694715.3695952
- G. Mével, J.-H. Jourdan. *Cosmo: A Concurrent Separation Logic for Multicore OCaml.* ICFP'21. doi:10.1145/3473571
- RefinedC（PLDI'21）、Perennial（OSDI'21）。

**硬件与未来**
- I. Calciu 等. *cMPI: Remote Memory Access at CXL Scale.* SC'25. doi:10.1145/3712285.3759816
- *Shadix: ...* DIMES@SOSP'26. doi:10.1145/3831664.3837788
- *Node Replication: A Technique for Scaling Concurrent Data Structures on NUMA.* ASPLOS'17. doi:10.1145/3037697.3037721

**工业实现**
- rigtorp/SPSCQueue（GenMC + MC/DC）：<https://github.com/rigtorp/SPSCQueue>
- rtrb、crossbeam、disruptor、JCTools、Agrona、folly、DPDK、.NET、Go：见 [SPSC_SURVEY.md](SPSC_SURVEY.md)。

---

## 8. 一句话

> 双游标环仍是学术界与工业界共同的选择；本库的缓存索引与批量在 2013 年就被形式化论证过（WeakRB）。
> 真正的空白是"有界 SPSC + ARMv8 RCpc"的形式化证明，以及 SPSC 的下界 —— 这两件事都还没有人做完。
