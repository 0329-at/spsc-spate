# 内存序与缓存行竞争：逐条审计

这份文档回答两个问题：

1. 每条原子操作**为什么**是这个内存序，少一条会怎样；
2. 缓存行在生产者/消费者之间**怎么转移**，哪些"共享"是必要的、哪些是可以消掉的。

结论先行：

- 数据通路的 `release/acquire` 配对是**最小充分集**：删掉任何一条，都会在某个架构上丢数据或读到半构造对象。
- 唤醒路径上的 `has_waiter_` 标志**不承担正确性**，它只是"要不要现在叫醒你"的提示。
  正确性的锚点是 `std::atomic::wait(old)` 在阻塞前对目标值的**原子复查**。
  因此上一版在 `notify_waiter()` 里"读标志 → 全屏障 → 再读标志"的写法是多余的（屏障放在两次读之间，
  挡不住任何有用的重排），已经删掉，热路径不再付任何屏障代价。
- 真正影响吞吐的是**缓存行所有权**：每条消息至少要把一个数据行交给对方一次。
  x86 上元数据行之间要拉开 128B（相邻行预取按 128B 块工作），而**载荷槽位要紧凑**（同一行多放几个槽
  能减少转移次数）。这两条方向相反，但作用于不同的行，不冲突。

---

## 1. 谁写谁读

| 内存位置 | 生产者 | 消费者 | 频率 |
|---|---|---|---|
| `head_`（行 0） | 写（每条/每批一次 `release`） | 读（`acquire`，缓存失效时） | 每批 1 次写 |
| `tail_`（行 1） | 读（`acquire`，缓存失效时） | 写（每条/每批一次 `release`） | 每批 1 次写 |
| `has_waiter_`（行 2） | 读（`relaxed`，每次 push） | 写（只在入睡前后） | 罕见 |
| `prod_tail_cache_` / `pending_*`（行 3） | 读写 | 不访问 | — |
| `cons_head_cache_`（行 4） | 不访问 | 读写 | — |
| `slots_[i]`（行 5 起） | 构造 / 析构 | 读 / 析构 | 每条 1 次 |

"行 N"是逻辑上的一条缓存行：`separation_size` 默认 x86 128B、其它平台 64B。

## 2. 每个原子操作的必要性

| 操作 | 内存序 | 少它会怎样 |
|---|---|---|
| P 读 `head_` | `relaxed` | 无影响：只有生产者写它 |
| P 读 `tail_` | `acquire` | 消费者刚销毁的元素，生产者看不到析构结果 → 覆盖一个"还活着"的对象（UB） |
| P 写 `head_` | `release` | 消费者可能在槽位里读到半构造状态（值没落地，索引先到） |
| C 读 `tail_` | `relaxed` | 无影响：只有消费者写它 |
| C 读 `head_` | `acquire` | 与上一条对称：读取未发布的槽位 |
| C 写 `tail_` | `release` | 生产者可能覆写消费者仍在读/正在析构的槽位 |
| 槽位内容 | 普通读写 | 由上面两条 release/acquire 保护（所有权的交接点） |

x86-TSO 上 `release` store 就是普通 `mov`，`acquire` load 也是普通 `mov`（TSO 天然不允许
LoadLoad/LoadStore/StoreStore 重排，只允许 StoreLoad），所以这套配对在本机**零额外指令**；
但代码按语义写，搬到 ARM64 就是 `stlr`/`ldar`。

> ⚠️ **可移植性边界（ARMv8.3 RCpc）**：`stlr`/`ldar` 这一对在 ARMv8.3 的 RCpc 模型下**不保证**
> "先 release store、再 acquire load（不同地址）"的顺序（`LDAPR` 可与在前的 `STLR` 错序）。
> 本库不依赖裸 R→A：唯一需要它的是唤醒路径的 Dekker 形状，那里有 `atomic_thread_fence(seq_cst)`（ARM 上是
> `dmb ish`）。逐条依赖表与结论见 [SPSC_ACADEMIA.md](SPSC_ACADEMIA.md) §3.4；在拿到 ARM 实机/模型证据之前，
> 本库仍标注 **x86-only**。

`seq_cst` 之所以不用在数据通路上：x86 的 `seq_cst` store 会编成 `xchg`（隐含 `lock` 前缀，
20~30 cycles 且 drain store buffer），而 `release` store 是普通 `mov` —— 文章里 V3→V4 的 3× 差距就在这里。

## 3. 槽位所有权：为什么"覆盖"是安全的

不变式：**一个槽位里有活对象 ⟺ 它的下标落在 `[tail, head)` 里。**

- 生产者只在 `head` 处构造，判满用的是 `head - tail == capacity`，所以构造范围不会越界；
- 消费者只在 `tail` 处读、读完立即析构并 `release` 发布 `tail+1`；
- 因此 `head` 处的槽位一定已被消费者析构（或从未用过），就地构造不会覆盖活对象。

关键细节：判满时用的是 `prod_tail_cache_`，它**只可能小于等于真实 `tail`**（每次都是 acquire 读来的），
所以缓存只会让生产者**更保守**（误判为满），绝不会让它写进仍在用的槽位。
反过来，读 `slot` 之前需要的可见性，由那条 acquire 提供：`prod_tail_cache_` 最近一次更新时的
acquire 已经看到了对应槽位的析构。

## 4. 唤醒协议：谁负责正确性

三个角色：

- 消费者：尝试几次 → `has_waiter_.store(true, relaxed)` → `fence(seq_cst)` → 复查 → `head_.wait(head)`；
- 生产者：`head_.store(release)` → 读 `has_waiter_` → 若为真则 `notify_one()`；
- 内核：`FUTEX_WAIT(expected)` / `WaitOnAddress(addr, expected)` **在阻塞前比较当前值与 expected**。

因此即使生产者的通知在路上丢了，消费者带着过期的 `head` 进入 `wait`，内核比较后发现 `head` 已经变了，
会立刻返回 `EAGAIN`，消费者重新 `try_pop` 就能拿到数据。**"丢失唤醒"在这个形状里不可能发生**，
除非 `wait` 的复查本身不是原子的 —— 而标准保证它是。

那 `fence(seq_cst)` 留着干什么？它保证"写标志"排在"读 head"之前（Dekker 形状）。
少了它，消费者可能先读到旧的 `head`、再把标志置真、然后睡下，导致生产者看到标志后
发出一次**来不及**的唤醒，多一次无谓的 futex 往返。也就是说：**屏障影响的是 syscall 次数，不是正确性**。

> 上一版的注释写着"二者缺一不可……会出现丢失唤醒"，这是过度断言，已更正。
> 我们最早在 `formal/explore.py` 的模型 B 里看到"去掉屏障 → 丢失唤醒"，那是因为模型把
> 唤醒实现成了"一次性的通知"，没有建模 `wait` 的原子复查。加入复查语义后，模型 B 也不再出反例。

## 5. 缓存行竞争：到底在争什么

一条消息的生命周期里会发生这些行的转移：

1. 生产者写槽位 → 该行进入 M 态（如果它本来在消费者手里，就是一次 invalidation + 一次传输）；
2. 消费者读槽位 → 该行进入 S 态（又一次传输）；
3. 生产者写 `head_`、消费者读 `head_` —— 只有在消费者的缓存索引失效时才发生，**每批一次**；
4. 消费者写 `tail_`、生产者读 `tail_` —— 对称，**每批一次**；
5. 消费者析构槽位里的对象 → 又是一次写，但和 2 在同一条行上。

所以稳态成本是 **每条消息约 1 次 64B 行传输**（≈ 6~8ns，本机实测 8B 载荷 6.45ns/条）。
这与 LMAX 讲的"吞吐上限 ≈ cache line 传输时间"是同一件事。

由此得到三条实践规则，也正是本库的选择：

| 规则 | 做法 | 依据 |
|---|---|---|
| 元数据行之间拉开 ≥128B | `head_`/`tail_`/缓存字段各占一条 128B 行 | x86 L2 预取按 128B 块取数，`head_` 与 `tail_` 同块会让对方的写把整块打回 S 态；实测 64B 间距慢 2.3× |
| 载荷槽位要紧凑 | 槽位按 `sizeof(T)` 排列，不额外填充 | 一批 8 个 16B 槽位落在同一行里，生产者一次写就是一次传输 |
| 冷热分离 | 私有缓存字段与共享索引分行 | 否则生产者每写一次私有字段都会把 `head_` 所在行拖成 M 态，消费者的读全部 miss |

对照其它实现：boost `spsc_queue` 缓存**两个**索引；folly `ProducerConsumerQueue` 只缓存读索引；
rigtorp `SPSCQueue` 缓存两个并给 `cacheline` 常量；LMAX Disruptor 把 `Sequence` 用 `alignas(128)` 隔开，
并把业务计数器打包进同一条行（"packing counters"）—— 后者是为了让一次写覆盖多个指标，
与本库"批量发布"是同一个思路的不同侧面。

## 6. 怎么验证

| 手段 | 能证明什么 | 不能证明什么 |
|---|---|---|
| TSan（容器内，`setarch x86_64 -R`） | 没有数据竞争（按 happens-before 定义） | **不建模 fence**（会直接告警），无法证明 Dekker 的正确性 |
| 62 个 GoogleTest（含 `ThreadedIntegrity` / `BulkThreadedIntegrity` 每条校验内容） | 端到端不丢不重不乱序 | 极端交错 |
| `formal/explore.py` 模型 A | 索引缓存判空/判满的覆盖写下界 | 内存序 |
| `formal/SpscRing.tla` + TLC | 同模型 A 的独立实现（41/141/417 状态逐一吻合） | 内存序 |
| ASan/UBSan/LSan | 构造/析构配对、无泄漏 | 并发时序 |

内存序这一块，本质上要靠"逐条读指令 + 论证 happens-before"，工具只能当辅助。

## 7. 复现

```bash
# 缓存行间距对吞吐的影响（x86：128 默认 → 64 对照）
xmake f -c --cxflags="-DFRB_CACHELINE_SIZE=64" && xmake build frb_bench
xmake run frb_bench --benchmark_filter='throughput/(2|13)_'
xmake f -c --cxflags="" && xmake build frb_bench

# 唤醒路径：等待策略 A/B（自旋条数）
xmake f -c --cxflags="-DFRB_WAIT_SPIN=0" && xmake build frb_bench   # 完全依赖 futex
```

```bash
# 竞争检测（容器内）
docker cp src my-ubuntu24:/work/ && docker exec my-ubuntu24 bash /tmp/run_tsan.sh
```
