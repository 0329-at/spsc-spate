# fast_ring_buffer — 设计与接口（v6，2026-12）

> 目标：用标准 **C++23** 实现一个**无锁 SPSC 环形缓冲区**（C++26 的 constexpr 原子与定时等待做探测、可用则启用），性能对标
> [David Álvarez Rosa 的文章](https://david.alvarezrosa.com/posts/optimizing-a-lock-free-ring-buffer/)
> 的 V5，同时修掉它在类型要求、容量、异常安全、批量能力上的问题。
> 本文件只讨论**设计与接口**，实现放到 M1 之后。

---

## 0. 结论先行

| 项 | 决定 |
|---|---|
| 并发模型 | v1 只做 **SPSC**（单生产者 / 单消费者），MPSC/MPMC 只留扩展点 |
| 游标 | **单调递增 64 位计数器**判空满 + 每边一条**物理游标**寻址（不是文章那样"浪费一个槽"的 `size_t`） |
| 索引缓存 | 双侧缓存对方索引，**仅在缓存判定"满/空"时才刷新** |
| 内存序 | 自己的索引 `relaxed`，对方索引 `acquire`，发布自己的索引 `release` |
| 槽位存储 | 裸存储 + `std::construct_at`（等价于 placement new），支持**非默认构造**类型；trivially copyable 走 `memcpy` + `std::start_lifetime_as_array`（§28） |
| 容量 | **只有运行期容量**：`spsc_ring<T, Allocator>` 的唯一构造参数；容量就是请求值（任意值，不取整、无哨兵槽，§32、§34） |
| 附加能力 | **在 `split()` 交出的句柄上**：非阻塞 `try_push`/`try_pop` 与自旋版 `push`/`pop`、批量 `try_push(span)/try_pop(span)`、事务写 `write()` + `write_span::commit/abort`、休眠等待 `wait_pop`（`atomic::wait`）；环只拥有存储，读写方法不在环上（§25.6） |
| 交付形态 | header-only（`src/frb/spsc_ring.hpp`），module 包装留到 M5 |

一句话：**用文章 V5 的缓存索引思想，但把索引语义、生命周期、异常安全和批量原语重做一遍。**

---

## 1. 目标与非目标

**目标**

1. 单条 `try_push`/`try_pop` 在 x86-64 上编译成约 18–20 条指令（§35.3），无锁、无系统调用、无内存分配。
2. 吞吐显著超过"每次操作都读对方索引"的朴素实现（文章 V4），逼近 V5。
3. 类型要求宽松：`T` 不需要 default-constructible、不需要 assignable。
4. 语义可验证：FIFO、不丢不重、析构正确、异常安全。
5. 提供批量与零拷贝路径，用于摊销跨核缓存行往返。

**非目标（v1）**

- 不支持多生产者 / 多消费者（见 §14 扩展路径）。
- 不支持"满了覆盖最旧"的丢弃模式（SPSC 下需要 per-slot epoch/seqlock，单独类型实现）。
- 不做 NUMA 绑定、大页、无页错误预热（放到基准章节讨论，不进库）。
- 不追求 ABI 稳定（模板库，header-only）。

---

## 2. 参考实现对比

| 实现 | 并发模型 | 索引方案 | 批量 | 零拷贝 | 备注 |
|---|---|---|---|---|---|
| 文章 V3 | SPSC | `size_t` 索引 + 比较回绕 | ✗ | ✗ | `seq_cst`，35M ops/s |
| 文章 V4 | SPSC | 同上 | ✗ | ✗ | 手调内存序，108M ops/s |
| 文章 V5 | SPSC | 同上 + 双侧索引缓存 | ✗ | ✗ | **305M ops/s**，本文主要参考 |
| [rigtorp/SPSCQueue](https://github.com/rigtorp/SPSCQueue) | SPSC | 环形索引 + `headCache_`/`tailCache_` | ✗ | ✗ | V5 思想的原始出处，带 4 行填充 |
| [folly/ProducerConsumerQueue](https://github.com/facebook/folly/blob/main/folly/ProducerConsumerQueue.h) | SPSC | 32 位环形索引 | ✗ | ✓ `frontPtr()` | 工业级，接口值得抄 |
| [boost::lockfree::spsc_queue](https://www.boost.org/doc/libs/release/doc/html/lockfree.html) | SPSC | 环形 + 缓存索引 | ✓ `produce/consume` | ✗ | 依赖 Boost，容量语义偏重 |
| [moodycamel/ReaderWriterQueue](https://github.com/cameron314/readerwriterqueue) | SPSC | 分块链表 | ✓ | ✗ | 不要求 2 的幂，代价是多一层 |
| [DPDK rte_ring](https://doc.dpdk.org/guides/prog_guide/ring_lib.html) | MPMC | 头/尾 + 128B 对齐 | ✓ **burst** | ✗ | 批量摊销的教科书 |
| [LMAX Disruptor](https://lmax-exchange.github.io/disruptor/) | 多生产者 | sequence barrier + claim/publish | ✓ | ✓ | 批处理与门控序列，映射见 §17 |
| [disruptor-cpp](https://github.com/skynetnext/disruptor-cpp) | 多生产者 | `Sequence` 128B 对齐 + next/get/publish | ✓ | ✓ | 1:1 移植，SPSC 端到端 260 Mops/s |
| [shuraih775/LFQueue](https://github.com/shuraih775/LFQueue) | SPSC / MPMC | 缓存对端索引 + 降低发布频率 | ✓ **bulk** | ✗ | 指针载荷 121 Mops/s，批量 412–681 M |
| [Thetis26](https://github.com/zeta1999/Thetis26-public) | SPSC / MPMC | 全显式内存序 + 形式验证 | ✓ | ✗ | SPSC 最高 379 Mops/s |
| [Vyukov MPMC](https://www.1024cores.net/home/lock-free-algorithms/queues/bounded-mpmc-queue) | MPMC | per-slot `seq` + CAS | ✗ | ✗ | MPMC 的经典解 |

**从中学到的 8 条**

1. **瓶颈是缓存行所有权转移，不是分支。** 谁写谁独占一行；共享的索引行每写一次就 invalidate 对方。
2. **把对方的索引缓存到本地，只在"看起来满/空"时才刷新**，是性价比最高的一步（V4→V5 约 3×）。
3. **批量是第二步**：一次索引交换服务 N 条数据，DPDK 的 burst 就是靠这个把单条成本摊薄。
4. **`seq_cst` 在 x86 上是 `lock xchg`**（~20–30 cycles），V3→V4 的 3× 主要来自这里。
5. **环形索引的两种写法**（浪费一槽 vs 单调计数器）在性能上等价，后者语义更干净。
6. **零拷贝接口**（`write()` → `write_span`）对大对象是刚需，否则每条都要一次构造+析构。
7. **降低发布频率是最大的杠杆。** 本机 32 条一批把 80 → 345 Mops/s（4.3×），比任何指令级微调都值钱；
   LFQueue 的 412 M / 582 M / 681 M 三档也都是靠批量与发布间隔拿到的。
8. **每一条内存序都要显式写出来，并且要能被验证。** Thetis26 用 TLA+/CBMC/GenMC 做形式验证；
   退一步至少要能在汇编里看到"哪里真的放了屏障"（本项目的做法，见 §16）。

---

## 3. 文章 V5 的问题清单（我们要改掉的）

| # | 问题 | 后果 | 我们的做法 |
|---|---|---|---|
| 1 | `std::array<T, N>` 要求 `T` 默认构造 | 启动时构造 N 个元素，析构 N 个；非默认构造类型用不了 | 裸存储 `std::byte` + `std::construct_at`（§28） |
| 2 | `buffer_[head] = value` 要求 copy-assignable | 只能移动的类型用不了 | 原地构造，`emplace` 语义 |
| 3 | 浪费一个槽区分满/空 | 容量 N-1，且需要比较+分支回绕 | 单调计数器，`size = head - tail`，物理游标寻址 |
| 4 | `try_push` 里 `T` 构造抛异常 | 索引已推进 / 槽位半构造 | 先构造后发布，异常时游标不动（强保证） |
| 5 | 无析构语义 | 队列里残留对象泄漏 | 析构时销毁 `[tail, head)` 区间 |
| 6 | `size_t` 索引 | 32 位平台上 4G 回绕 | `uint64_t` |
| 7 | `alignas(std::hardware_destructive_interference_size)` | 该值受 `-mtune`/`-mcpu` 影响，跨 TU 可能不一致（ODR/布局风险） | 不用 `hardware_*_interference_size`：布局只依赖 `detail::separation_size = FRB_FALSE_SHARING_RANGE`（按平台 256/128/64，可 `-D` 覆盖，见 §27） |
| 8 | 无批量、无事务写、无阻塞 | 小对象时每条一次跨核往返；空队列只能空转 | `try_push(span)`/`try_pop(span)`、`write()` + `write_span`、`wait_pop` |

> 第 7 点补充：`std::hardware_destructive_interference_size` 随 `-mtune`/`-mcpu` 变化，
> 一旦进了类的布局就会变成 ABI 变量，所以现已**完全不使用**它（也不再包含 `<new>` 的这组常量）。
> 布局只依赖 `FRB_FALSE_SHARING_RANGE`：s390x 为 256，x86-64/aarch64/ppc64 为 128，其余平台 64，
> 可用 `-DFRB_FALSE_SHARING_RANGE=N` 冻结（§27）。

---

## 4. 数据结构与内存布局

存储由一个 `detail::ring_state<T, Allocator>` 承担，它由**六条按 `detail::separation_size` 对齐的
缓存行**构成（x86-64 上 6 × 128B = 768B），最后一行里放数据区句柄与运行期容量。这个状态块在构造时经
`std::make_shared` 分配一次，由 `spsc_ring` 与两个句柄共享；`spsc_ring` 对象本身只是一个 16 B 的
`shared_ptr` 壳，真正被对齐的是状态块：

```
偏移    字段                                              写者           读者
0x000   head_             (atomic u64)                     P              C
0x080   tail_             (atomic u64)                     C              P
0x100   has_waiter_       (atomic bool)                    C              P（只读）
0x180   生产者私有：prod_tail_cache_ / pending_index_ /
        write_phys_ / pending_phys_ / pending_             P              —
0x200   消费者私有：cons_head_cache_ / read_phys_          C              —
0x280   alignas(separation_size) detail::slot_storage<T, Allocator> slots_
        capacity_          (u64)                            —              两侧只读
```

- **六条独立缓存行，不是四条。** 生产者私有的 `prod_tail_cache_`/`write_phys_`/`pending_*`
  与消费者的 `cons_head_cache_`/`read_phys_` 各占一行：任何一侧写自己的行都不会 invalidate 对方。
- `slots_` 必须单独一行。数据区句柄（指针 + 分配器 + 大小）曾被漏掉对齐、和消费者私有行同线，
  生产者每次 `try_push` 都在抢消费者刚写过的行，单条吞吐 **174 → 52 Mops/s**；修法是
  `alignas(detail::separation_size) detail::slot_storage<T, Allocator> slots_`，
  并由 `SpscRingStorage.DataHandleSitsOnItsOwnCacheLine` 钉住（`sizeof(detail::ring_state<T>) >= 6 × separation_size`、
  对齐、整除）。
- 环与两个句柄都只存一个 `shared_ptr`（16 B）；`split()` / 移动只搬所有权，**存储地址不变**（§34.4），
  所以句柄内部的 `try_push`/`try_pop` 与重构前的指令序列一致。
- 六条行共 `6 × separation_size`（x86-64 为 768B）；`separation_size = FRB_FALSE_SHARING_RANGE`
  按平台取 256/128/64，可用 `-D` 覆盖（§27）。
- 数据区在构造时按 `separation_size` 对齐分配一次（§33）；`capacity_` 是运行期只读值，因此对象
  大小与容量无关。

**索引语义**

```
槽地址     = slots_[write_phys_]（写） / slots_[read_phys_]（读）   // 各自恒在 [0, capacity)
元素数量   = head_ - tail_                    // 无符号减法，自然处理 2^64 回绕
槽 i 有活对象 ⟺ tail ≤ i < head
```

容量就是构造参数：`spsc_ring<T, Allocator>{n}` 有 `n` 个槽，**任意值且精确**（不取整、不留哨兵槽、
不做除法；`n == 0` 合法，表示永远为空的环，也是移动后源对象的状态）。物理游标按
`phys += n; if (phys >= capacity) phys -= capacity;` 推进，见 §32。计数器回绕发生在 2^64，
按每秒 10 亿次也要 584 年；无符号减法在 `capacity < 2^63` 时对回绕仍然正确。

**对比"浪费一槽"**

| | 浪费一槽 | 单调计数器（选定） |
|---|---|---|
| 有效容量 | N-1 | N |
| 回绕 | 比较 + 分支 | 加完比较、越界减一次（§32） |
| 满判定 | `next == tail` | `head - tail == capacity()` |
| `size()` | 需要两次读 + 修正 | 一次减法 |
| 可读性 | 略绕 | 直白 |

---

## 5. 索引缓存为什么正确

不变量（生产者侧）：`prod_tail_cache_ ≤ tail_`，且 `prod_tail_cache_` 单调不减。

- 生产者只在 `tail_` 上**读**到新值后才更新缓存，所以缓存值永远**不超前**于真实 `tail`。
- 于是 `head - prod_tail_cache_ ≥ head - tail`：缓存只会**低估**可用空间。
- 低估的后果是"本可以写却返回 false"吗？**不会**——因为只有当 `head - prod_tail_cache_ == capacity()`
  （即缓存认为满了）时才去刷新；刷新后仍然满才返回 false。所以缓存**永远不会导致假阴性**，
  只会在真正满的时候多付一次 load。
- 消费者侧对称：`cons_head_cache_ ≤ head`，只在 `tail == cons_head_cache_` 时刷新。

这就是 V5 的全部秘密：**缓存命中时零原子操作；缓存说不通时回到一次 acquire load。**
代价是"队列刚变空/刚变满"的那一次操作多一次缓存行传输（Haswell 上约 40–60 cycles）。
缓存**无条件启用**，没有编译期开关（`FRB_CACHE_PEER_INDEX` 已删除，见 §23）。

---

## 6. 内存序与正确性论证

| 操作 | 内存序 | 说明 |
|---|---|---|
| P 读 `head_` | `relaxed` | 只有自己写它 |
| P 读 `tail_` | `acquire` | 与消费者的 `tail` 发布配对 |
| P 写 `head_` | `release` | 发布本批槽位写入 |
| C 读 `tail_` | `relaxed` | 只有自己写它 |
| C 读 `head_` | `acquire` | 与生产者的 `head` 发布配对 |
| C 写 `tail_` | `release` | 回收本批槽位 |
| 槽位内容 | 普通读写 | 由上面的 release/acquire 保护 |
| `has_waiter_`（消费者写） | `relaxed` + `fence(seq_cst)` + 复查 | 只是提示；屏障让复查紧跟置位，少一次无谓 syscall |
| `has_waiter_`（生产者读） | `relaxed` | 同上，不承担正确性 |

**唤醒路径的正确性锚点**：`std::atomic::wait(old)` 在真正阻塞前会对 `head_` 做原子复查
（Linux `FUTEX_WAIT` 的 expected 比较），值已变即返回。所以"生产者读到过期 false 而漏通知"
不会造成永久睡眠，那道 `fence` 只影响 syscall 次数。逐条论证见 [`docs/MEMORY_MODEL.md`](docs/MEMORY_MODEL.md)。

**三条 happens-before**

1. *数据可见*：`slots_[i] = x` →(release)`head_` →(acquire)`head_` → 消费者读 `slots_[i]`。
2. *槽位回收*：消费者读 `slots_[i]` →(release)`tail_` →(acquire)`tail_` → 生产者覆写 `slots_[i]`。
   因此生产者绝不会写一个消费者还在读的槽。
3. *批量*：一次 `release` 发布整批 `[head, head+n)`，消费者一次 `acquire` 看到整批。

**为什么不用 `seq_cst`**：x86 上 `seq_cst` store 编译成 `xchg`（隐含 `lock` 前缀），
约 20–30 cycles 且会 drain store buffer；`release` store 就是普通 `mov`。文章 V3→V4 的 3× 就在这里。
反过来在 ARM64 上 `release` 是 `stlr`、`acquire` 是 `ldar`，比 `dmb ish` 便宜，所以按语义写、
不要按平台写。

---

## 7. 槽位存储与对 `T` 的要求

```cpp
struct alignas(T) slot { std::byte raw[sizeof(T)]; };
```
- 槽位是**未初始化存储**。`try_push(args...)` / `push(args...)` / `write_span::emplace(args...)` 用 `std::construct_at`
  就地构造；`try_pop(T&)` / `pop(T&)` 用移动/拷贝构造到用户对象后显式 `destroy_at`。
- 静态断言（带可读消息）：
  - `std::is_nothrow_move_constructible_v<T> || std::is_nothrow_copy_constructible_v<T>`
    —— 出队时不抛异常，否则槽位会处于"半移出"状态，队列无法保持一致。
  - `std::is_nothrow_destructible_v<T>`。
- 不要求：default-constructible、copy/move-assignable、trivially copyable。
- `std::is_trivially_copyable_v<T>` 时，`try_push(std::span<const T>)` 走 `memcpy`（最多两段，处理回绕）；
  `try_pop(std::span<T>)` 的搬出另需 `std::is_trivially_copy_assignable_v<T>`（它替代的是赋值，见 §28.6）。
- `sizeof(T)` 跨越缓存行的类型（>64B）会退化为两次传输，但仍正确；文档里提示"小对象更适合 SPSC"。

---

## 8. 批量与事务写

**批量**：`try_push(std::span<const T>) -> size_type` / `try_pop(std::span<T>) -> size_type`

```
n = min(src.size(), capacity() - (head - prod_tail_cache_))   // 一次算空间
若 n < src.size() 且缓存可能过期 → 刷新一次 tail_ 再算
写入 n 个槽（memcpy 或循环构造），最多分两段
head_.store(head + n, release)           // 整批一次发布
write_phys_ = advance_phys(write_phys_, n, capacity())
```
对 8 字节的 `T`，批量 32 条把"每条约 1 次跨核往返"摊到 1/32。这正是 DPDK burst 的思路。
`try_pop(span)` 对称：`move_out_run` 分两段搬出，一次 `tail_.store(release)`。

**事务写 `write(max)`**：返回 `write_span`，取代旧的 `reserve/publish/discard` 与 `write_chunk`。

```cpp
auto w = feed.write(64);              // 最多 64 个空槽；返回更小的一段，0 = 满
for (size_type i = 0; i < w.capacity(); ++i)
    w.emplace(args_for_i...);          // 就地构造，size() 随之增加
w.commit();                            // 发布已构造的全部；commit(n) 只发布前 n 条
// 或者放弃：w.abort();  （析构函数也会自动 abort）
```
- 一个环同一时刻最多一个未提交的 `write_span`；`pending_` 事务期间新的 `write()` 返回空 span，
  新的 `try_push()` 返回 `false`（阻塞版 `push()` 会一直自旋，所以同一线程在事务未收尾时不要调用它）。
- `write_span` 的成员：`capacity()`（拿到的槽位数）、`size()`（已构造条数）、`at(i)`、`emplace(args...)`、
  `try_emplace(args...)`（构造抛异常时返回 `nullptr`，不改变 `size()`）、`commit()`/`commit(n)`、`abort()`。
- `commit` 之前消费者看不到这些槽（`head_` 未推进）；`abort` 销毁已构造元素、游标不动。
- `write_span` 内部持有一个连续游标 `T* cur_`（跨过数组末尾回到 `first_`），`emplace` 不再每条重算下标。

读侧对称：`front()` 返回槽位只读指针，`pop_front(n)` 一次释放 n 条并只发布一次 `tail_`；
`read(max)` 返回"到数组末尾为止"的最长连续可读段；`try_pop(span)` 是批量搬出。

---

## 9. 阻塞等待（无 mutex）

用 C++20 的 `std::atomic::wait/notify`，不引入互斥量和条件变量。**实测约束**：libstdc++ 16 的
`atomic::wait` 只有 `wait(old, memory_order)` 两参版本，**没有带超时的重载**（`bits/atomic_base.h:624`），
所以拆成两个函数，而不是一个带 `timeout` 的 `wait_pop`：

> 下面是原理代码。当前实现把带超时路径收敛到 `wait_for_change` 的成员探测（§26.2，标准库
> 支持 P2643 就自动走内核定时等待），并且 `wait_pop` 先自旋 `FRB_WAIT_SPIN` 次再置 `has_waiter_`（§21.2）。

```cpp
// 消费者：无超时，真正的阻塞等待
void wait_pop(T& out) {
    if (try_pop(out)) return;
    has_waiter_.store(true, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);   // 与生产者侧配对，见下
    for (;;) {
        if (try_pop(out)) break;
        size_type h = head_.load(std::memory_order_relaxed);
        if (h == tail_.load(std::memory_order_relaxed)) {
            head_.wait(h);                    // 值已变则立即返回
        }
    }
    has_waiter_.store(false, std::memory_order_relaxed);
}

// 消费者：带超时，走“短自旋 + yield”，不依赖平台 futex
bool wait_pop_for(T& out, std::chrono::nanoseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    unsigned spin = 0;
    for (;;) {
        if (try_pop(out)) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        if (++spin >= 64) std::this_thread::yield();
    }
}

// 生产者：发布 head_ 之后
if (has_waiter_.load(std::memory_order_relaxed)) {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (has_waiter_.load(std::memory_order_relaxed))
        head_.notify_one();
}
```
- 这是 Dekker 式 store-load 配对：生产者“存 head → 读 `has_waiter_`”与消费者
  “存 `has_waiter_` → 读 head”若允许 store-load 重排，就会同时得出“无人等”和“队列空”，
  **丢失唤醒**。两侧各一个 `seq_cst` 全屏障即可；单个 `release/acquire` 不够。全屏障只在慢路径付钱。
- `notify_one` 有真实代价（Win32 上是 `WakeByAddress*` 微秒级），所以先用 `has_waiter_` 挡一层；
  热路径只多一次 relaxed load + 一个分支。
- 平台差异：Linux(glibc 2.28+) 编译为 futex；Windows/MinGW 下 libstdc++ 走 mutex+condvar 代理
  （实测等待期间 0% CPU、单次唤醒约 200 µs，见 `docs/CXX26.md` §3），语义不变、成本不同。
- 超时语义：`wait_pop_for` 返回 `false` 表示超时且未取到；`timeout == 0` 等价于 `try_pop`。

---

## 10. 当前接口（v6，2026-12 所有权重构后）

**环只拥有存储，不参与读写。** 槽数组、两条游标与等待标志都在
`detail::ring_state<T, Allocator>` 里，由 `std::shared_ptr` 持有；`spsc_ring` 自身只是
一个 16 B 的壳，唯一的生产/消费入口是 `split()` 交出的两个句柄。于是"生产线程绕过句柄
直接调 `q.push()`"根本没有对应的成员函数，误用变成编译错误（叙事见 §25.6）。

```cpp
namespace frb {

template <class T, class Allocator = std::allocator<T>>
    requires std::is_nothrow_destructible_v<T>
class spsc_ring {                            // 只拥有存储：内部一个 shared_ptr<detail::ring_state>
public:
    using value_type     = T;
    using size_type      = detail::ring_size_t;   // 64 位
    using allocator_type = Allocator;
    using producer_type  = producer<T, Allocator>;
    using consumer_type  = consumer<T, Allocator>;

    explicit spsc_ring(size_type capacity, const Allocator& alloc = Allocator());
    ~spsc_ring() = default;                    // 最后一个共享者销毁时析构剩下的对象、归还数据区

    spsc_ring(const spsc_ring&)            = delete("spsc_ring 不可拷贝");
    spsc_ring& operator=(const spsc_ring&) = delete("spsc_ring 不可拷贝");
    spsc_ring(spsc_ring&&) noexcept;               // 源变成空壳（capacity() == 0）
    spsc_ring& operator=(spsc_ring&&) noexcept;

    [[nodiscard]] size_type capacity() const noexcept;   // 空壳返回 0
    [[nodiscard]] Allocator get_allocator() const;

    // 右值限定：交出存储后 *this 变成空壳（capacity() == 0）。只能调一次。
    [[nodiscard]] std::pair<producer_type, consumer_type> split() && noexcept;
    // 一步到位：等价于 spsc_ring(capacity, alloc).split()。
    [[nodiscard]] static std::pair<producer_type, consumer_type>
    split(size_type capacity, const Allocator& alloc = Allocator());

    // 没有 try_push/push/try_pop/pop/size/full/...：环不再有读写或观测方法。
};
```

句柄类型（声明在环之后；构造函数私有，`spsc_ring` 是友元，只能由 `split()` 产生）：

```cpp
template <class T, class Allocator>
class producer {                            // move-only，只存一个 shared_ptr<ring_state>
public:
    using value_type = T;
    using size_type  = detail::ring_size_t;
    using write_span = typename detail::ring_state<T, Allocator>::write_span;

    producer(producer&&) noexcept            = default;   // 拷贝 deleted
    producer& operator=(producer&&) noexcept = default;

    // ---- 生产者线程：三个互不重叠的动作 ----
    template <class... Args> requires std::is_constructible_v<T, Args...>
    [[nodiscard]] bool try_push(Args&&... args) noexcept(...);              // 一条，满则 false
    template <class... Args> requires std::is_constructible_v<T, Args...>
    void push(Args&&... args) noexcept(...);                                // 一条，满则自旋
    [[nodiscard]] size_type try_push(std::span<const T> src) noexcept;      // 一段，能写多少写多少
    [[nodiscard]] write_span write(size_type max = npos) noexcept;          // 事务写

    // ---- 任意线程（近似快照）----
    [[nodiscard]] size_type size() const noexcept;
    [[nodiscard]] bool empty() const noexcept;
    [[nodiscard]] bool full() const noexcept;
    [[nodiscard]] size_type remaining_capacity() const noexcept;
    [[nodiscard]] size_type capacity() const noexcept;
    [[nodiscard]] Allocator get_allocator() const;
};

template <class T, class Allocator>
class consumer {                            // move-only
public:
    using value_type = T;
    using size_type  = detail::ring_size_t;

    consumer(consumer&&) noexcept            = default;   // 拷贝 deleted
    consumer& operator=(consumer&&) noexcept = default;

    // ---- 消费者线程 ----
    [[nodiscard]] bool try_pop(T& out) noexcept(...);
    template <class U = T>
        requires std::is_nothrow_move_constructible_v<U> && std::is_constructible_v<U, T&&>
    [[nodiscard]] std::optional<U> try_pop() noexcept;
    [[nodiscard]] size_type try_pop(std::span<T> dst) noexcept;
    void pop(T& out) noexcept(...);                                     // 空则自旋
    [[nodiscard]] const T* front() noexcept;                            // nullptr = 空
    [[nodiscard]] std::span<const T> read(size_type max = npos) noexcept;
    void pop_front(size_type n = 1) noexcept;
    template <class F> size_type consume(F&& f);
    template <class F> size_type consume(size_type max, F&& f);
    void clear() noexcept;
    void wait_pop(T& out) noexcept(...);
    [[nodiscard]] bool wait_pop_for(T& out, std::chrono::nanoseconds timeout) noexcept(...);
    [[nodiscard]] std::optional<T> wait_pop_for(std::chrono::duration<Rep, Period> timeout) noexcept(...);
    template <class Clock, class Duration>
    [[nodiscard]] bool wait_pop_until(T& out, std::chrono::time_point<Clock, Duration> deadline) noexcept(...);

    // 同一组六件观测：size/empty/full/remaining_capacity/capacity/get_allocator
};

template <class T, class Allocator = std::allocator<T>>
[[nodiscard]] std::pair<producer<T, Allocator>, consumer<T, Allocator>>
make_ring_pair(typename spsc_ring<T, Allocator>::size_type capacity,
               const Allocator& alloc = Allocator());

} // namespace frb
```

`split()` 之后，**读写方法只存在于句柄上**：

- `producer`：`try_push(args...)` / `push(args...)` / `try_push(span)` / `write(max)`，加观测
  `size()` / `empty()` / `full()` / `remaining_capacity()` / `capacity()` / `get_allocator()`；
- `consumer`：`try_pop(T&)` / `pop(T&)` / `try_pop<U>()` / `try_pop(span)` / `front()` / `read(max)` / `pop_front(n)` /
  `consume(f)` / `consume(max,f)` / `clear()` / 三个 `wait_pop*`，加同一组观测；
- 两个句柄都是 **move-only**，各存一个 `std::shared_ptr<detail::ring_state>`（16 B）。`shared_ptr`
  的引用计数只在 `split` / 移动 / 析构时变动，稳定态热路径上没有原子 RMW。
- 环与句柄**不再是"同名同义的两套门面"**：环只保留 `capacity()` / `get_allocator()`，读写与观测都在
  句柄上；环活着不再意味着能 push/pop。测试/基准里的 `frb_test::ring<T>` 适配器
  （`src/test/ring_support.hpp`）把这一对句柄包回单对象风格，仅供测试与基准，不属于公开 API。

表中方法（除 `split()` 外）都是**句柄上的方法**：P 侧在 `producer`、C 侧在 `consumer`；环本身只有
`capacity()` / `get_allocator()` / `split()`。

**`noexcept` 条件**

| 方法 | `noexcept(...)` 条件 |
|---|---|
| `try_push(args...)` / `push(args...)` | `std::is_nothrow_constructible_v<T, Args...>` |
| `try_push(span)` | `std::is_nothrow_copy_constructible_v<T>` |
| `try_pop(T&)` / `pop(T&)` / `wait_pop*` | `std::is_nothrow_move_assignable_v<T> \|\| std::is_nothrow_copy_assignable_v<T>` |
| `try_pop<U>()` | 约束 `std::is_nothrow_move_constructible_v<U> && std::is_constructible_v<U, T&&>` |
| `try_pop(span)` | `std::is_nothrow_move_constructible_v<T>` |

**语义表**

| 方法 | 调用者 | 精确性 | 备注 |
|---|---|---|---|
| `try_push(args...)` / `write(n)` | 仅 P | **精确** | 满时 false / 空 span；事务期间拒绝新事务 |
| `push(args...)` | 仅 P | **精确** | 满时自旋（不睡），期间不接受事务 |
| `try_push(span)` / `try_pop(span)` | 仅 P / 仅 C | **精确**（返回实际条数） | 可能只处理一部分；批量不提供阻塞版 |
| `try_pop(T&)` / `try_pop<U>()` / `front` / `pop_front` | 仅 C | **精确** | 空时 false / nullopt / nullptr |
| `pop(T&)` | 仅 C | **精确** | 空时自旋（不睡） |
| `read(max)` | 仅 C | **精确** | 只返回"到数组末尾"的连续段，可能短于 `max` |
| `consume(f)` / `consume(max,f)` | 仅 C | **精确** | 回调拿 `const T&`，只发布一次 `tail_` |
| `wait_pop*` | 仅 C | 精确 + 阻塞 | 无超时版阻塞；带超时版超时返回 false / nullopt |
| `size`/`empty`/`full`/`remaining_capacity` | 任意 | **近似**（两次 relaxed 读的快照） | 只用于监控/自旋决策 |

**使用示例**

```cpp
// 一步到位：容量就是 1000，任意值，不取整
auto [feed, drain] = frb::spsc_ring<Msg>::split(1000);

// 或者先拿环、再交出存储（split() 是右值限定，交出后 q 变成空壳）
frb::spsc_ring<Msg> q{1000};
auto [feed2, drain2] = std::move(q).split();

// 生产者
if (!feed.try_push(id, payload)) { /* 满：退避或丢弃 */ }
feed.push(id, payload);              // 或者：满时自旋到成功（不睡眠）

// 消费者
Msg m;
if (drain.try_pop(m)) { handle(std::move(m)); }   // 空则立即返回 false
drain.pop(m);                                      // 或者：空时自旋到取到
```

`split()` 之后环本身不能再读写；两个句柄各归一个线程，谁也不能替对方取数/放数（方法根本不存在）。
`make_ring_pair<Msg>(1000)` 是 `spsc_ring<Msg>::split(1000)` 的推导式写法。测试与基准另有一个
`frb_test::ring<T>` 适配器（`src/test/ring_support.hpp`），把这一对句柄包回"单对象 + try_push/try_pop"
的风格，便于复用既有用例，**不属于公开 API**。

---

## 11. 标准与语言特性使用（C++23）

本库以 **C++23** 为标准基线（`xmake.lua` 的 `set_languages("c++23")`），不要求 C++26。下表是实际用到的设施与三家标准库的落地情况（GCC 16 / libstdc++、clang 20 / libc++ 20、clang 21 / libc++ 21）：

| 特性 | 可用性 | 用在哪 |
|---|---|---|
| `-std=c++23` | ✅ 三家全部 | 全局 |
| `= delete("原因")` (C++26 P2573) | ✅ 三家在 C++23 模式已接受 | 禁用拷贝，报错可读 |
| `std::span` / `std::atomic::wait` / `notify_*` | ✅（C++20 起） | 批量推送、阻塞等待 |
| `std::optional` | ✅ | `try_pop<U>()` 可选取数 |
| `std::allocator_traits::rebind_alloc` + `construct_at` / `destroy_at` | ✅ | `slot_storage` 的一次对齐分配 |
| P2590 `std::start_lifetime_as` | ✅（`FRB_HAS_START_LIFETIME_AS` 探测） | memcpy 批量路径上恢复对象生命周期 |
| P3309 `constexpr` 原子 | ❌ 三家标准库都未实现 | `FRB_CONSTEXPR` 保留：支持则展开 `constexpr`，否则空宏 |

> 关于 `FRB_CONSTEXPR`：它让头文件的公开操作在"标准库支持 constexpr 原子"的将来可以直接变成编译期可用，而今天在 GCC 16 / libc++ 20 / libc++ 21 上都退化为普通运行期函数。`has_constexpr_atomics` 常量把这一事实暴露给测试，避免文档声称"已 constexpr"。
>
> 关于 `start_lifetime_as`：只在"字节已经就位"的批量 `memcpy` 路径上使用（§8）；没有该设施时退化为 `memcpy` + `launder`，行为一致。

---

## 12. 性能预期与基准设计

**本机**：Intel i7-4700MQ（Haswell，4 核 8 线程，2.4 GHz 基准）。文章用的是 Core Ultra 5 135U，
绝对数字不可比，**结论以相对加速比为主**。

预期量级（实测见 §16，单位 Mops/s）：

| 版本 | 预期 | 依据 |
|---|---|---|
| `std::mutex` + `condition_variable` | ~5–10 Mops/s | 文章 12M（更快 CPU） |
| V3（`seq_cst`） | ~15–25 Mops/s | `xchg` 每次操作 |
| V4（手调内存序） | ~40–70 Mops/s | 每条两次跨核行传输 |
| **本设计（v6，单条）** | ~170–210 Mops/s | 缓存命中时零原子操作；实测 174（§35） |
| 本设计 + 批量 32 | ~350 Mops/s | 索引交换摊薄 1/32；实测 346 |
| 本设计 + `write(32)`+`commit` | ~520 Mops/s | 事务内连续构造，一次发布；实测约 520 |

**三类基准**

1. **开环吞吐**：P 全速写、C 全速读，固定时长，统计成功条数；同时给出"满时忙等"与"满时放弃"两种模式。
2. **闭环 RTT**：单条 ping-pong，测 p50 / p99 / p99.9 / p99.99 时延（ns）。低时延场景真正关心的指标。
3. **批量**：同一负载下 `try_push(std::span<const T>)` 一次推 32 条 vs 32 次 `try_push(args...)`。

**对照**：`mutex`、V5 原版、rigtorp / moodycamel / folly / LFQueue 四个真实库、本设计（逐条/批量/零拷贝）。
> 注：V1–V5 是我们自己复刻的文章中间态与结论版，**已在 2026-12 从基准代码中全部删除**（真实库 rigtorp master 就是那一档的原始实现，重复没有价值）。
> 本文档 §16 里对应的行仍保留历史数据，但标注为「复刻已删除」，不再可复现。

**工程细节**：`SetThreadAffinityMask` 绑到两个物理核（避开超线程兄弟）、
`timeBeginPeriod(1)`、预热 1e6 条、每个用例子跑 5 次取中位数、报告最小值（Windows 上抖动大）。

> 落地时换成了 **Google Benchmark 1.9.5**：`UseManualTime()` + `SetIterationTime()` 只计
> 生产/消费窗口（线程创建、join、就绪握手都在窗口外），`state.SetItemsProcessed()` 直接给出
> `items_per_second`；`latency/*` 用 `state.counters["p50_ns"]` 之类把分位数带进输出，
> `--benchmark_filter=throughput|latency` 可分组运行。实测数据见 §16。

---

## 13. 测试计划

工具：**GoogleTest 1.17.0**（在 `src/test/spsc_ring_test.cpp`，**17 个 suite / 95 个用例**，release 下 60ms 左右跑完）。

| 类别 | 内容 |
|---|---|
| 单元 | FIFO 顺序、满/空边界、容量 1/2/3/1024 与任意奇偶容量、回绕、`size()` 单调性 |
| 模型对拍 | 20 万次伪随机 `try_push/try_pop`，逐条与 `std::deque` 比较返回值、`front()` 与 `size()` |
| 类型 | typed test 覆盖 `uint64_t` / `std::string` / 16B 聚合；另测非默认构造、仅移动、带析构计数 |
| 生命周期 | 构造次数 == 析构次数；队列析构时销毁残留元素；`write()` 未 `commit` 也计入析构 |
| 异常安全 | 拷贝构造第 3 次抛：`try_push(span)` 只发布前 2 条、`write()` 事务 `abort` 后队列仍可用 |
| 批量 | 部分写入、跨数组末尾回绕、空 span、满时返回 0 |
| 零拷贝 | `front()`/`read()` 只读视图、`pop_front(n)` 推进、空时调用无害 |
| 压力 | 双线程 2^18 条逐条校验 + 2^20 条批量校验（和值与总和一致） |
| 阻塞 | `wait_pop` 唤醒、`wait_pop_for` 超时/到点/立即命中、负载下 2 万条 |
| 布局 | `sizeof(detail::ring_state<T>) >= 6 × separation_size`、`alignof` 与 `% separation_size == 0`（`SpscRingStorage.DataHandleSitsOnItsOwnCacheLine`） |
| 所有权 | `split()` 消耗环（源变空壳）、句柄 move-only、moved-from 句柄安全为空、最后一个句柄析构时销毁残留元素（`SpscRingRuntime.SplitConsumesRingAndMoveKeepsContents`、`SpscRingSplit.MovedFromHandlesAreSafeAndEmpty`、`SpscRingRuntime.DroppingBothHandlesReleasesContents`） |
| 接口 | `try_pop<U>()` 支持可转换结果类型（`SpscRingApi.OptionalPopSupportsConvertibleResultType`） |
| 竞态 | ⚠️ **Windows/MinGW 无 TSan**（GCC 不支持 MinGW 的 thread sanitizer）。替代：压力测试 + 人工内存序论证 + 预留 Linux CI（WSL 本机被 ACL 拒绝，见下） |
| 静态 | `-Wall -Wextra`，`objdump -d` 检查热路径长度（单条约 18–20 条指令，见 §35.3） |

> 本机 `wsl -l` 返回 `WSL_E_ACCESS_DENIED`（沙箱限制），暂时无法在本机跑 TSan。
> 如果后续能开权限，`xmake f -p linux` 即可复用同一份代码跑 `-fsanitize=thread`。

---

## 14. 扩展路径（不在 v1）

- **MPSC**：生产者用 CAS 抢 `head_` 的 ticket，写槽后按 ticket 顺序发布（per-slot `published` 序号），
  消费者侧不变。等价于 Disruptor 的 claim/publish 序列。
- **MPMC**：Vyukov 有界队列，per-slot `seq` + 两侧 CAS，槽位成本 +8B，SPSC 热路径不受影响（独立类型）。
- **覆盖写（丢弃最旧）**：per-slot epoch（seqlock）让消费者校验读到的槽是否被覆盖；单独类型。
- **module 包装**：`export module frb;` 转发头文件。

> 运行时容量（原 `spsc_ring_dyn<T>` 设想）在 v6 已是唯一形态：`spsc_ring<T>` 构造时给任意容量，
> 静态容量模板参数 `N` 与 `spsc_ring_dyn` 都已删除，不再单列扩展项。

---

## 15. 里程碑

| 里程碑 | 交付 | 验收 |
|---|---|---|
| M1 | 接口冻结 + 单线程语义测试 | 全部单元测试通过 |
| M2 | SPSC 核心（无批量/零拷贝） | 1e8 压力测试通过，吞吐 ≥ V4 |
| M3 | 批量 + 零拷贝 + `wait_pop` | 基准跑通，批量有可测收益 |
| M4 | 调优（布局/指令数/绑核）+ 测试基准换成 GoogleTest / Google Benchmark | 热路径 < 20 条指令，95/95 用例通过 |
| M5 | 可选：MPSC、module | — |

---

## 16. 实现现状（M1–M4 已完成）

- 代码：`src/frb/spsc_ring.hpp`（header-only，零三方依赖）。
- 测试：`src/test/spsc_ring_test.cpp` —— **GoogleTest 1.17.0**，17 个 suite / 95 个用例：基础语义、
  `std::deque` 模型对拍（20 万次随机 `try_push/try_pop`）、typed test（`uint64_t` / `std::string` / 16B 聚合）、
  生命周期计数、`try_push(span)` 抛异常时的前缀发布、`write()` 事务 `abort`、零拷贝 `front/read/pop_front`、
  任意容量、双线程完整性（1e6 条）、批量双线程完整性（1e6 条）、`wait_pop` / `wait_pop_for`（唤醒/超时/负载）、
  缓存行布局、`try_pop<U>()` 可转换结果。单文件 release 运行 **60ms 左右，95/95 通过**。
- 基准：`src/bench/spsc_ring_bench.cpp` —— **Google Benchmark 1.9.5**。用 `UseManualTime()` +
  `SetIterationTime()` 只统计生产/消费窗口（排除线程创建与 join），`state.SetItemsProcessed()` 给出
  `items_per_second`；变体名带序号，输出天然按耗时排序。
- 热路径实测汇编（`g++ -O3`，`uint64_t` 载荷）：单条 `try_push` 约 18–20 条指令（发布 + `pending_` 事务检查 +
  `has_waiter_` 检查 + 物理游标 `cmov` 前进），`try_pop` 同量级；无 `lock`/`xchg`/`memcpy` 调用，
  `notify_one` 只在 `has_waiter_` 为真时出现。与 rigtorp 的逐指令对比见 §35.3。

### 吞吐（Google Benchmark，2^20 条/轮，MinTime 0.3s，绑核 0/2，连跑 5 次）

Haswell 4C8T 2.4GHz / capacity 1024 / 8B 载荷。单条档位的运行间抖动达 **±40%**（同一实现 min 57.8 /
max 98.1），所以下表同时给 max 与中位，**结论只讲档位、不讲小数**。

> 下表是 v5 快照（当时仍有静态容量与两套存储）。v6 当前口径见 §35：
> 单条 ping-pong **174 Mops/s**、批量 32 约 **350 Mops/s**、`write(32)`+`commit` 约 **520 Mops/s**；
> 旧表中"内联版单条 81"这类数字不再代表现在的实现。

| 实现 | max Mops/s | 中位 Mops/s |
|---|---|---|
| `std::mutex` + 环形数组 | 16.6 | 14.6 |
| 文章 V3（全 `seq_cst`） | 12.7 | 11.4 |
| 文章 V4（acquire/release） | 98.6 | 62.7 |
| 文章 V5（+ 双侧索引缓存）〔复刻已删除〕 | 152.7 | 67.4 |
| **本设计（单条）** | 88.2 | **81.2** |
| **本设计（批量 32）** | 374.1 | **368.2** |
| 本设计（`write(32)`+`commit` 事务写，v6） | — | 约 520（§35.4） |
| **rigtorp/SPSCQueue（master 真实代码）** | 230.1 | 172.3 |
| **moodycamel/ReaderWriterQueue（真实代码）** | 292.9 | 182.1 |
| folly `ProducerConsumerQueue`（真实代码） | 78.3 | 62.2 |
| LFQueue SPSC（真实代码） | 153.4 | 66.4 |
| **LFQueue 批量 32（真实代码）** | 405.1 | **364.8** |

> 读法：单条档位里，**本设计的中位（81.2）是"每条约一次发布 + 固定数组"这一类里最好的**
> （V4 62.7 / V5 67.4 / folly 62.2 / LFQueue 66.4），但仍低于 rigtorp master（172.3）与
> moodycamel（182.1）——**这两个实现的数据区与元数据是分开分配的**，原因见 §19（内存摆放）。
> 批量档位本设计与 LFQueue 批量打平（368 vs 365），说明批量把发布频率降下来后，
> 差距就只剩数据搬运。
>
> max 与中位差得多的条目（V5 152.7/67.4、LFQueue 153.4/66.4）都是同一个原因：本机单条档的
> 运行间方差极大（同一二进制 min 57.8 / max 98.1 都见过），一次跑出高值不能当作稳定性能。

### 单条时延（严格 1 条在途 ping-pong，2 万样本，ns）

单次运行的一组数据（p50/p99 跨运行稳定，p99.9 与 max 抖动大；比较实现只看 p50/p99）：

| 实现 | p50 | p99 | p99.9 | max |
|---|---|---|---|---|
| `std::mutex` | 1316 | 20371 | 46731 | 392284 |
| 文章 V3 | 122 | 151 | 267 | 60317 |
| 文章 V4 | 99 | 112 | 115 | 72345 |
| 文章 V5〔复刻已删除〕 | 96 | 120 | 326 | 100424 |
| **本设计** | **79** | 113 | 123 | **8052** |

单线程微基准（同一线程 `try_push`+`try_pop` 相邻，无跨核流量）：**2.34 ns/对**（599ns / 256 对）。

### 解读（与上一版手写 rdtsc 基准的口径差异）

1. **口径变了，数字才变**：旧基准让生产端连续灌 2×10^7 条、消费者测每条"入队→出队"的差，那是
   **带积压的排队时延**（mutex p50 5.9µs）；Google Benchmark 版是严格"1 条在途"的 ping-pong，量的
   是空队列下的最小往返（mutex 1.3µs）。两者都成立，**不可混用**。
2. **单条档位在这台机器上不可分辨**：旧 rdtsc 基准给的是 `V5 < 本设计(单条)`，换成 Google
   Benchmark 连跑 5 次后，V5 的 max 反而是 127.9 对 80.7、中位 79.8 对 70.9 —— **V5 与本设计单条
   互有胜负**。能站得住的表述是"与文献 V5 同级（60–130 M 档）"，不能声称超越。
3. **批量才是稳定可测的收益**：32 条一批把发布频率降到 1/32，359.5 Mops/s ≈ 2.8ns/条，比单条档快
   3.7–5×。LFQueue 在 Ryzen 5（cap 65536）上报批量 412 M / best burst 582 M，文章在新 CPU 上是
   305 M，三者量级一致。收益来自"一次索引交换服务 32 条"，但数据仍要跨 L3 搬运 —— capacity 1024
   时生产端最多领先 8KB。
4. **事务写是另一条轴，不按"单条零拷贝"比**：旧的 `reserve()+publish()` 每条仍要两次函数调用、两次满判断、
   一次 `pending_` 写，max 67.8 还不如单条；v6 的 `write(max)` 返回 `write_span`，一次事务里可连续 `emplace`
   多条再 `commit()`，把发布摊到多条上（实测约 520 Mops/s，见 §35.4）。它服务的是"重对象批量构造"，
   不是 POD 单条路径。
5. **尾时延**：本设计 p99.9 = 123ns、max = 8µs，是五个实现里最稳的。max 的量级由 OS 调度决定
   （测试进程非实时优先级），不能用 max 比较实现，只能看 p99/p99.9。
6. 计数口径：`__rdtsc`()p 不是编译器屏障，负差值统一夹到 0。

---

## 17. 与 LMAX Disruptor 的映射（序列屏障视角）

Disruptor 的核心不是"入队/出队"，而是**预分配事件槽 + 序列号屏障**。本设计的游标语义与它一一对应，
SPSC 下还省掉了 gating sequence 数组：

| Disruptor | 本设计 | 说明 |
|---|---|---|
| `RingBuffer.entries_`（构造时预分配 N 个事件） | `detail::slot_storage<T, Allocator> slots_` | 构造时一次对齐分配；槽位地址固定，`T` 按需 placement new |
| `cursor_`（生产者序列） | `head_` | 单调递增永不回绕；槽索引是 `write_phys_`，`advance_phys` 到容量归零，不做掩码 |
| `gating_`（每个消费者一个序列） | `tail_` | SPSC 只有一个消费者，"最小消费序列"就是 `tail_` |
| `next()` + `get(seq)` | `write(max)` → `write_span` + `at(i)` / `emplace(args...)` | 一次圈定最多 `max` 个空槽，写者原地构造/填充 |
| `publish(seq)` | `write_span::commit()` / `commit(n)` | 一次 release store 让消费者可见；`abort()` 对应取消未提交事务 |
| 消费者 `waitFor(seq)` / `isAvailable` | `front()` / `read(max)` / `wait_pop` | 只读视图 + 显式 `pop_front(n)` 释放，天然"消费完才推进 `tail_`" |
| 批量 `next(n)` / `publish(l, h)` | `try_push(std::span<const T>)` | 一次索引交换服务 N 条（与 rte_ring burst 同构） |
| 生产者/消费者拆分 | `split()` → `producer<T, Allocator>` / `consumer<T, Allocator>` | 两个句柄各自只碰自己那一侧，替代裸环上的双角色混用；`split()` 消耗环（§25.6） |
| `WaitStrategy`（BusySpin / Yielding / Blocking） | `wait_pop` / `wait_pop_for` / `wait_pop_until` | `atomic::wait`（Linux futex）+ 短自旋 `FRB_WAIT_SPIN` |
| `Sequence` 128B 对齐 | `detail::separation_size = FRB_FALSE_SHARING_RANGE`（128） | 六条缓存行各自独立（§27.2），不随 CPU 代际变化 |

结论：本设计是"单消费者 + 单 gating sequence"的 Disruptor 特化；多消费者/多生产者需要 `gating_`
数组与 CAS 抢序列，属于扩展方向，不改变现有槽位布局。

---

## 18. 参考实现的具体借鉴点（2024–2025）

| 实现 | 关键做法 | 我们采用 / 未采用 |
|---|---|---|
| [shuraih775/LFQueue](https://github.com/shuraih775/LFQueue)（DPDK rte_ring 风格） | 缓存对端索引、AVX2 批量拷贝、**降低发布频率**、bulk enqueue/dequeue、warmup | 采用：缓存索引 + 批量 + `memcpy` 批量搬运；未采用：显式 AVX2（`memcpy` 已够，且要跨平台） |
| [Thetis26](https://github.com/zeta1999/Thetis26-public) | 显式 `memory_order`（禁默认 seq_cst）、lock/lock-free/wait-free 三路对照、TLA+/CBMC/SPIN 形式验证 | 采用：全部显式内存序；未采用：形式验证模型、MPMC 变体 |
| [disruptor-cpp](https://github.com/skynetnext/disruptor-cpp) | 1:1 移植 LMAX：`Sequence` 128B 对齐、next/get/publish、屏障等待、单写者原则 | 采用：`write()`/`commit()` 两阶段 + 单写者原则；128B 固定为 `separation_size`（§27.2） |
| [folly/ProducerConsumerQueue](https://github.com/facebook/folly/blob/main/folly/ProducerConsumerQueue.h) | 哨兵槽（可用容量 N-1）、`frontPtr()/popFront()` | 部分采用：`front()/pop_front()` 零拷贝读；不采用哨兵槽（单调游标不浪费容量） |
| [boost::lockfree::spsc_queue](https://www.boost.org/doc/libs/release/doc/html/lockfree.html) | `consume_one/consume_all` 批量语义 + 运行时容量变体 | 采用：`consume(f)` / `consume(max,f)`；运行时容量 v6 已是唯一形态（任意容量），不采用 `consume_all` 的"一次清空" |
| [moodycamel/ReaderWriterQueue](https://github.com/cameron314/readerwriterqueue) | 分块链表、不要求 2 的幂、`BlockingReaderWriterQueue` | 未采用：分块多一层间接；我们用连续数组 + 物理游标，同样不要求 2 的幂 |

### 下一步（M5/M6）

1. MPSC：per-slot `seq`（Vyukov）+ 生产者 CAS，消费者仍单线程 ⇒ `tail_` 保持无锁。
2. 在 Linux 上补 TSan + futex 路径验证（本机 MinGW 没有 TSan）。
3. 把 SPSC 协议写成 TLA+ 或 GenMC 可执行模型（Thetis26 的做法）。
4. 多消费者"事件槽 + 屏障"版本：`gating_` 数组 + 最小序列，向完整 Disruptor 靠拢。

---

## 19. 第三方真实实现对照，以及"内存摆放"这笔隐性账

### 19.1 怎么测的

`third_party/` 里 vendored 了 4 个上游实现（rigtorp/SPSCQueue master、moodycamel/ReaderWriterQueue、
folly ProducerConsumerQueue、shuraih775/LFQueue），基准里跑的是**它们自己的代码**，不是复刻：

```powershell
xmake run frb_bench --benchmark_filter='throughput/(7|8|9|10|11)_'
xmake run frb_bench --benchmark_filter='latency/(5|6)'
```
为了让"第三方 vs 我们"的差异能脱离 Google Benchmark 独立复现，另写了两个诊断程序
（`g++ -O2 -std=c++26 -march=native` 直接编译，不依赖任何测试框架）：

| 程序 | 干什么 | 目的 |
|---|---|---|
| `third_party/probe_compare.cpp` | 我们的 ring vs rigtorp master，手写 `pin(0)/pin(2)` + `_mm_pause()` 自旋 + 失败计数 | 排除"基准外框造成差异" |
| `third_party/probe_layout.cpp` | **同一套算法**，只改数据区位置（内联 / 单独分配） | 定位 2× 差距的真因 |

### 19.2 结论：差 2–3× 的不是算法，是数据区摆放

`probe_layout.cpp` 的变体算法完全一样（128B 间距、acquire/release、双侧索引缓存），
唯一差别是 `T slots[Capacity]` 放在对象里还是 `unique_ptr<T[]>` 单独分配：

| 变体 | 三轮实测（Mops/s） |
|---|---|
| 数据区内联、对象在栈上 | 152.5 / 160.0 / 182.7（另一轮曾到 355.3） |
| 数据区内联、对象在堆上 | 151.5 / 108.3 / 133.5 |
| **数据区单独分配** | **391.1 / 395.3 / 447.4**（另一轮 298.0 / 383.8 / 420.8） |

三件事同时成立：

1. **单独分配稳定快 2–3×**，而且方差小；
2. 内联版本的方差巨大（107 → 355），取决于那个 8KB 块**恰好落在哪组 cache set 上**——
   这是"摆放彩票"，同一份代码重新链接/换个栈深就可能翻倍或腰斩；
3. rigtorp master、moodycamel、LFQueue 的数据区**都是单独分配的**，这正是它们在中位档稳定
   领先的原因（172.3 / 182.1 / 66.4+）。

顺带排除掉的嫌疑（都实测过）：对象放栈还是放堆（无差别）、`notify_waiter()` 的那次 relaxed load
（去掉不涨）、队列深度（frb 深度 33–55 vs rigtorp 585–660，容量加到 16K 也不改变结论）、
执行顺序偏置（单独进程各跑 3 次复现）。

### 19.3 旁证：128B 间距比 64B 好

用现成的 `-DFRB_FALSE_SHARING_RANGE` 宏做 A/B（5 次 × 3 轮取中位，v5 历史数据）：

| 间距 | 本设计 | rigtorp master |
|---|---|---|
| 64B | 97.8 | 255.3 |
| 128B | 125.7 | 266.2 |
| 256B | 116.8 | — |

`head_` 与 `tail_` 相邻 64B 时，Intel 的相邻行预取会把对端正在写的行一起拉走；拉到 128B 有
稳定 +20~40%。

**x86-64 上 128B 现在是默认值**：`FRB_FALSE_SHARING_RANGE` 在 x86-64/aarch64/ppc64 取 128，
s390x 取 256，其它平台 64，可用 `-D` 覆盖（§27.1）。v5 的 CRTP 双存储年代还复测过一轮
（内联版对间距极其敏感、单独分配版几乎不敏感），那组数据随内联路径一起删除；
结论不变：**索引行之间必须留 2 条 64B 行**，否则相邻行预取会把对端正写的行一起拉走。

### 19.4 这对接口意味着什么

v6 的 `frb::spsc_ring<T>` **永远在构造时分配数据区**：没有"零分配"选项，换来的是地址与吞吐
不再由对象摆放决定。对接口的影响：

- **批量路径不受影响**：批量 32 条约 350 Mops/s，与 LFQueue 批量 364.8 打平。
  批量把"每条约一次索引行迁移"摊销成"每 32 条一次"，摆放的影响被摊薄。
- **单条档位**：数据区与元数据分离后，单条 ping-pong 稳定在 174 Mops/s 左右（§35），
  不再出现内联版那种 107 → 355 的 2–3× 轮盘赌。
- **构造可抛、不可放中断上下文**：这是放弃内联路径的直接代价；需要零分配的场景应在环外
  预分配并用分配器接入（§33）。
- 若把环对象本身放到 `std::unique_ptr`，只改变元数据位置，不改变"数据区单独分配"这一结论。

### 19.5 复现命令

```powershell
# 1) 基准内对照（5 轮交错，看 max 与中位）
1..5 | % { xmake run frb_bench --benchmark_filter='throughput/' --benchmark_min_time=0.2 }

# 2) 脱离框架的对照
& F:\mingw64\bin\g++.exe -O2 -std=c++23 -march=native -I src -I third_party/SPSCQueue-master/include -o third_party/probe_compare.exe third_party/probe_compare.cpp
.\third_party\probe_compare.exe

# 3) 布局归因
& F:\mingw64\bin\g++.exe -O2 -std=c++23 -march=native -o third_party\probe_layout.exe third_party\probe_layout.cpp
.\third_party\probe_layout.exe

# 4) 128B 间距 A/B（v6 用平台宏覆盖）
& F:\mingw64\bin\g++.exe -O2 -std=c++23 -march=native -DFRB_FALSE_SHARING_RANGE=128 -I src -I third_party/SPSCQueue-master/include -o third_party\probe_128.exe third_party\probe_compare.cpp
```

---

## 20. 并发正确性验证

> v5 曾用 CRTP 让"静态容量"与"动态容量"两版共享算法（`ring_core` / `spsc_ring<T,N>` / `spsc_ring_dyn`）。
> v6 把容量改成构造期参数、数据区只剩 `slot_storage` 一种策略，CRTP 与两套存储全部删除。
> 算法本来就只写了一份，SPSC 协议未变，下面的验证结论继续成立。

### 20.1 抽象模型穷举

完整的契约、7 条不变量、happens-before 义务和工具路线写在 `formal/README.md`，这里只摘要点。

`formal/explore.py`（纯 Python，本机已跑）穷举两个模型：

```
   模型 A：容量 2/3/4/5 → 41 / 141 / 417 / 1125 个可达状态
           无覆盖写、无幻读；prod_view ≤ tail、cons_view ≤ head 始终成立
   模型 B（带 seq_cst fence）：穷举 58 个状态，无丢失唤醒
   模型 B（去掉 fence）：1 个丢失唤醒反例 —— 屏障确实承重
```

模型 A 抽象掉内存序、只保留"索引缓存可能滞后"，验证"用缓存判满/判空会不会覆盖未读数据"；
模型 B 验证 `wait_pop` 的 Dekker 握手。`advance_phys` 的物理游标也在模型 A 的索引推进里
（到容量归零），不引入额外状态。

### 20.2 内存序

所有跨线程写都有 release、所有跨线程读都有 acquire；索引缓存的刷新用 acquire 保证
"看到的已消费量不会超过真实值"（I2/I3）；`wait_pop` 与 `notify_waiter` 之间的 StoreLoad 重排
用 `seq_cst` 屏障封死（模型 B 的反例就是它的必要性证明）。

### 20.3 容器实测（v5 快照，协议未变）

`my-ubuntu24`：Ubuntu 24.04 + GCC 14.2 + Clang 18 + JRE 21，脚本在 `tools/`：

| 验证 | 结果 |
|---|---|
| GoogleTest 全量（Linux GCC 14.2） | 69/69 通过（v5 快照；v6 当前为 95/95，Windows 侧，见 §13） |
| ThreadSanitizer（GCC 14 / Clang 18） | **0 告警**，futex 路径生效 |
| ASan + UBSan + LeakSanitizer | 69/69 通过，**0 报告** |
| Clang 18 + **C++20** 标准实跑 | 69/69 通过（约 92ms） |
| TLC（容量 2/3/4） | `rc=0`，distinct 状态 **41 / 141 / 417**（与 Python 穷举逐个吻合） |

TSan 的边界必须写清楚：**它不支持 `atomic_thread_fence`**（编译期 `-Wtsan` 警告），
所以 Dekker 那一步不在它的验证范围内，只能由模型 B / TLC / GenMC 负责。
容器里跑 TSan 还要 `setarch x86_64 -R`（关 ASLR），否则 TSan 直接 `unexpected memory mapping` 退出。

### 20.4 可移植性：`delete("原因")` 用特性宏

`= delete("原因")` 是 C++26（P2573），老编译器不认。头文件用
`__cpp_deleted_function_with_reason` 探测：支持时保留可读诊断，否则退回裸 `= delete`
（`FRB_DELETE_MSG` 宏，`src/frb/spsc_ring.hpp:52`）。这类问题只有真换编译器才会暴露。

### 20.5 尚未执行

GenMC/relacy 跑真实 C++（`docker pull genmc/genmc` 在本机拉取失败，缺 `llvm-18-dev` 环境；
命令见 `formal/README.md` §5.4）。

### 20.6 复现

```powershell
xmake build frb_test;  xmake run frb_test          # 95 用例
python formal\explore.py --capacity 2              # 模型 A + B 穷举
xmake run frb_bench --benchmark_filter='throughput/(2|3|4|15|26)_|latency/2_'
# 对照 64B 间距
xmake f --cxflags="-DFRB_FALSE_SHARING_RANGE=64"; xmake build frb_bench
```

## 21. 性能优化与接口取舍

### 21.1 槽位预取（默认开启，`-DFRB_PREFETCH_SLOTS=0` 关闭）

单条消息的稳态瓶颈不是原子操作，而是"每跨过一条缓存行就要付一次一致性代价"
（16B 的消息、64B 的行 → 每 4 条一次行迁移，DESIGN.md §19.3 有论证）。所以优化方向是
**把下一次的行搬迁提前到本次的拷贝/通知期间**：

* 生产者：`head_` 发布之后立刻 `__builtin_prefetch(slot_at(head+1), /*write=*/1, 3)`。
  用"写意图"预取，直接向下一行的独占态发起请求，省掉"共享态 → 作废 → 独占"的往返。
* 消费者：进入拷贝之前 `__builtin_prefetch(slot_at(tail+1), /*read=*/0, 3)`。
  只是把行拉近；行已经在独占态时它什么也不做。

实测（Haswell 4C8T，2×10⁶ 条/轮，绑核 0/2，同一台机器上 A/B 交替，各 3 轮取最好值；
测量期间机器有其它负载，绝对值偏低，看比值）：

| 变体 | 预取关 | 预取开（两轮独立测量） |
|---|---|---|
| `throughput/2_frb_single` | 109.0 | **149.0 / 155.4** |
| `throughput/3_frb_bulk32` | 362.6 | 366.3 / 365.8 |

（v5 快照，当时的静态/动态双类型已被 v6 统一，旧基准名不再列出；现在只剩前两行，
注册名见 §16。）

读数：**单条路径 +37%~+42%，批量路径基本持平**。这符合机制——批量时本来就有
32 条的拷贝/通知工作量可供遮盖，预取能藏的东西已经被藏住了。
所以默认开启，且它对批量没有副作用。

### 21.2 `wait_pop` 先自旋再睡（`FRB_WAIT_SPIN`，默认 128 次 pause）

原实现第一次 `try_pop` 失败就立刻 `has_waiter_ = true` 并进 `atomic::wait`；
Linux 上这是一次 futex 往返（约 1~3µs），而数据往往在"刚失败"的下几十个周期内就到。
现在先 `pause` 自旋一小段，命中就直接返回，**只有确实要等才付出内核代价**。
Dekker 配对协议一字未改（自旋命中路径根本不写 `has_waiter_`，不会产生"置了标志却不睡"的窗口）。

### 21.3 没有做的事（写下来避免后续重复讨论）

* **没有加"上次空就直读 head_"的粘滞位**：空路径本来就只有一次 acquire 读，省下来的是
  几纳秒，低于本机 ±40% 的噪声，无法证明收益。
* **没有把 `notify_waiter()` 的两次读合并**：它已经在热路径上只做一次 relaxed 读，
  剩下的全屏障只在"确认有等待者"时才执行。
* **没有为了预取而改变槽位布局**（比如把索引表拆出来）：那会破坏"槽位指针 = 数据指针"的
  `front()` 语义（DESIGN.md §19.4），收益也不如让数据区独立分配（v6 已统一为 `slot_storage`）。

### 21.4 接口取舍

| 设计 | 形态 | 为什么 |
|---|---|---|
| `try_push(args...)` / `push(args...)` 单入口 | 非阻塞 / 自旋，拷贝/移动/就地构造同一条路径 | 不再有 `try_emplace` 这种按参数形态分家的名字 |
| `try_push(span)` / `try_pop(span)` | 批量 | 一次索引交换服务 N 条；span 只收视图，右值容器编译期拒绝；批量只提供非阻塞版 |
| `write(max)` → `write_span` | 事务写 | 多条连续构造后一次 `commit()`；`abort()` 回滚 |
| `split() &&` 消耗环 → `producer` / `consumer` 句柄 | 环只拥有存储，读写只在句柄上 | 两侧各自只碰自己的索引；生产线程无法绕过句柄直接 `q.push`（没有这个成员函数，见 §25.6） |
| `try_pop(T&)` / `pop(T&)` / `try_pop<U>()` | 引用 / 自旋 / `optional` | 热路径用引用；`try_` 立即返回，裸名空时自旋；需要结果类型转换时用模板版 |
| `read(max)` + `pop_front(n)` | 零拷贝读 | 处理连续段后一次发布 `tail_` |
| `consume(f)` / `consume(max,f)` | 回调抽干 | 有界版避免生产者持续写入时消费者永远跑不完一轮 |
| `wait_pop_for` | 返回 `std::optional<T>` | 调用点不用先声明一个 `T` |
| `make_ring_pair<T>(n)` / `spsc_ring<T>::split(n)` | 工厂 / 静态一步到位 | 推导 `T` / `Allocator`，免写全名，也免去"先构造环再 move 进去 split"两步 |
| `clear()` | 丢弃全部积压（含 `write()` 已打开未提交的事务） | 生产里的"重连/重置"；前提是两侧线程都空闲 |

**名字直接表达阻塞语义（2026-12 最终命名，详见 §25.5）**：`try_` 前缀 = **非阻塞、立即返回**
（`bool` / `size_type` / `optional` 表达失败），裸名 = **满/空时自旋**（`push(args...)` / `pop(T&)`，
返回 `void`，不睡眠、不返回失败）。批量只有非阻塞版 `try_push(span)` / `try_pop(span)`：
"阻塞到整段写完"需要先保证 `src.size() <= capacity()`，否则永远等不到，故不提供。
环/句柄上的 `try_emplace` / `try_claim` / `push_bulk` / `pop_bulk` / `consume_all` / `reserve` / `publish` /
`discard` / `write_chunk` 全部删除；`write_span` 是唯一的事务式接口，`commit`/`abort` 成对。

**批量接口只收 `std::span`**：`try_push(std::span<const T>)` / `try_pop(std::span<T>)`，不提供
`try_push(const std::vector<T>&)` 这类容器重载。原因：

* `std::span<const T>` 可以由**左值**连续容器隐式构造，所以 `try_push(vec)` 照样能写，重载是多余的；
* 反过来，`std::span<T>`（可写视图）**不接受**右值容器，`try_pop(make_vector())` 在编译期就被拒绝 ——
  这正好是"别把数据弹进一个马上销毁的临时对象"；
* 语义与生命周期边界写在签名里，不会为每种容器生成实例化。

保持不变的约束：所有操作 `[[nodiscard]]`（除 `void` 的 `push/pop/commit/abort/pop_front/clear`），
`T` 要求 nothrow 析构（类约束）且 nothrow 移动/拷贝构造与赋值（`static_assert` 在类作用域）。

### 21.5 每个 API 的实测成本（单线程，Haswell 2.4 GHz）

`xmake run frb_bench -- --benchmark_filter=api --benchmark_min_time=0.3s`。
每个基准先把环填到半满，循环体成对做"一写一读"保持稳态，`items` 记实际操作条数，
所以下表是**单次操作**的成本（v5 快照；v6 句柄方法沿用同一批名字，量级不变）：

| API | ns/op | 说明 |
|---|---|---|
| `try_pop(T&)`（空环拒绝） | **0.65** | 只读一次 `head_` + 比较，失败路径几乎免费 |
| `size()+remaining_capacity()+empty()` | 0.48 / 次调用 | 三次调用共 1.43 ns，全内联、无原子 RMW |
| `try_push(args...)`（满环拒绝） | **1.05** | 只读一次 `tail_` + 距离计算 |
| `try_push` + `try_pop` | **2.7 ~ 2.9** | 同线程成对，无跨核流量 |
| `write(1)` + `commit` + `front` + `pop_front` | **3.0 ~ 3.5** | 事务写一条，比 `try_push`/`try_pop` 多一次 `pending_` 分支 |
| `try_push(std::string)` + `try_pop`（SSO） | **6.7** | 主要成本是字符串构造/析构 |
| `try_pop<U>() -> optional<U>` | **7.9 ~ 8.1** | 比 `try_pop(T&)` 贵约 5 ns：`optional<U>` 的返回与判定压不下去 |
| `consume`（一次 16 条） | **1.2 / 条** | 只发布一次 `tail_`，摊薄索引流量 |
| `try_push(span)` + `try_pop(span)`（32 条） | **0.63 / 条** | 批量是最大的杠杆：比逐条快 4 倍以上 |
| `wait_pop`（真睡下去再被唤醒） | p50 **5.1 µs** / p99 **9.4~10.9 µs** | 生产者故意延迟 5 µs 逼消费者进等待：**睡眠唤醒比轮询贵两个数量级**，所以 `wait_pop` 只在"确实空闲"时用 |

读数：
* 空/满拒绝路径 0.65–1.05 ns，说明"先试一下、失败再退避"的策略成本极低；
* `optional<U>` 版本比引用版本贵 3 倍，热路径推荐 `try_pop(T&)`；
* 批量 0.63 ns/条 vs 逐条 2.7 ns/条 —— 这就是为什么 §21.1 的吞吐上限要看批量；
* 真睡眠 5 µs 是本机（Windows + `SwitchToThread` 兜底）的数，Linux futex 会低不少，但同样远高于自旋。

### 21.6 复现

```bash
xmake build frb_bench
# 默认（预取 + 自旋）
build/windows/x64/release/frb_bench.exe --benchmark_filter=throughput --benchmark_min_time=0.3s
# 逐 API 成本表
build/windows/x64/release/frb_bench.exe --benchmark_filter=api --benchmark_min_time=0.3s
# 关掉预取做 A/B
xmake f --cxflags="-DFRB_PREFETCH_SLOTS=0"; xmake build frb_bench
xmake f --cxflags=""; xmake build frb_bench
```

---

## 22. 按跨语言调研重构：角色句柄 + 事务式批量写

调研（[`docs/CROSS_LANGUAGE.md`](docs/CROSS_LANGUAGE.md)）里能落地的只有两条，其余明确不采纳。

### 22.1 两条采纳

**角色句柄 `split()`**（来自 rtrb / Disruptor）。SPSC 的正确性前提原本只写在注释里，
现在由类型表达：`producer` 没有 `try_pop`/`pop`/`read`，`consumer` 没有 `try_push`/`push`/`write`。
2026-12 再进一步：`split()` 是右值限定、**消耗环**，`spsc_ring` 只拥有存储，句柄持有
`shared_ptr<detail::ring_state>` —— 读写方法在环上根本不存在，"绕过句柄"不再是一种写得出来的错误（§25.6）。

```cpp
auto [feed, drain] = frb::spsc_ring<T>::split(1024);   // 一步拿到两半，环只拥有存储
feed.try_push(x);          // 编译通过
drain.try_pop(m);          // 编译通过
// drain.try_push(x);      // 编译错误：consumer 没有这个方法
// ring.try_pop(m);        // 编译错误：spsc_ring 只剩 capacity()/get_allocator()/split()
```

**事务式批量写 `write(max)` → `write_span`**（来自 Disruptor `next(n)`/`publish`、rtrb `WriteChunk`）。
`try_push` 一次一条，`try_push(span)` 要从调用方缓冲区拷；`write_span` 补上中间那档——直接在最终槽位里构造：

```cpp
auto w = feed.write(64);                    // 圈定最多 64 个空槽（可能更少，0 = 满）
for (std::size_t i = 0; i < w.capacity(); ++i)
    w.emplace(args_for_i);                  // 就地构造，无中间缓冲（size() 随之增加）
w.commit();                                 // 发布全部；w.commit(n) 只发布前 n 条
```

语义细节（都写了测试）：

| 行为 | 规则 |
|---|---|
| `write(0)` / 环满 | 返回空 span（`operator bool` 为假，`capacity() == 0`） |
| `write(n)` 空间不足 | 返回更小的 span，`capacity()` 是实际拿到的槽位数 |
| `commit(k)` | 只发布已构造的前 k 条；`k > size()` 时按 `size()` 截断 |
| 未 `commit` 就析构 / `abort()` | 已构造的元素全部销毁，游标不动，不留垃圾 |
| 与 `push` 的关系 | 共用 `pending_`：事务未收尾时 `try_push` / `try_push(span)` / 另一个 `write` 都返回失败（阻塞版 `push` 会一直自旋，事务期间不可调用） |
| 唤醒 | `commit` 发布后才 `notify_waiter()`，与 `try_push` 同一条路径 |

### 22.2 明确不采纳

| 来源 | 为什么不抄 |
|---|---|
| 每槽序号（crossbeam/JCTools） | 那是 MPMC 的必需品（每槽至少一次原子操作）；SPSC 有双侧缓存索引，批量下更省 |
| 满时丢旧值（C# `BoundedChannelFullMode`） | 需要"生产者回收消费者未读槽"的协议；无锁 SPSC 里交给调用方 `try_pop` 一次更简单也更可控 |
| `SequenceBarrier`（Disruptor） | 用于多个消费者按序处理；单消费者下 `tail_` 本身就是屏障 |
| `select`（Go） | C++ 没有对应语法原语；`wait_pop_for` 的超时返回让调用方自己组多路等待 |

### 22.3 实测收益

同批量 32、同容量 1024、Haswell 2.4GHz 绑核 0/2，三次交错（v5 快照；v6 的 `write(32)` 约 520 Mops/s，见 §34.7）：

| 变体 | 第 1 次 | 第 2 次 | 第 3 次 |
|---|---|---|---|
| `try_push(span)` + `try_pop(span)` | 341.6 | 327.1 | 349.3 Mops/s |
| `write(32)` + `commit` | **556.4** | **607.8** | **646.5** Mops/s |

收益来自省掉一次"缓冲区 → 环"的拷贝：对象直接构造在最终槽位里。这与 Disruptor 把
`next(n)` 而不是 `publish(T)` 当主入口是同一个理由。

### 22.4 测试

- 事务写与 `split()` 的用例保留；当前总数 **94 个 / 17 个 suite**，其中所有权语义由
  `SpscRingRuntime.SplitConsumesRingAndMoveKeepsContents`、`SpscRingRuntime.DroppingBothHandlesReleasesContents`、
  `SpscRingStorage.MovingRingMovesOwnershipAndSplitConsumesIt`、`SpscRingSplit.HandlesExposeOnlyTheirSide` 锁定；
- 容器内 TSan、ASan+UBSan+LSan 等为 v5 快照（69/69），v6 改动后未复跑，文档不据此声称新数字；
- v6 最终命名：`try_` = 非阻塞、裸名 = 满/空自旋；旧接口不是"并存"，而是被这套名字统一取代（§25.5）。

---

## 23. 回应 nexus-queue 对"缓存对端索引"的批评

### 23.1 批评本身是对的，但它针对的是另一种代价结构

nexus-queue 的论点是：缓存对端索引想省掉"读对方缓存行"，但在 ping-pong（深度 ≈ 1）里
副本几乎总是恰好过期，于是你**既付了比较、又付了重读**，还不如直接读。

这句话的前半段是对的：我们的 `cons_head_cache_` 在单发单收时确实几乎每次都要重读 `head_`
（`tail == cons_head_cache_` 恒成立）。但"直接读更省"只在**缓存检查位于快路径且要额外原子**时成立。
我们的检查在**自己的私有行**上（L1 常驻，~1ns），省掉的是**对端刚改过的行的跨核传输**
（40–100 cycles）——省的是转账，不是查余额。方向相反。

更关键的是**过期方向**：`prod_tail_cache_` 只可能**低估**可用空间，`cons_head_cache_` 只可能**低估**
可读条数，所以过期最坏的结果是多说一次"满/空"、多读一次对端行；**永远不会**说"有空间"而写越界、
也不会说"有数据"而读到未发布槽。这是"缓存索引"与"每槽序号"两条路线的根本差别：前者把风险放在
性能上，后者把风险放在每槽一次原子上。

### 23.2 直接 A/B：把缓存关掉

v5 曾用开关 `FRB_CACHE_PEER_INDEX`（默认 1）做 A/B；**v6 已删除该宏**，缓存对端索引无条件启用。
历史开关的实现等价于下面的代码：`has_room_for`/`readable_count` 在 0 时每次都直读对端行：

```cpp
#if FRB_CACHE_PEER_INDEX
    if (head - prod_tail_cache_ != ring_capacity()) return true;   // 私有行，1ns
#endif
    prod_tail_cache_ = tail_.load(std::memory_order_acquire);       // 跨核传输，40~100 cycles
```

当前代码（无宏、无 `#if`）：

```cpp
if (head - prod_tail_cache_ != ring_capacity()) {
    return true;                                    // 缓存说没满，放行
}
prod_tail_cache_ = tail_.load(std::memory_order_acquire);
return head - prod_tail_cache_ != ring_capacity();
```

同一台机（Haswell 2.4GHz，绑核 0/2，`--benchmark_min_time=0.2s`），交替编译：

| 指标 | 默认（缓存对端索引） | `-DFRB_CACHE_PEER_INDEX=0`（历史开关） |
|---|---|---|
| `throughput/2_frb_single` | 92.1（多次 92–160，噪声最大的一档） | **35.4** |
| `throughput/3_frb_bulk32` | 370.9–372.1 | 329.6 |
| `throughput/26_frb_write32` | 546.2–601.5 | 467.1 |
| `latency/2_frb_single` p50 | **78.9–81.4 ns** | 89.0 |
| `latency/2_frb_single` p99 | 125.3–126.5 | 124.0 |
| `latency/2_frb_single` p99.9 | **135.3** | 152.9 |
| 平均队列深度 | 126 | **276** |

三个结论：

1. **连 ping-pong 时延都是缓存版更好**（81 vs 89 ns）。因为省掉的是生产者对 `tail_` 的读——
   那个行刚被消费者 `store(release)` 过，处于 M 态，读它必须把行搬过来。
2. 关掉缓存后**消费者成为瓶颈**（每次 pop 都要 acquire 读 `head_` 的 M 态行），生产者跑在前面，
   于是 `mean_depth` 从 126 涨到 276 —— 深度是**结果**，不是原因。
3. 批量/事务写路径收益小一些（329 vs 371、467 vs 602），因为批量下索引开销本来就被摊薄了；
   但方向一致。

### 23.3 所以"解决了吗"

- **正确性上**：这不是"待解决的问题"，而是设计即排除了它 —— 缓存只允许低估，永不越界。这条有
  模型穷举（TLC 41/141/417 状态）+ TSan 69/69（v5 快照）兜底。
- **性能上**：在这台机器、这个实现里，缓存索引在**所有**测过的档位都更快（最高 2.6×、最低 1.1×），
  所以 v6 直接删除开关、无条件启用，不再保留"换机器后实测反转"的旁路。
- **未采纳的加固**：曾考虑"连续 k 次判空后切直读"的自适应旁路。实测显示没有触发它的区间
  （连深度 1 的直接读都更慢），属于过度设计，故不做。

### 23.4 与早期"V4 更快"的旧数据的关系

早期用 rdtsc 手写基准时曾测到"无缓存 V4 p50 = 19ns < 本设计 44ns"。那次的口径是**先攒积压再逐条打点**
（带排队时延），且同一份代码的吞吐在 ±30% 漂移。换成 Google Benchmark 的"1 条在途 ping-pong"
（`SetIterationTime` + 手工时间戳）后，同机同核的结论反过来了（81 vs 89）。旧数字保留在 §16 并标注口径，
不作为缓存索引的反证。
---

## 24. 容量取整年代的分析（历史；已被 v6 删除，现为任意容量精确）

> **本节只记录历史论证**：v6 已彻底删除 `bit_ceil` 取整与"容量必须是 2 的幂"的约束，
> 构造时给多少就是多少，槽位数恰好等于 `capacity()`。下面的"浪费""掩码 vs 取模"用于解释
> 为什么最终选了物理游标，不代表当前实现仍会取整。

### 24.1 浪费上界是 2×

`capacity = bit_ceil(N)` 保证 `N ≤ capacity < 2N`，所以槽位数组最多是"刚好够用"的 2 倍。
真实浪费取决于 `N` 离上一个 2 的幂有多远：

| 请求 `N` | 实际 `capacity` | 多出来的槽位 | 浪费比例 | 若 `sizeof(T)=1KB` 的额外内存 |
|---|---|---|---|---|
| 1000 | 1024 | 24 | 2.3% | 24 KB |
| 1025 | 2048 | 1023 | 50.0% | 1.0 MB |
| 3000 | 4096 | 1096 | 26.8% | 1.1 MB |
| 5000 | 8192 | 3192 | 39.0% | 3.1 MB |

也就是说：**`N` 落在 2 的幂附近时，这个代价可以忽略；只有"刚好超过 2 的幂"才接近 2 倍**。
例如想要 1024 条就写 1024，而不是 1025。

### 24.2 当时为什么选取整：`& mask` 与 `% capacity` 差多少

掩码寻址是 `index & (capacity - 1)`，一条 AND，1 cycle，且不占端口。非 2 的幂容量必须做取模。
实测（`tools/idx_probe.cpp`，Haswell 2.4GHz，`-O3 -march=native`，2 亿次，每次一轮 store+load）：

| 寻址方式 | cycles/次 | 相对掩码 |
|---|---|---|
| `pos & (cap-1)`（容量 1024） | **1.99** | 1.00× |
| `pos % 1000`（编译期常量） | 3.76 | 1.89× |
| `pos % capacity`（运行期容量） | 3.61 | 1.81× |
| 私有物理游标 `if (++phys == cap) phys = 0` | 3.85 | 1.93× |

即：**换来"零浪费"要多付约 1.6–1.9 cycle/次寻址**（运行时取模在这里被 GCC 强度削减成比较+条件减，
真除法会更贵）。对单条吞吐（8B 载荷约 6.4 ns/条 ≈ 15 cycle）是 10%~12%；大批量路径则几乎无影响——
一条 run 内部地址是连续的 pphys + ip，取模/回绕只在 run 的起点算一次。

### 24.3 当时列出的三条路（第 2 条后来落地了，见 §32）

| 方案 | 浪费 | 每次寻址成本 | 备注 |
|---|---|---|---|
| 掩码 + 取整（当时的默认） | <2× | 1 cycle | 与 DPDK `rte_ring`、Disruptor 一致 |
| 精确容量 + 私有物理游标（cmp/cmov） | 0 | 上表 3.85 是**分支版**（`if (++phys == cap)`）；落地版写成无分支的"加完比较、越界减一次"，实测在噪声内 | 生产者/消费者各存一份在 `[0, capacity)` 内的物理下标 —— **已实现，见 §32** |
| 精确容量 + 运行期取模 `ppos % capacity` | 0 | +0.8–0.9 cycle（编译期常量） | 静态版可让编译器生成"乘倒数"，动态版要存 magic number |

当时的结论是"**默认取整**"：省下的是每条消息的地址计算，浪费的是一次性分配的闲置槽位。
后来发现第 2 条完全可以做成无分支（编译成 `cmp` + `cmov`），于是它成了默认路径 —— 容量精确、也不付分支代价。

### 24.4 实践建议

1. 容量现在随便写：要 1000 条就写 1000，`capacity()` 就是它。
2. 2 的幂容量依然没有额外优势（同一条寻址路径），不必为了性能去凑。
3. 内存吃紧且 `T` 很大时：优先"减少条数 + 减小 `T`"（例如存索引/指针而不是整条消息），
   这比换寻址方案省得多；本库的批量/零拷贝路径本来就是为这种用法准备的。

---

## 25. 命名与可见性审查（2026-12）

用户要求："审查类、变量、函数名，使用实际中广泛使用和明确意义的名称"。以下是这一轮的全部改动，
原则只有两条：**一个操作一个名字**；**名字要能在别的库里找到同样的叫法**。

### 25.1 改名表（v5 第一轮，部分已被 §25.5 再次改名）

> 下表是 v5 当轮的结果，保留用于对照 `space()` → `remaining_capacity()` 这类仍然有效的命名。
> 其中 `try_claim` / `write_chunk` / `front_bulk` / `consume_up_to` / `max_size` 在 v6 又被
> `write_span` / `read` / `consume` / `capacity()` 取代，**以 §25.5 为准**。

| 旧名 | 新名 | 依据 |
|---|---|---|
| `space()` | `remaining_capacity()` | Java `BlockingQueue.remainingCapacity()`、Rust `remaining()` |
| `claim(n)` | `try_claim(n)` | 本库 `try_` = 可能失败且永不阻塞；Aeron 也有 `tryClaim` |
| `write_run`（类型） | `write_chunk` | rtrb 的 `WriteChunk` |
| `write_run::size()`（原=槽位数） | `capacity()` = 槽位数，`size()` = 已构造条数 | std 容器语义：`size` 是已有元素，`capacity` 是预留 |
| `write_run::built()` | `size()` | 同上 |
| `write_run::abandon()` / `abandon_run` | `abort()` / `abort_chunk` | RAII 事务/流式库的通用叫法 |
| `consume_all_upto` | `consume_up_to` | 英语单词拼写 |
| `consumer::peek(max)` | `consumer::front_bulk(max)` | 与环上方法同名（v5 时环仍暴露这些方法），一个操作一个名字 |
| `consumer::release(n)` | `consumer::pop_front(n)` | 同上（并补了无参 `pop_front()`） |
| `waiter_present_` | `has_waiter_` | 布尔字段用 `has_`/`is_` 前缀，读起来就是问题本身 |
| `refresh_readable` | `readable_count` | 返回值是"可读条数"，函数名应说出这一点 |
| `has_space_for` | `has_room_for` | 与 `remaining_capacity` 同一套词汇 |
| `frb::cacheline_size` / `frb::separation_size` | 移入 `frb::detail` | 是实现细节，不属于公共契约 |
| `spsc_ring::mask`（public） | 改为私有 | 内部寻址细节；公共契约只保留 `capacity()` |

语义上唯一需要调用方注意的变化：`write_chunk::size()` 现在是"已构造条数"，
循环上界请用 `capacity()`。

### 25.2 顺便修掉的缺陷

`consumer::pop<U>()`（v5 时的名字，现为 `try_pop<U>()`）原来声明成 `std::optional<value_type>`，却返回 `try_pop<U>()`——
`U` 与 `T` 不同时会编译失败（只是此前没人实例化到）。已改成 `std::optional<U>`。

### 25.3 验证

- 全量重建 0 告警；Windows 侧 `frb_test` **95 tests / 17 suites** 全绿（约 210 ms）；
- 十个示例（`examples/01`–`10`）全部 exit 0；`README.md` 里 8 段完整程序由
  `tools/check_readme_examples.ps1` 抽取后逐个编译运行通过（8/8）；
- 基准 `throughput/26_frb_write32`、`api/12_consume_max16` 正常跑；
- 容器内 GCC 14 TSan、ASan+UBSan+LSan、Clang 18 TSan、Clang 18 C++20 复验（v5 快照，见 `tools/verify_matrix.sh`）。

### 25.4 第二轮（历史）：曾把 `try_` 前缀整个删掉

> 本节与 §25.5 / §25.6 合起来就是"第二、三轮 API 演化"：第二轮统一**名字**（`try_` = 非阻塞、
> 裸名 = 自旋），第三轮把**所有权**从环搬到句柄（§25.6）。

v5 的句柄方法叫 `producer::try_push` / `consumer::try_pop`。v6 中途一度认为"失败与否已由返回类型
表达，`try_` 是冗余"，把环与句柄一起改成裸名 `push` / `pop`（非阻塞语义）。这轮改动留下的
编译期断言继续有效：`SpscRingSplit.HandlesExposeOnlyTheirSide` 用变量模板断言
"`producer` 没有 `try_pop`/`pop`/`front`，`consumer` 没有 `try_push`/`push`/`write`"，再用
`has_unified_observers<H>` 对 `producer` / `consumer` **两个句柄**断言同一组观测签名
（`size`/`empty`/`full`/`remaining_capacity`/`capacity`）；环本身连这些观测都没有（§25.6），
同一用例里还写了 `!has_try_push<ring_t> && !has_try_pop<ring_t>`。将来谁再给句柄加"更顺口"的别名，
测试会直接失败。

### 25.5 第三轮（最终）：`try_` = 非阻塞，裸名 = 自旋

**动机**：`std::vector` 的 `push_back` 与 `emplace_back` 是历史债务——同一个操作因为"参数形态不同"
被拆成两个名字，调用方每次都要想"我这次该用哪个"。新库没有兼容包袱，就不该复制这份债务：
写侧只保留**一个参数包入口**，传左值就拷贝、传右值就移动、传构造参数就地构造，由约束决定。
但"参数形态"归一之后，**阻塞语义**仍然需要两个名字——它不是历史包袱，而是调用方必须做的选择：

- `try_push` / `try_pop`：**立即返回**，满/空时用 `bool` / `size_type` / `optional` 报告失败，适合
  "失败就退避/丢弃/做别的事"的循环；
- `push(args...)` / `pop(T&)`：**满/空时自旋**到成功，`void` 返回，适合"我就是要放/取，且愿意烧 CPU"
  的场合；它们不睡眠，需要休眠请用 `wait_pop*`。

这正是 rigtorp/SPSCQueue 的命名约定（`try_push` vs `push`），也是阻塞队列（`put`/`take`）的语义：
**读名字就知道会不会阻塞**，而不是去读返回类型再猜。批量只提供非阻塞版：`try_push(span)` 能写多少
写多少；"阻塞到整段写完"需要先保证 `src.size() <= capacity()`，否则永远等不到，故不提供。

**改名表（本轮，旧 → 新）**

| 旧（v6 中途） | 新（最终） | 说明 |
|---|---|---|
| `push(args...)`（非阻塞，`bool`） | `try_push(args...)` | 非阻塞语义回到名字里 |
| 环上的 `try_emplace(args...)` | 并入 `try_push(args...)` | 参数包统一，不再按形态分家；`write_span::try_emplace` 仍在 |
| `push(args...)`（无阻塞版） | `push(args...)`（新增，`void`，自旋） | 裸名 = 满时自旋，与 `try_` 成对 |
| `push(span)` | `try_push(span)` | 批量只非阻塞，返回实际条数 |
| `pop(T&)`（非阻塞，`bool`） | `try_pop(T&)` | 非阻塞语义回到名字里 |
| `pop<U>()` | `try_pop<U>()` | 返回 `std::optional<U>`，`U` 可转换 |
| `pop(span)` | `try_pop(span)` | 返回实际弹出条数 |
| `pop(T&)`（无阻塞版） | `pop(T&)`（新增，`void`，自旋） | 裸名 = 空时自旋，与 `try_` 成对 |
| `write_chunk` | `write_span` | 名字点明"一次写事务的开始" |
| `reserve` / `publish` / `discard` | `write(max)` + `write_span::emplace` / `commit` / `abort` | 事务生命周期收进一个对象 |
| `try_claim(n)` | `write(max)` | 同一档位；`write_span` 即当年的 claim chunk |
| `consume_all(f)` / `consume_up_to(max,f)` | `consume(f)` / `consume(max,f)` | 无界/有界同形 |
| `max_size()`（静态） | `capacity()`（运行期） | 任意容量后没有静态上界 |
| `spsc_ring<T, N>`（静态容量） | `spsc_ring<T>` | `N` 模板参数删除 |
| `spsc_ring_dyn<T>` | `spsc_ring<T>` | 动态容量即唯一形态 |
| 句柄 `push` / `pop` / `write` | 句柄 `try_push` / `push` / `try_pop` / `pop` / `write` | 读写方法只存在于句柄上；环自身不再有这些名字（§25.6） |

**`write_span` 取代 `write_chunk`**

```cpp
auto w = feed.write(64);        // 圈定最多 64 个空槽；capacity() == 0 表示当前满
for (std::size_t i = 0; i < w.capacity(); ++i)
    w.emplace(args_for_i);      // 就地构造，size() 随之增加
w.commit();                     // 发布 size() 条；w.commit(k) 只发布前 k 条
// 未 commit 就离开作用域，或显式 w.abort()：
// 已构造元素全部销毁，head_ 不动，槽位回到可用状态
```

| 成员 | 语义 |
|---|---|
| `operator bool` | `capacity() != 0`，即事务是否拿到槽位 |
| `capacity()` | 本次事务圈定的槽位数（≤ 请求的 `max`，`0` = 满） |
| `size()` | 已构造但尚未提交的条数 |
| `at(i)` | 第 `i` 个槽的 `T*`（已构造或裸槽，取决于是否 `emplace` 过） |
| `emplace(args...)` | 就地构造一条，`size()++` |
| `try_emplace(args...)` | 构造失败返回 `nullptr`，不 `size()++` |
| `commit()` / `commit(n)` | 发布全部 / 前 `n` 条（`n > size()` 按 `size()` 截断） |
| `abort()` | 销毁已构造的 `size()` 条，游标不动；析构函数等价于 `abort()` |

**句柄统一（第三轮后半已过时，见 §25.6）**：`auto [feed, drain] = std::move(ring).split();`。
`producer` 与 `consumer` 各自只暴露自己那一侧的方法，可观测接口是同一组六件
`size()` / `empty()` / `full()` / `remaining_capacity()` / `capacity()` / `get_allocator()`。
注意这不再是"环上有什么、句柄上就有什么"：重构后**环只拥有存储**（`capacity()` / `get_allocator()` /
`split()`），读写方法只存在于句柄上，所以不存在"环上 `try_*`、句柄上裸名"的第二套词汇这一提法也一并作废。

**删除清单**（v6 不再存在；除本节与 §25.1/§34.3 的历史对照表外，正文与示例不应再出现）：
旧批量/事务名 `push_bulk`、`pop_bulk`、`front_bulk`、`consume_all`、
`consume_up_to`、`try_claim`、`reserve`、`publish`、`discard`、`write_chunk`、`spsc_ring_dyn`、
静态容量模板参数 `N`、静态 `capacity`、静态 `max_size`、`storage::inlined` / `storage::separate`、
`slot_holder`、`FRB_CACHE_PEER_INDEX`。注意 `try_push` / `try_pop` **不在**删除清单里——它们是
最终命名的非阻塞入口。

**验证**：`frb_test` **95 tests / 17 suites 全绿**；`examples/01`–`10` 十个示例全部 exit 0；
基准注册名同步改为 `throughput/2_frb_single`、`3_frb_bulk32`、`4_frb_zerocopy`、`15_frb_consume`、
`16/17/18_frb_bulkN`、`26_frb_write32`，`api/1_push_pop`、`api/2_push_args_pop`、`api/5_write_pop_front`、
`api/6_consume16`、`api/11_read_pop_front64`、`api/12_consume_max16`、`latency/2_frb_single` 均正常跑通。

### 25.6 第三轮后半（2026-12，最终）：所有权拆分 —— `split()` 消耗环

**动机**：§25.4/§25.5 只解决了"名字"，没解决"谁能调"。重构前的形状是"环对象自己就能
`try_push`/`try_pop`，同时又能 `split()` 出一对句柄"——句柄只是视图，环永远还在：

```cpp
frb::spsc_ring<Msg> q{1000};
auto [feed, drain] = q.split();   // 旧：q 仍然可用
q.try_push(x);                    // 生产线程绕过 feed 直接写，所有权约定形同虚设
```

类型系统并不阻止这件事：旧 `split()` 交出的句柄不拥有任何东西，环也不必被交出；
"P 侧只调生产者方法"只能靠注释和 review 维持。

**四个方案**

| 方案 | 形态 | 结论 |
|---|---|---|
| A 保持单对象，`split()` 只是视图 | 环继续暴露双侧方法 + 可选句柄 | 不改问题：绕过句柄仍然合法 |
| B 编译期角色标签（`spsc_ring<T, Role>` 或 tag 参数） | 角色进类型，存储仍是同一份 | 能挡跨侧调用，挡不住"直接拿环用"；每个 API 多一个模板参数，推导变复杂 |
| C **`split()` 消耗环，句柄拥有存储**（rtrb 风格） | 环只留存储与 `split()`，读写只在句柄上 | **采纳**：误用变编译错误；句柄 move-only 顺带把"一个线程一个句柄"写进类型 |
| D 只允许单对象，删掉 `split()` | 删句柄，回到环上一把梭 | 最简单，但放弃编译期区分 P/C，也放弃"两半分居两个线程/两个对象" |

选 C 而不是 D 的理由：本库的核心卖点之一就是"生产/消费两侧在类型上分开"（§22.1），
D 会把它整条撤回；而 A 的问题恰恰是用户报告的"所有权约定形同虚设"。B 需要给每个调用点
加标签，且环对象依然能读写，收益不如 C 直接。

**采纳 C 的代价（不是零成本，写下来避免以后重复讨论）**

- 环变成只拥有存储的壳：`spsc_ring` 只剩 `capacity()` / `get_allocator()` / `split()`，连
  `size()`/`full()` 都没有——想看积压必须持有句柄。
- 多一层 `std::shared_ptr`：句柄各 16 B；构造时多一次控制块分配（`make_shared` 让控制块与
  `detail::ring_state` 同块；槽数组仍是另一次独立对齐分配，`SpscRingAllocator.CountsOneAllocationAndFreesItOnDestruction`
  统计的正是后者）。
- 引用计数只在 `split` / 移动 / 析构时动一次；句柄 move-only、稳定态没有原子 RMW，`try_push`/`try_pop`
  的指令序列与重构前一致（§35 的 174 Mops/s 仍是同一量级）。
- `split()` 右值限定：lvalue 环必须 `std::move(q).split()`，否则编译错误。这是有意的摩擦——
  提醒"交出去之后 `q` 就是空壳（`capacity() == 0`）"。
- 生命周期：两个句柄共同拥有槽数组 + 游标，**最后一个引用销毁时**才析构环里剩下的对象、归还
  分配器内存（`SpscRingRuntime.DroppingBothHandlesReleasesContents`）。句柄被 move 之后，源句柄
  仍可查、可安全失败（`capacity() == 0`，`try_push` 返回 false、`write` 返回空 span、
  `try_pop` 返回 false），见 `SpscRingSplit.MovedFromHandlesAreSafeAndEmpty`。

**形状**

```cpp
auto [feed, drain] = frb::spsc_ring<Msg>::split(1000);   // 一步到位（推荐）
// 或
frb::spsc_ring<Msg> q{1000};
auto [feed, drain] = std::move(q).split();               // 交出后 q 是空壳
// 或
auto [feed, drain] = frb::make_ring_pair<Msg>(1000);     // 工厂版
```

`split()` 为 `&&` 限定且 `noexcept`；`static split(size_type, alloc)` 一步到位、不再需要先构造环。

**测试适配器**：单测与基准里大量用例只关心"环的行为"，不关心所有权形状。`src/test/ring_support.hpp`
的 `frb_test::ring<T, Allocator>` 构造时调用 `spsc_ring<T, Allocator>::split(capacity, alloc)`，把
`producer` + `consumer` 包回 `try_push`/`try_pop` 的单对象风格。它**只用于测试与基准**
（`src/bench/*.cpp` 全部经它例化，另有少数基准直接写 `frb::spsc_ring<uint64_t>::split(n)`），
不属于公开头文件的 API；所有权相关断言仍直接对 `frb::producer`/`frb::consumer` 写
（`SpscRingSplit.HandlesExposeOnlyTheirSide`、`SpscRingStorage.MovingRingMovesOwnershipAndSplitConsumesIt`）。

**验证**：Windows `frb_test` **95 tests / 17 suites** 全绿；新增/改写的所有权用例：
`SpscRingRuntime.SplitConsumesRingAndMoveKeepsContents`、`SpscRingRuntime.DroppingBothHandlesReleasesContents`、
`SpscRingStorage.MovingRingMovesOwnershipAndSplitConsumesIt`、`SpscRingSplit.MovedFromHandlesAreSafeAndEmpty`；
`SpscRingSplit.HandlesExposeOnlyTheirSide` 里的 `static_assert` 现在同时断言 `!has_try_push<ring_t> && !has_try_pop<ring_t>`。

---

## 26. 按 C++26 提案的形状重写等待路径（C++23 基线）

### 26.1 只谈并发：C++26 真正能改进本库的两项

结论先行（实测矩阵见 [docs/CXX26.md](docs/CXX26.md)）：

| 设施 | 提案 | 三家实现实测（libstdc++ 16.2 / libc++ 20 / libc++ 21） | 本库决定 |
|---|---|---|---|
| `constexpr` 原子 | P3309R3 | 都没有（三家 `__cpp_lib_constexpr_atomics` 均为 0） | 接口已全部 `FRB_CONSTEXPR`，标准库跟上即可常量求值 |
| 可失败/定时等待 | **P2643R2** | 都没有（`__cpp_lib_atomic_wait = 201907L`） | concept 探测 + 两条实现，有就切到内核定时等待 |
| `fetch_max/min` | P0493R5 | 有 | 不用（本库没有共享计数器） |
| `hazard_pointer` / `rcu` | C++26 | 头文件不存在 | 不用（单消费者，槽位回收问题不存在） |
| `atomic_ref` 更新 | P2835/P3323 | libstdc++ 16.2 有（`202603L`）、libc++ 20/21 只有 `201806L` | 不用（直接持有 `atomic<uint64_t>`） |

P3309 这一行做过专门的容器验证（`tools/probe_constexpr_atomics.cpp`，`clang++-20/21 -std=c++26 -stdlib=libc++`）：
两家 libc++ 都报 0，与社区结论"Neither GCC 16 nor libc++ 21 ships it"一致 —— 于是本库的
`FRB_CONSTEXPR` 保留为**形状**（C++23 起这样标注合法），不赌任何一家实现的时间表。

数据通路的原子操作已经是最小充分集（§6），C++26 没有更省的同步可选；所以"按 C++26 重写"
落在**等待路径**上。

### 26.2 代码形状：按 C++26 的接口写、按 C++20 的实现跑

```cpp
// src/frb/spsc_ring.hpp
template <class Atomic>
concept has_fallible_timed_wait =
    requires(Atomic& a, typename Atomic::value_type old, std::chrono::nanoseconds d) {
        a.try_wait(old);
        a.wait_for(old, d);
        a.load(std::memory_order_relaxed);
    };

template <class Atomic>
bool wait_for_change(Atomic& flag, typename Atomic::value_type old, std::chrono::nanoseconds timeout) noexcept {
    if constexpr (has_fallible_timed_wait<Atomic>) {
        return flag.wait_for(old, timeout).has_value();   // P2643：内核定时等待
    } else {
        /* C++20 基线：自旋 + 每 64 次 yield，到点返回 false */
    }
}
```
用 `requires` 探测成员存在性而不是宏版本号 —— "宏说有、成员没实现"的半成品标准库出现过，
成员探测是唯一可靠的判断。

`wait_pop_for`（5.10）改成三段：短自旋（`FRB_WAIT_SPIN`）→ 置 `has_waiter_` → 循环
"`pop` / 读 `head_` / 到点返回 / `wait_for_change`"。新增 `wait_pop_until`（5.12，与
P2643 的 `wait_until` 同形），`consumer` 句柄同步转发。

**为什么置 `has_waiter_` 对 P2643 尤其重要**：`atomic::wait_for` 只在"值变化或被 notify"时提前返回；
生产者不知道有人在等就不会 notify，定时等待会一直睡到 deadline。置标志让 `notify_waiter()` 真的叫醒它。

### 26.3 顺带更正的文档错误：`atomic::wait` 在 MinGW 上不是"yield 自旋"

`tools/probe_wait_backend.cpp` 用线程 CPU 时间判定（判据：阻塞期间 CPU 增量 ≈ 0）：

```
wait 墙钟 = 312.294 ms      wait CPU = 0.000 ms (0%)
notify -> 返回延迟 = 198200 ns
判定：wait 进入内核阻塞
对照：pause 自旋 300ms 的 CPU = 312.500 ms
```
即 libstdc++ 在 MinGW 上走 `bits/atomic_wait.h` 的 **mutex+condvar 代理**
（`_GLIBCXX_HAVE_PLATFORM_WAIT` 未定义时的通用实现）：不占 CPU，但唤醒约 200 µs（Linux futex 1~3 µs）。
原先 9 处文档/注释里"Windows 上退化为 yield 自旋"的说法已全部改正（README、API、OVERVIEW、
SUMMARY、BENCHMARKS、示例与头文件注释）。

### 26.4 测试

新增 suite `SpscRingCxx26`（7 个用例）：
`TimedWaitConceptDetectsP2643Shape`（概念识别假原子 / 拒绝 `int`）、
`WaitForChangeRoutesThroughFallibleWait`（用只实现 P2643 形状的 `mock_timed_flag` 走标准分支，
证明"标准库跟上就自动切换"是编得过、跑得动的）、
`WaitForChangeTimesOutOnCxx20Baseline`（真实路径到点返回）、
`WaitForChangeReturnsWhenValueChanges`、
`WaitPopUntilRejectsPastDeadlineImmediately`、`WaitPopUntilWakesWhenDataArrives`、
`ConsumerHandleForwardsWaitPopUntil`。

Windows：v5 快照为 **76 tests / 14 suites** 全绿；v6 当前为 **95 tests / 17 suites**。

### 26.5 复现

```powershell
g++ -std=c++26 -O2 -I src tools/probe_cxx26_concurrency.cpp -o tools/probe_cxx26_concurrency.exe
./tools/probe_cxx26_concurrency.exe          # 特性矩阵
g++ -std=c++26 -O2 -pthread tools/probe_wait_backend.cpp -o tools/probe_wait_backend.exe
./tools/probe_wait_backend.exe               # atomic::wait 后端行为
xmake run frb_test --gtest_filter=SpscRingCxx26.*
```

---

## 27. 缓存行布局与数据区对齐

v6 删除了两处"标准设施依赖"：缓存行间距不再用 `std::hardware_*_interference_size`，
动态/内联双存储合并为唯一的 `detail::slot_storage<T, Allocator>`。
原则没变：**布局里每一条可能被不同核写的行，都必须独占一条缓存行**；间距常量必须能在跨平台时
显式冻结，而不是随编译器的 `-mtune` 悄悄改变 ABI。

### 27.1 缓存行间距：`FRB_FALSE_SHARING_RANGE` 平台特判

`FRB_FALSE_SHARING_RANGE` 是唯一的布局常量，平台默认值写死：

| 平台 | 默认值 | 依据 |
|---|---|---|
| s390x | 256 | 该架构缓存行/预取跨度更大 |
| x86-64 / aarch64 / ppc64 | 128 | 相邻行预取按 128B 块工作（§19.3 实测 64B 间距慢 20~40%） |
| 其它 | 64 | 保守兜底 |

```cpp
#if !defined(FRB_FALSE_SHARING_RANGE)
#    if defined(__s390x__)
#        define FRB_FALSE_SHARING_RANGE 256
#    elif defined(__x86_64__) || defined(__aarch64__) || defined(__powerpc64__)
#        define FRB_FALSE_SHARING_RANGE 128
#    else
#        define FRB_FALSE_SHARING_RANGE 64
#    endif
#endif

namespace detail {
inline constexpr std::size_t separation_size = FRB_FALSE_SHARING_RANGE;
}
```

要点：

* **不再引用 `std::hardware_destructive_interference_size`**。那个值随 `-mtune`/`-mcpu` 变，
  GCC 12+ 会发 `-Winterference-size`，且不同 TU 可能看到不同布局；平台宏是编译期常量，跨 TU 稳定。
* `-DFRB_FALSE_SHARING_RANGE=64` 可整体冻结布局（A/B、嵌入式省内存）；所有 TU 必须用同一个值。
* `detail::separation_size` 是唯一入口；类布局只依赖它，不再有第二个 `cacheline_size` 常量。

### 27.2 六条缓存行的物理布局

`detail::ring_state<T, Allocator>` 的成员按"谁写"分线，共 6 条 `separation_size`（`spsc_ring` 自身
只是一个 16 B 的 `shared_ptr` 壳，句柄各 16 B；这些行都在这块由 `make_shared` 分配的状态里）：

| # | 成员 | 写者 | 说明 |
|---|---|---|---|
| 1 | `head_` | 生产者 | 写索引，release 发布 |
| 2 | `tail_` | 消费者 | 读索引，release 发布 |
| 3 | `has_waiter_` | 消费者（置位 / 清除） | 唤醒提示，避免无谓 `notify`；生产者只读 |
| 4 | 生产者私有：`prod_tail_cache_`、`write_phys_`、`pending_index_`、`pending_phys_`、`pending_` | 仅生产者 | 缓存对端尾、物理游标、事务基准与状态 |
| 5 | 消费者私有：`cons_head_cache_`、`read_phys_` | 仅消费者 | 缓存对端头、物理游标 |
| 6 | `slots_`（数据区句柄） | 双方只读句柄 | `detail::slot_storage<T, Allocator>` |

每条形如：

```cpp
alignas(detail::separation_size) std::atomic<size_type> head_{0};
alignas(detail::separation_size) std::atomic<size_type> tail_{0};
alignas(detail::separation_size) std::atomic<bool> has_waiter_{false};
alignas(detail::separation_size) size_type prod_tail_cache_{0};
alignas(detail::separation_size) size_type write_phys_{0};
alignas(detail::separation_size) bool pending_{false};
alignas(detail::separation_size) size_type cons_head_cache_{0};
alignas(detail::separation_size) size_type read_phys_{0};
alignas(detail::separation_size) detail::slot_storage<T, Allocator> slots_;
```

**曾经漏掉第 6 条**：`slots_` 一度没有 `alignas`，句柄与消费者私有行同线。单条吞吐从
**174 Mops/s 掉到 52 Mops/s**——消费者读 `read_phys_` 会把 `slots_` 所在行一起拉成 M 态，
生产者随后读 `slots_` 的基址就跨核。修法就是上面的 `alignas(detail::separation_size)`，
并加了回归测试 `SpscRingStorage.DataHandleSitsOnItsOwnCacheLine`：`sizeof(frb::detail::ring_state<T>) ≥ 6 × separation_size`、
`alignof ≥ separation_size`、且 `sizeof % separation_size == 0`（重构后这些行在 `ring_state` 里，`spsc_ring` 本身只是 16 B 的壳）。

### 27.3 数据区：`detail::slot_storage<T, Allocator>` 一次对齐分配

数据区只有一种策略：构造时用分配器做一次对齐分配，之后不再增长。

```cpp
template <class T, class Allocator>
class slot_storage {
    using slot_alloc = typename std::allocator_traits<Allocator>::template rebind_alloc<slot<T>>;
    slot<T>* data_;
    std::size_t size_;
public:
    explicit slot_storage(std::size_t count, const Allocator& alloc = Allocator());
    // 分配 count 个 slot<T>，基址按 separation_size 对齐；内部额外 padding
};
```

* **分配器 rebind 到 `slot<T>`**：用户给的是 `Allocator<T>`，数据区存的是 `slot<T>`（含对齐 padding），
  所以必须 rebind；`get_allocator()` 返回原始 `Allocator` 的副本。
* **需要 `separation_size` 对齐**：首槽不能骑在缓存行边界上；分配器只保证 `alignof(slot<T>)` 时，
  内部多申请一段并向前对齐（padding），因此 `capacity` 条槽的实际字节数可能略大于 `capacity * sizeof(slot<T>)`。
* **没有内联路径**：v5 的 `storage::inlined` / `storage::separate` / `slot_holder` / 内联零分配已全部删除；
  即使容量很小也走分配器（默认 `std::allocator`），行为统一。
* 移动 = 搬指针，源变空；`slot_storage` 不可拷贝。

### 27.4 测试与验证

`SpscRingStorage` suite 7 个用例：
`SeparationAndCachelineConstantsAreConsistent`（`separation_size` 是 2 的幂、是 64 的整数倍；
`spsc_ring` 不可拷贝、可移动）、
`DynamicBufferUsesAlignedAllocation`（首槽基址 `% separation_size == 0`，且满足 `alignof(T)`）、
`MovingRingMovesOwnershipAndSplitConsumesIt`（移动只搬 `shared_ptr`、存储地址不变、源 `capacity() == 0`；
对源再 `std::move(b).split()` 之后 `b` 也是空壳，句柄照常读写）、
`DataHandleSitsOnItsOwnCacheLine`（上面的 6 行回归，断言对象是 `detail::ring_state` 的
`sizeof`/`alignof`/取模，`spsc_ring` 本身只是 16 B 的壳），
外加三个载荷生命周期用例 `ImplicitLifetimePayloadRoundTripsThroughBulkCopy`、
`NonImplicitLifetimePayloadUsesRealConstruction`、`TriviallyCopyableWithoutTrivialDefaultCtorUsesBulkCopy`。

**Windows：95 tests / 17 suites 全绿（约 210 ms）**；`xmake build -a` 0 告警；
x86-64 默认间距 128B，`throughput/2_frb_single` 约 174 Mops/s（修复 `slots_` 对齐后）。

### 27.5 复现

```powershell
xmake run frb_test --gtest_filter=SpscRingStorage.*
xmake f -c --cxflags="-DFRB_FALSE_SHARING_RANGE=64"; xmake build frb_bench   # 冻结成 64B 再 A/B
xmake f -c --cxflags=""                                                       # 还原平台默认
```

---

## 28. 对象生命周期：`std::construct_at` 与 `std::start_lifetime_as`

§27 换掉了缓存行常量与动态分配。这一节处理另一半"手工活"：槽位里的对象怎么开始和结束生命。
结论先给：**placement new 并没有被淘汰，它只是被分成了两条标准路径**——

| 类型 | 用什么 | 为什么 |
|---|---|---|
| 隐式生命周期（标量、聚合、`trivially copyable` 的类） | `std::start_lifetime_as<T>` / `start_lifetime_as_array<T>` | 字节就位 = 对象存在，不需要构造函数；这是 C++23 P2590 给的标准入口 |
| 非隐式生命周期（`std::string`、`std::unique_ptr`…） | `std::construct_at(ptr, args...)` | 构造函数必须真的跑；`start_lifetime_as` 要求隐式生命周期类型，用不了 |

### 28.1 为什么不是"全部换成 start_lifetime_as"

`std::start_lifetime_as<T>(void*)` 的语义是"我拿到的这块存储里已经有 T 的字节，请在**不读不写**字节的前提下
让 T 对象开始存在"。它要求 `std::is_implicit_lifetime_v<T>`：标量、满足约束的类（平凡析构 + 要么平凡默认构造、
要么是聚合）。`std::string` 不满足——`string` 内部有指针，值语义依赖构造函数建立不变量，光"字节就位"是空指针。
所以：

* `try_push(args...)` / `write_span::emplace`：**一律 `std::construct_at`**（C++20 的标准写法，
  与 placement new 等价，但可以在常量求值里用，也更容易被工具识别）；
* `try_push(std::span<const T>)` / `try_pop(std::span<T>)` 的 trivially copyable 快路径：`memcpy` 之后调
  `std::start_lifetime_as_array<T>(bytes, n)` 显式开启整段对象生命周期，取代过去"memcpy 完再
  `std::launder` 取指针"的隐式约定；
* 非平凡类型的批量路径：`std::construct_at` 逐条构造 + `std::destroy_at` 销毁。

### 28.2 代码

```cpp
#if defined(__cpp_lib_start_lifetime_as) && __cpp_lib_start_lifetime_as >= 202207L
#    define FRB_HAS_START_LIFETIME_AS 1
#else
#    define FRB_HAS_START_LIFETIME_AS 0
#endif

template <class T>
[[nodiscard]] inline T* slot_ptr(slot<T>* s) noexcept {
#if FRB_HAS_START_LIFETIME_AS
    if constexpr (std::is_implicit_lifetime_v<T>) {
        std::byte* const raw = s->raw;
        return std::start_lifetime_as<T>(static_cast<void*>(raw));   // 不触碰字节
    } else
#endif
        return std::launder(reinterpret_cast<T*>(s->raw));           // 构造过的对象：去掉旧指针来历
}
```
`construct_run` 的平凡路径：

```cpp
std::memcpy(dst, src, n * sizeof(T));
#if FRB_HAS_START_LIFETIME_AS
static_cast<void>(std::start_lifetime_as_array<T>(static_cast<void*>(dst), n));
#endif
```

### 28.3 版本门与降级

* 本库基线是 **C++23**（`-std=c++23` 起）；本机 libstdc++ 16.2 的
  `__cpp_lib_start_lifetime_as = 202207`、`__cpp_lib_is_implicit_lifetime = 202302`，**都有**。
* 旧工具链（如容器内 GCC 14 的 libstdc++ 14）没有 P2590：宏未定义 → `FRB_HAS_START_LIFETIME_AS = 0`，
  `slot_ptr` 退回 `launder`，行为不变。这是"探测而不是硬依赖"的理由。
* C++20 已不是支持档位（源码使用 C++23 的 `std::start_lifetime_as` 探测与 `if consteval` 等）；
  `FRB_CONSTEXPR` 与 P2643 的 `concept` 探测仍保留，标准库跟上即自动生效。

### 28.4 测试

新增 3 个用例（suite `SpscRingStorage` 现在 7 个）：
`ImplicitLifetimePayloadRoundTripsThroughBulkCopy`（POD 结构体跨环形边界的批量拷贝，验证 memcpy +
`start_lifetime_as_array` 之后值完全正确）、
`NonImplicitLifetimePayloadUsesRealConstruction`（`std::string` 超出 SSO，验证真的构造/析构）、
`TriviallyCopyableWithoutTrivialDefaultCtorUsesBulkCopy`（默认构造完全不平凡、拷贝/析构平凡 → 仍走 memcpy）；
另有编译期 `static_assert`：`std::is_implicit_lifetime_v<pod_point>` 为真、`std::string` 为假，
`detail::has_start_lifetime_as` 与宏一致，以及 §28.6 那张概念分界表的四条断言。

**Windows：95 tests / 17 suites 全绿（约 210 ms）**；`xmake build -a` 0 告警。

### 28.5 复现

```powershell
xmake run frb_test --gtest_filter=SpscRingStorage.*
# 三档标准下的降级验证（同一份源码）
foreach ($s in 'c++20','c++23','c++26') { g++ "--std=$s" -O2 -I src tools/lifetime_check.cpp -o t.exe; ./t.exe }
# 概念分界（P3247R2 之后怎么写判据）
g++ -std=c++26 -Wall -Wextra tools/trivial_probe.cpp -o trivial_probe.exe; ./trivial_probe.exe
```

### 28.6 三种概念：trivial / trivially copyable / implicit lifetime

C++26 **P3247R2**（[原文](https://open-std.org/jtc1/sc22/wg21/docs/papers/2024/p3247r2.html)）弃用了
`std::is_trivial`：它把两个互不相关的检查——"可否平凡默认构造"和"可否按字节复制"——粘成一个 trait，
实际代码几乎总是只需要其中一个。libstdc++ 16 在 C++26 模式下会因此对 `is_trivial` 发
`-Wdeprecated-declarations`。

**本库从不使用 `is_trivial`**，而是按路径查那个路径真正需要的性质：

| 路径 | 判据 | 为什么是它 |
|---|---|---|
| 往裸存储里 `memcpy`（`try_push(span)` 的构造分支） | `is_trivially_copyable_v<T>` | 字节复制合法；并且 trivially copyable ⇒ 隐式生命周期，`start_lifetime_as_array` 才成立 |
| 往已存在的对象里 `memcpy`（`try_pop(span)` 搬出） | `is_trivially_copyable_v<T> && is_trivially_copy_assignable_v<T>` | 这里替代的是**赋值**；P3247R2 举的例子 `struct S { const int i; };` 正是 trivially copyable 但不可赋值 |
| 跳过析构 | `is_trivially_destructible_v<T>` | 平凡析构没有可观察行为 |
| `std::start_lifetime_as` | `is_implicit_lifetime_v<T>`（P2674；没有该 trait 时退化到 trivially copyable，更窄但安全） | 标准规定的"字节成对象"前提 |

实测（`tools/trivial_probe.cpp`，`-std=c++26`；`trivial` 一列用
`is_trivially_default_constructible && is_trivially_copyable && is_trivially_destructible` 拼出来）：

```
int                                trivial=1 trivial_copy=1 implicit_life=1 trivial_copy_assignable=1
pod_point                          trivial=1 trivial_copy=1 implicit_life=1 trivial_copy_assignable=1
trivial_default_nontrivial_copy    trivial=0 trivial_copy=0 implicit_life=1 trivial_copy_assignable=1
const_member                       trivial=0 trivial_copy=1 implicit_life=1 trivial_copy_assignable=0
nontrivial_default_ctor            trivial=0 trivial_copy=1 implicit_life=1 trivial_copy_assignable=1
std::string                        trivial=0 trivial_copy=0 implicit_life=0 trivial_copy_assignable=0
```
两条反直觉的读数：`trivial_default_nontrivial_copy`（拷贝构造非平凡）**不是** trivially copyable，
却是隐式生命周期（它有平凡的合格构造函数）；`const_member` 可以 memcpy 却不可赋值。
而 `nontrivial_default_ctor`（默认构造用户提供、拷贝与析构平凡）本库照收，批量路径仍走 `memcpy`
——再次说明本库要求的从来不是 "trivial type"，而是"这条路径需要的那个性质"。
这些分界都以 `static_assert` 钉在 `src/test/spsc_ring_test.cpp` 的 `lifetime_probe` 命名空间里。

---

## 29. 作为"通用并发原语"的能力边界（含实测）

### 29.1 问题

这个库被当作"通用"的东西来用：任意类型、任意线程模型、任意消费方式。
但它是 SPSC 环形队列，有几条边界是**结构性的**，不是性能问题。把它们写成数字，
比在文档里写"请注意"有用。

### 29.2 五类场景的实测

基准：`src/bench/general_bench.cpp`，Haswell i7-4700MQ 4C8T 2.4GHz，绑核 0/2，容量 1024，
每轮 50 万条，`--benchmark_filter=general/`。moodycamel 用作同场景对照。

| 场景 | 本库 | 对照 | 结论 |
|---|---|---|---|
| 载荷内部带 `std::atomic`（`refs` 内联） | **编译期拒绝** | — | 内联原子让类型不可移动/不可拷贝，`static_assert` 触发 |
| 同上，原子放到外部、载荷持指针（32B） | 21.1 Mops/s | moodycamel 93.2 | 能用，但 32B 载荷本身就只有 ~20 Mops/s（见 §16 载荷扫描） |
| `std::unique_ptr<blob>` 所有权转移 | 4.35 Mops/s | moodycamel 6.11 | 每次一条堆分配 + 归还在消费者线程，环不是瓶颈 |
| 对象必须**归还**给生产者 | 单环 167–295 → 两环 65–85 Mops/s | — | 回传要第二条环，吞吐掉到原来的 1/2 ~ 1/4 |
| 多个生产者 | 1.93–4.14 Mops/s（外部 `mutex`） | `deque` + `mutex` 10.6–12.8 | 锁下"满了重试"毫无意义，不如直接用 `deque` |
| 消费者是别处写的（`std::function` 每条回调） | 107.8 Mops/s | 模板 + `consume(max, f)` 288.5 | 类型擦除 + 间接调用把每条约 2.7× 成本加上去 |

### 29.3 三条结论

1. **"通用"指类型，不指线程模型**：任意载荷都可以用（不要求默认构造、支持 move-only），
   但**恰好一个生产者、一个消费者**是硬约束。多生产者要么外部加锁（比 `deque` 慢），要么换 MPMC 队列。
2. **载荷不能带"跨线程共享的可变状态"**：载荷里的 `std::atomic` 会让类型不可移动（连编译都过不了）；
   需要通过指针把状态放到环外，或者改成"传句柄 + 第二条环回传"——后者吞吐掉到 1/2 ~ 1/4。
3. **消费者必须紧耦合**：模板 + 批量接口（`consume(max,f)` / `read(max)`）是这个库的速度来源；
   把消费者抽象成 `std::function` 每条回调，会丢掉约 2/3 吞吐（107.8 vs 288.5 Mops/s）。

### 29.4 该用 / 不该用

| 该用 | 不该用 |
|---|---|
| 一个线程产出、一个线程消费，载荷是值类型 | 需要多生产者（用 MPMC，或外部锁 + 队列） |
| 消费者自己写、能用模板/批量接口 | 消费者必须是类型擦除的回调（每条约 3× 成本） |
| 对象归消费者所有（取走后销毁或自行管理） | 对象要频繁归还生产者（需要第二条环，吞吐掉到 1/2 ~ 1/4） |
| 追求"每条消息一次缓存行传输"的延迟 | 载荷里有 `std::atomic`/`std::mutex` 等就地状态 |

### 29.5 复现

```powershell
xmake build frb_bench
./build/windows/x64/release/frb_bench.exe --benchmark_filter=general/ --benchmark_min_time=0.05s
```
源码里对第一条边界有编译期证据（`src/bench/general_bench.cpp`）：

```cpp
struct atomic_inline_payload { std::uint64_t seq; std::atomic<int> refs{1}; };
static_assert(!std::is_move_constructible_v<atomic_inline_payload>);   // 环的 static_assert 会拒绝它
```

## 30. 数据区摆放：内联 vs 单独分配（历史；v6 只保留单独分配）

> **v6 结论**：`storage::inlined` / `storage::separate` / `slot_holder` 已全部删除，`spsc_ring`
> 永远通过 `detail::slot_storage<T, Allocator>` 单独分配数据区。本节保留 v5 的实测，用来说明
> "为什么最终放弃内联路径"；其中的 `storage` 策略参数与 `spsc_ring_dyn` **已不存在**。

### 30.1 问题：同一个环，换个地址就差一倍

§19.2 已经用两个诊断程序证明过结论：**同一份算法、同一条工作量，把数据区从"和索引行同一个分配单元"
挪到"单独分配"，吞吐从 152/160/183 变成 391/395/447 Mops/s**。反过来也见过：
`throughput/2_frb_single` 在本机某些位置跑 96–142，某些位置 207–286。

也就是说，内联策略把"环的元数据"和"槽位数组"绑在一个分配单元里，两者的**页内相位、4K 别名、
L1/L2 组索引**都被分配器一次决定；这个决定不受调用方控制，也不随代码改变。它影响的是
"每搬运一条消息要几次缓存行迁移"，所以是 1.5~3 倍的量级。学界把它叫"内存摆放彩票"。
v6 的选择是：**不让类模板替用户买这张彩票**——数据区永远单独分配，地址由分配器决定。

### 30.2 当时的方案：把"数据区放哪"做成策略参数（v6 已删除）

v5 曾把 `storage` 作为第三个模板参数暴露给用户：

```cpp
namespace frb::storage {
    struct inlined {};   // 数据区与元数据同一个分配单元（零分配）
    struct separate {};  // 数据区单独按 separation_size 对齐分配
}
template <class T, std::size_t N, class Storage = storage::inlined>
class spsc_ring;
```

实现上多了一层 `slot_holder`：`inlined` 直接持有 `alignas(separation_size) slot<T> data_[N]`，
`separate` 持有一个空状态的 `slot_storage` 并在构造函数体里再分配。两个细节当时值得记：

* **先构造空持有者、再分配**：避免分配抛异常时成员还没构造完、析构却已经读 `slots_`；
* `separate` 的环**不可移动**、构造**可能抛**：`noexcept(inlined_storage)` 与 `static_assert`
  把差异写进类型。

v6 删除它的原因很直接：策略选择把"地址落在哪"变成**编译期**的事，而用户既无法预知哪个更好，
也无法在换分配器后保持同一选择；现在统一为"永远单独分配"，地址交给分配器（§33）。

### 30.3 实测

测量工具：`tools/probe_storage.cpp`（同一块 8KB 缓冲，把内联环放在第 0/128/256/512/1024/2048/4096
字节的相位上；所有变体**交错执行** 7 轮取中位，避免"先测的那个吃高频"）。

三轮交错的相位中位（Mops/s，v5 实测，绑核 0/2，每轮 100 万条）：

| 变体 | 第 1 轮 | 第 2 轮 | 第 3 轮 |
|---|---|---|---|
| `inline@+0B` | 104.7 | 106.8 | 110.2 |
| `inline@+128B` | 131.7 | 107.8 | 133.9 |
| `inline@+256B` | 93.5 | 121.7 | 126.4 |
| `inline@+512B` | 98.9 | 154.5 | 92.5 |
| `inline@+1024B` | 108.1 | 103.2 | 122.2 |
| `inline@+2048B` | 92.2 | 108.2 | 119.0 |
| `inline@+4096B` | 106.6 | 98.7 | 91.4 |
| **`storage::separate`** | **180.4** | **153.5** | **166.2** |

读数：

1. **内联策略的相位间差异 1.4~1.7×**（最差 91.4，最好 154.5），而且"哪个相位快"每轮都不一样 ——
   这就是彩票本身，不是可预测的规律。
2. `storage::separate` 在同三轮里落在 153~180，**没有出现 90 那一档**。
3. Google Benchmark 里另有一组"每进程只跑一个变体"的对照（容量 1024、1M 条）：
   `2_frb_single` 176.5/222.0/274.0（min/median/max，**spread 1.55×**）。
   当年还有一个 `separate` 变体的基准（v6 已随策略一起删除，名字不再引用），
   **注意这里内联的中位更高（222）**：基准里那个 `frb_single_impl` 对象恰好落在好相位上 ——
   这恰好是"内联策略的结果不可迁移"的反面证据，而不是"内联不会中彩票"。
4. 批量路径几乎不受影响：`throughput/3_frb_bulk32` 362–365 与当时的 `separate` 批量版 339–340，
   量级相同（run 内一次搬 32 条，单次搬迁的相位差异被摊薄）。
5. **单独分配要付一笔"多碰一个页"的延迟**：1 条在途 ping-pong 的 p50，内联 56–74 ns、
   `separate` 99–107 ns（p99 与 p99.9 反而接近：119–125 vs 110–125）。原因很直接：
   每条消息既碰元数据行又碰数据行，两个分配单元在两个页上，TLB 多一次；内联时两者常在同一页。
   所以 `separate` 是"用一点延迟换吞吐的稳定性"，不是全面更优。

### 30.4 结论：v6 固定为"单独分配"

* 内联路径的吞吐是"1.4~1.7× 的轮盘赌"，而单独分配把结果压到"±10% 的窄带"；库无法替用户保证
  内联对象落在好相位，所以 v6 直接删掉内联选项。
* 代价是低负载下每条多碰一个页：p50 比内联高约 30~40 ns（30.3 第 5 条）。这是**有意接受**的取舍——
  单条延迟的上限仍由缓存行迁移决定，而可复现的吞吐对大多数流水线更重要。
* 地址的"相位"现在由分配器回答：池/arena 分配器可以把数据区放到期望的位置；`std::allocator`
  则交给系统。库不再提供 `storage::*` 参数，也不再有 `spsc_ring_dyn`。

### 30.5 复现

```powershell
# 相位对照（历史探针；只对照 inline 相位与 separate，不再有 dyn/storage 参数）
g++ -std=c++23 -O3 -march=native -I src tools/probe_storage.cpp -o tools/probe_storage.exe -pthread
tools/probe_storage.exe 1000000 7

# 工程内基准（当前只剩统一类型）
xmake build frb_bench
./build/windows/x64/release/frb_bench.exe --benchmark_filter="throughput/(2_frb_single|3_frb_bulk32)" --benchmark_min_time=0.2s
```

---

## 31. 学术定位与可移植性边界（2026-12）

### 31.1 我们的设计在文献里叫什么

| 本库的做法 | 文献出处 | 说明 |
|---|---|---|
| 两个单调计数器 + 每边物理游标 | Lamport 1977（TSE SE-3(2)） | 原文用 mod k 计数器，**b 个槽就能写满**；"N−1 槽"是后来把索引压进 `[0,N)` 的工程变体；本库用物理游标消掉取模 |
| 双侧缓存对端索引 | Lê–Guatto–Cohen–Pop 2013（SBAC-PAD'13）的 **WeakRB**，论文把软件缓存归功于 Lee 等 2009 | 论文给了三平台实测：SC 直译只有峰值 0.6%/1.25%，加缓存+批量后达峰值 |
| `commit(n)` 批量发布 | Milman-Sela 等 BQ（SPAA'18 / TOPC'22）的 futures linearizability | 线性化点 = 链接整批的那次发布；我们不做形式化，但语义同源 |
| 只依赖一 release store + 一 acquire load | 同上 | **没有**同行评审的"每消息一次原子操作"SPSC；单消费者独占释放旧块（uSPSC）是唯一能去掉原子的场景 |

### 31.2 可移植性：为什么仍标注 x86-only

x86-TSO 保证 LoadLoad/LoadStore/StoreStore，所以 `release`/`acquire` 编译成普通 `mov`。
ARMv8.3 的 **RCpc** 把 acquire 编成 `LDAPR`，而 `LDAPR` 可与在前的 `STLR`（不同地址）错序
（Geeson 2026 论文用 litmus 实测到 Store-Buffering 的 `0-0` 结果）。本库的逐条依赖：

| 场景 | 依赖的顺序 | 实现 | RCpc |
|---|---|---|---|
| 发布槽位 / 读槽位 | W→W、W→R | `store(release)` / `load(acquire)` | 成立 |
| 判满 / 判空 | R→W、R→R | `load(acquire)` | 成立 |
| 唤醒 Dekker | **R→A** | `atomic_thread_fence(seq_cst)` | 成立（`dmb ish`） |
| 重读自己的索引 | 无要求 | `load(relaxed)` | 成立 |

即：**没有**裸依赖 R→A 的地方；按语义推断 ARM 上应当正确。但"推断"不是证据 —— 没有 ARM 实机，
GenMC 也没有 ARMv8/RISC-V 模型（只支持 SC/TSO/RA/RC11/IMM）。所以文档继续写 x86-only，
并把这个表放在 `docs/SPSC_ACADEMIA.md` §3.4 与 `docs/MEMORY_MODEL.md` §2 的引用块里。

### 31.3 没做但值得做的两件事

1. **块池扩容**（uSPSC, Euro-Par'12）：写满换块、消费者读空后释放旧块，单消费者独占所以
   不需要 hazard pointer/epoch；比"再分配 + 迁移"干净。本库容量构造时定死，故只记录、不做。
2. **GenMC 有界检验** `write`/`commit` 事务：固定 2 线程、容量 4、客户端展开 4 条、断言消费序列等于生产序列。
   这能补上 TLA+（容量 ≤4 的线性化点）覆盖不到的 C11 弱内存层。Docker 可用时做，脚本放 `tools/genmc/`。

### 31.4 复现与阅读

- 综述与文献：`docs/SPSC_ACADEMIA.md`（312 行，含 DOI 列表）。
- 工业实现对照：`docs/SPSC_SURVEY.md`（17 个实现、10 条误传纠正）。
- GenMC 的工业用法参考：rigtorp/SPSCQueue 的 `verification/genmc/run.py`。

## 32. 任意容量：单调游标 + 每边物理游标（v6）

用户要求："参考上述重构代码库，做成任意容量吧"（依据 `docs/SPSC_SURVEY.md` 里 rigtorp / `rtrb` / boost 的做法）。
v6 已删除 `bit_ceil` 取整：`spsc_ring<T> r{1000}` 的 `capacity()` 就是 1000，一个槽不多给。
§24 记录了取整年代的完整分析，仅作历史；本节是 v6 的实现与代价。

### 32.1 问题

掩码寻址 `index & (capacity - 1)` 只有一条 AND，但它要求容量是 2 的幂，于是 `bit_ceil` 把请求值抬到最近的 2 的幂：
`1025 → 2048` 浪费 **50%** 槽位（§24.1）。精确容量若用 `pos % capacity`，运行期是真除法
（约 20–40 周期），静态版虽能生成"乘倒数 + 移位"，但 v6 只有运行期容量，用不上。
取整与取模都不合意，于是选第三条路。

### 32.2 第三条路：每边一条物理游标

关键观察：**判空满与找槽位是两件事，可以分开做。**

- 判空满继续用单调 64 位游标：`size = head - tail`，`full ⟺ head - tail == capacity`，一次无符号减法；
- 找槽位用**每条边私有**的物理游标，取值恒在 `[0, capacity)`：

```cpp
// detail::advance_phys
constexpr ring_size_t advance_phys(ring_size_t phys, ring_size_t n, ring_size_t cap) noexcept {
    phys += n;                                  // n ≤ cap、phys < cap ⇒ 至多越界一次
    return phys >= cap ? phys - cap : phys;     // 编译成一条 cmp + 一条 cmov
}
```

这样容量就是请求值，**不取整、不留哨兵槽、不做除法**。三个不变量：

| 不变量 | 说明 |
|---|---|
| `write_phys_` 与 `head_` 同余 | 由生产者独占推进；`write(max)` 返回的 `write_span` 记录本次事务的基准物理位置 |
| `read_phys_` 与 `tail_` 同余 | 由消费者独占推进；`clear()` 后直接置为 `write_phys_`，`head_ = tail_` |
| 一次推进 `n ≤ capacity` | 批量路径用 `first = min(n, capacity - phys)` 截成两段，保证单步不越界 |

`write(max)` 返回的 `write_span` 持有基准物理位置与一条连续游标，第 `i` 条的位置是
`advance_phys(base_phys, i, capacity)`；`commit(n)` 发布后把 `write_phys_` 推到
`advance_phys(base_phys, n, capacity)`，`abort()` 则原地不动（已构造元素销毁）。
`pending_` 只标记"生产者有一个未提交事务"，**只有生产者读写它**；消费者从不读 `pending_`，
等待者是否被唤醒只由 `has_waiter_` 决定。

与 rigtorp 的差别：rigtorp 也用物理游标，但**保留一个 slack 槽**（`nextWriteIdx == capacity` 即回绕，`capacity()` 返回 `capacity - 1`）；
我们不需要 slack，因为满/空判定完全由单调游标负责，物理游标只管地址。

### 32.3 代价

`tools/idx_probe.cpp`（2 亿次，每次一轮 store + load，链式依赖，Haswell 2.4GHz，`-O3 -march=native`）：

| 寻址方式 | cycles/次 | 相对掩码 |
|---|---|---|
| `pos & (cap-1)`（容量 1024） | **2.01** | 1.00× |
| `pos % 1000`（编译期常量） | 3.73 | 1.86× |
| `pos % capacity`（运行期） | 3.62 | 1.80× |
| 分支版物理游标 `if (++phys == cap) phys = 0` | 3.87 | 1.92× |
| **落地版** `phys += 1; if (phys >= cap) phys -= cap;` | 4.72 | 2.35× |

这是**最坏形状**的上界：循环被"地址依赖链"绑死，每次迭代都在等下一次下标。
真实环里这条链与临界区重叠——单条路径的瓶颈是缓存行跨核迁移（40–100 cycles），批量路径每 chunk 只推进一次。

库级 A/B：用临时宏把 `slot_at_phys` 换回 `phys & (cap-1)`（容量固定 1024，两者逐位等价），
同一份 bench 二进制分别测 `throughput/2_frb_single` 与 `throughput/3_frb_bulk32`。
结论：**没有系统性差别**，两组数字都落在本机 1.5–3× 的轮间抖动里（当前这台 Haswell 笔记本跑同一二进制，
相邻两轮可以从 174 Mops/s 掉到 14 Mops/s）。所以这里不声称具体百分比，
只声明"换路后没有可测的回退"，并以功能测试与 sanitizer 为准（§32.5）。

### 32.4 语义变化

| 项 | v5（取整/双类型） | v6（任意容量/单类型） |
|---|---|---|
| 容量 | `bit_ceil(requested)` | `capacity() ==` 构造参数，**精确** |
| 类型 | `spsc_ring<T, N>` + `spsc_ring_dyn<T>` | 只有 `spsc_ring<T>` |
| 请求值记录 | 另存 `requested_capacity` | 不需要；`capacity()` 就是请求值 |
| `capacity == 0` | 仅旧动态版允许 | 合法：永远为空的环，也是移动后源对象的状态 |
| 溢出检查 | `requested > 2^62` 抛 | `n * sizeof(slot<T>) + padding` 溢出 `size_t` 抛 `std::invalid_argument` |
| 上界查询 | 旧的 `max_size()` | `capacity()`（运行期函数） |

容量 0 的环不是错误状态：`split()` 仍可用（两侧句柄都观测到 `capacity() == 0`），句柄上
`try_push` 永远返回 `false`、`try_pop` 永远返回 `false`/空。注意阻塞版 `push` / `pop` 对容量 0 的环交出的句柄会永远自旋——
这是"裸名 = 等到成功"的直接推论，调用方要么在构造时就避免 0，要么只用 `try_` 系。
（`split()` 之后对空壳再 `split()` 得到的是没有存储的句柄，属误用；移动后的空环同样只该被复用或销毁。）

### 32.5 测试与验证

`SpscRingCapacity` 5 例：容量 1/2/3/100/1000/1024/1025/3000 的构造后 `capacity()` 精确、
1000 条写满再读空、容量 100 的 5 轮回绕、容量 1 与 3 的"每几次就绕一圈"、容量 10 上
`read(max)` 被末尾截成 3 条 + `try_push(span)` 分 2+3 两段 + `write(max)` 只剩 2 槽。
`SpscRingRuntime.KeepsRequestedCapacityExactly` 覆盖 1/2/3/100/1000/1024/1025 与 `0`。
`SpscRingStorage` 的容量用 100（非 2 的幂），移动/析构/批量/线程用例照旧。

- Windows：`xmake build -a` 0 告警；**95 tests / 17 suites 全绿（约 210 ms）**；十个示例全部 exit 0。
- 容器四套（GCC 14 TSan / ASan+UBSan+LSan / Clang 18 TSan / Clang 18 C++23）是 v5 快照；
  v6 改动后尚未复跑，文档不据此声称新数字。

### 32.6 复现

```
xmake f -c -y && xmake build -a && xmake run frb_test
F:\mingw64\bin\g++.exe -std=c++23 -O3 -march=native tools/idx_probe.cpp -o tools/idx_probe.exe && tools/idx_probe.exe
xmake build -r frb_bench && build/windows/x64/release/frb_bench.exe --benchmark_filter='throughput/(2_frb_single|3_frb_bulk32)/'
```

## 33. 分配器：`typename Allocator = std::allocator<T>`

### 33.1 为什么对外是 `Allocator<T>` 而不是 `Allocator<slot<T>>`

数据区实际是 `slot<T>[]`（裸字节 + `alignas(T)`），不是 `T[]`：槽位里构造的是"字节数组里的对象"，
不是数组元素。所以内部一定要 `rebind` 到 `slot<T>`。但**对外暴露的类型必须是 `Allocator<T>`**：

* 与 `std::vector<T, Allocator>` 一致——用户手里现成的 `pmr::polymorphic_allocator<T>`、池分配器、
  `std::scoped_allocator_adaptor` 都能直接塞进来；
* 若对外写成 `Allocator<slot<T>>`，用户得知道 `slot` 这个内部类型（它是 `detail` 里的实现细节），
  而且 `slot` 的布局（`alignas(T) std::byte[sizeof(T)]`）会变成 API 的一部分；
* `rebind` 是标准分配器模型本来就有的能力（`allocator_traits<A>::rebind_alloc<U>`），
  标准库容器自己也这么干，不额外要求用户实现任何东西。

```cpp
template <class T, class Allocator = std::allocator<T>>
class slot_storage {
    using slot_allocator = typename std::allocator_traits<Allocator>::template rebind_alloc<slot<T>>;
    using slot_traits    = std::allocator_traits<slot_allocator>;
    // ...
};
```

### 33.2 对齐：多要几百字节，换来"任意分配器都够用"

标准分配器只保证 `alignof(slot<T>)`（= `alignof(T)`）。本库要求基址按 `separation_size`（默认 128B）
对齐，否则第 0 个槽会跨界、并与索引行共享缓存行（§30）。做法是**上对齐**：

```cpp
static constexpr std::size_t max_padding_slots =
    (separation_size - 1 + sizeof(slot<T>) - 1) / sizeof(slot<T>);

raw_  = slot_traits::allocate(alloc_, count + padding);   // 多要 padding 个槽位
data_ = align_up(raw_, separation_size);                  // 基址上对齐
// 释放时归还 raw_（分配器给的原始指针），不是 data_
```

代价是每块数据区多不到 `separation_size` 字节（一个槽位数组中最多多 `floor(127 / sizeof(slot<T>))`
个槽位），一次性、与条数无关。收益是**分配器的对齐承诺不再是前置条件**：一个只保证 4 字节对齐的
分配器，也能得到 128B 对齐的槽位数组。若分配器已经保证 `alignof(slot<T>) >= separation_size`，
`padding` 编译期为 0，等于没有这一层。

`raw_` 与 `data_` 必须分开保存：`deallocate` 的契约是"把 `allocate` 返回的指针原样还回去"，
把上对齐后的指针还回去是未定义行为。

### 33.3 现在只有一种存储

§34 把存储策略合并掉之后，数据区**永远**是构造时向分配器要一次、基址上对齐到保护带：

| 情况 | 是否分配 | `Allocator` 是否参与 | 构造是否 `noexcept` | 可移动 |
|---|---|---|---|---|
| `std::allocator<T>`（默认） | 是，一次 | 是 | 否（可能 `bad_alloc`） | 是（两侧线程都停时） |
| 自定义分配器（池、arena、`pmr`） | 是，一次 | 是 | 否 | 同上 |

代价就是"一次分配"，收益是**一个类型、任意容量、分配器可控**，并且不再有"内联还是分离"这条会
影响 1.4–1.7× 吞吐的选择题（§30 的摆放彩票由分配器而不是类模板来回答）。

### 33.4 测试

`SpscRingAllocator`（5 例）：

| 用例 | 断言 |
|---|---|
| `CountsOneAllocationAndFreesItOnDestruction` | 构造 1 次分配、析构 1 次归还、在途字节归零；FIFO 正确 |
| `ReportsAndKeepsAllocatorInstance` | `get_allocator()` 返回同一实例；移动后分配器跟着存储走、源容量 0 |
| `CustomAllocatorStillYieldsSeparationAlignedSlots` | 只保证 `alignof(int)` 的分配器下，基址仍 `% separation_size == 0` |
| `RingUsesAllocator` | `spsc_ring<int, counting_allocator<int>>` 一次分配、写满读空、析构归还 |
| `ArenaBackedRingNeverTouchesOperatorNew` | 单调 arena（`bump` 分配）上的环正常工作——数据区确实来自调用方的内存 |

**95 tests / 17 suites 全绿**（Windows，MinGW GCC 16.2，约 155 ms，§34）。

### 33.5 复现

```powershell
xmake build -a
xmake run frb_test
```

### 33.6 不做什么

* 不做 `try_grow` / 动态扩容 / 分段增长：容量在构造时定死，满了就是背压（§24 与 §32 的容量语义）。
  需要"逻辑上无限"的流水线，用**多条环串联**（`examples/10_stage_pipeline.cpp`）而不是让环自己长。
* 不做 `Allocator` 的有状态相等比较特化：本库不交换/不比较分配器，只保存实例并在归还时用它。

## 34. 统一类型：一个环、运行期容量、分配器（2026-12，第三轮重构）

§32 让容量变成运行期的一个数，§33 让数据区可以由分配器提供。这一轮把两件事一次性做完：
**删掉"静态 N + 动态版"的双类型**，只留 `frb::spsc_ring<T, Allocator>`。

### 34.1 为什么要合并

| 旧形状 | 问题 |
|---|---|
| `spsc_ring<T, N>` + `spsc_ring_dyn<T>` | 两个名字、两套构造写法、文档要讲两遍；用户常问"该用哪个" |
| `detail::ring_core<T, Derived>`（CRTP） | 为"一份算法两种存储"付出的间接层；派生类要 `friend` 基类，析构顺序有坑（§20.1） |
| `storage::inlined` / `storage::separate` 第三参数 | 把"数据区放哪"暴露成编译期选择，而它影响 1.4–1.7× 吞吐（§30）——同一个二进制换个地址就变，用户无从判断 |
| 容量取整到 2 的幂 | 1000 条要 1024 个槽，1025 条要 2048 个槽（§24） |

合并之后：一个类型、一个构造参数、一个分配器；容量精确、绕回靠物理游标；数据区永远一次分配。

### 34.2 目标形状

```cpp
template <typename T, typename Allocator = std::allocator<T>>
    requires std::is_nothrow_destructible_v<T>
class spsc_ring {
public:
    using value_type   = T;
    using size_type    = detail::ring_size_t;   // uint64
    using allocator_type = Allocator;

    explicit spsc_ring(size_type capacity, const Allocator& alloc = Allocator());

    [[nodiscard]] size_type capacity() const noexcept;
    [[nodiscard]] Allocator get_allocator() const;
    // 交出存储：之后 *this 是空壳（capacity() == 0），读写只能经句柄。
    [[nodiscard]] std::pair<producer<T, Allocator>, consumer<T, Allocator>> split() && noexcept;

    spsc_ring(const spsc_ring&)            = delete;
    spsc_ring(spsc_ring&&) noexcept;        // 只搬 shared_ptr，源变成空壳
};
```

（本节记录的是第三轮改名当轮的形状；`split()` 的右值限定与"句柄拥有存储"是随后 §25.6 的
所有权拆分，最终签名以 §10 为准。）

没有基类、没有 CRTP、没有 `storage` 命名空间；容量是运行期函数 `capacity()`。

### 34.3 删掉的东西（迁移对照）

| 旧写法 | 新写法 |
|---|---|
| `frb::spsc_ring<int, 1024> r;` | `frb::spsc_ring<int> r{1024};` |
| `frb::spsc_ring_dyn<int> r(n);` | `frb::spsc_ring<int> r{n};` |
| `frb::spsc_ring<int, 1024, frb::storage::separate> r;` | `frb::spsc_ring<int> r{1024};`（永远一次分配） |
| `decltype(r)::capacity` | `r.capacity()` |
| `make_spsc_ring<int, 1024>(alloc)` | `make_ring_pair<int>(1024, alloc)`（或 `spsc_ring<int>::split(1024, alloc)`） |

同步清理：旧的存储策略套件整删；基准删除了所有 `dyn` / `separate` 变体；
`src/test/spsc_ring_dyn_test.cpp` 改名 `spsc_ring_runtime_test.cpp`、suite 名 `SpscRingDyn` → `SpscRingRuntime`。

### 34.4 物理游标是这一轮的技术前提

如果没有 §32 的物理游标，"运行期任意容量"就得靠 `%`（真除法，约 20–40 周期）或取整（浪费槽位）。
物理游标让"任意容量"和"2 的幂容量"一样快：

```cpp
[[nodiscard]] constexpr size_type advance_phys(size_type phys, size_type n, size_type cap) noexcept {
    phys += n;                        // n <= cap
    return phys >= cap ? phys - cap : phys;
}
```

写侧与读侧各持一条，互不可见；逻辑游标 `head_`/`tail_` 仍是单调 64 位。

### 34.5 这一轮抓到的真 bug：数据区句柄与消费者私有行伪共享

合并过程中单条吞吐从历史 126–170 Mops/s 掉到 **52**，而同进程的 rigtorp 是 207、moodycamel 是 180。
`tools/probe_pingpong.cpp`（同进程三路对照）排除机器噪声后，读数稳定在 45–60，说明是结构问题。

**根因**：`slots_`（`detail::slot_storage` 对象，里面是数据区指针与分配器）紧跟在消费者私有行
（`read_phys_`、`cons_head_cache_`）之后，落在**同一条缓存行**里：

```
[消费者行] read_phys_ | cons_head_cache_ | slots_.data_ | slots_.alloc_   ← 同一行
            消费者写                           生产者每次 try_push 读
```

于是每次 push 都在抢消费者刚写过的那条行（经典的伪共享），每条消息多两次缓存行迁移。

**修法**：给数据区句柄单独一条行。

```cpp
alignas(detail::separation_size) detail::slot_storage<T, Allocator> slots_;
```

**效果**：单条 52 → **174 Mops/s**（probe 内 147–213，同机 rigtorp 220–274）。

**回归测试**：`TEST(SpscRingStorage, DataHandleSitsOnItsOwnCacheLine)` 断言
`sizeof(frb::detail::ring_state<uint64_t>) >= 6 * separation_size`、`% separation_size == 0`、`alignof >= separation_size`
（x86 上状态正好 768B = 6 条 128B 行；`spsc_ring` 只是 16 B 的 `shared_ptr` 壳）。以后谁再把成员塞回消费者行，
这个断言会立刻掉下来。

### 34.6 `write_span` 改成连续游标

`write_span::emplace` 原来每条都重算 `phys_at(size_)`（`base_phys_ + size_` 再比较归约），
合并后 `write(32)` 从 646 掉到 250 Mops/s。改成持有一个连续游标 `T* cur_`（跨过末尾回到 `first_`）：

```cpp
T* p = std::construct_at(cur_, std::forward<Args>(args)...);
if (++cur_ == end_) cur_ = first_;
```

→ `write(32)` 回到 **约 520 Mops/s**（≥ 批量 `try_push(span)` 的约 346）。

### 34.7 最终实测（同一进程、三次中位数、绑核 0/2、1MiB 条、容量 1024）

| 场景 | 吞吐 |
|---|---|
| `throughput/2_frb_single`（单条 ping-pong） | 174 Mops/s |
| `throughput/3_frb_bulk32` | 346 Mops/s |
| `throughput/26_frb_write32`（`write(32)` + `commit`） | 约 520 Mops/s |
| `throughput/4_frb_zerocopy`（每条 `write` + `commit`） | 34.7 Mops/s |
| 对照 `5_src_rigtorp_master` | 207 Mops/s |
| 对照 `6_src_moodycamel_rwq` | 180 Mops/s（方差大） |
| 载荷 8B / 16B / 32B / 64B | 166 / 126 / 19.5 / 18.4 Mops/s |
| 单条时延 p50 / p99 / p99.9 | 63–85 / 96–120 / 144–189 ns |

`4_frb_zerocopy` 低是因为它每条都要 `write(1)` + `commit()` 两次调用（单条路径的两阶段发布），
不是回归；批量场景应该用 `write(32)` + `commit()`。

### 34.8 标准基线降到 C++23

这一轮同时把基线从 C++26 降到 **C++23**：C++26 的 constexpr 原子（P3309）与定时等待（P2643）都还没有
标准库实现（`docs/CXX26.md`），而 `start_lifetime_as`（P2590/P2674）在 C++23 就有。接口上的 `FRB_CONSTEXPR`
保留，等标准库实现后自动生效；`wait_pop_for` 的 P2643 探测也保留，没有就退回自旋 + 让出 CPU。

### 34.9 验证

- `xmake build -a` 0 告警；`xmake run frb_test` **95 tests / 17 suites 全绿**（约 155 ms）。
- 10 个示例全部 rc=0。
- `tools/check_readme_examples.ps1` **8/8 通过**（README 里的完整程序逐个编译运行，输出与文档一致）。
- `tools/probe_pingpong.cpp` 作为布局回归探针保留。

### 34.10 复现

```powershell
xmake f -c -y
xmake build -a
xmake run frb_test
xmake build -r frb_bench
build/windows/x64/release/frb_bench.exe --benchmark_filter='throughput/(2_frb_single|3_frb_bulk32|26_frb_write32)/'
g++ -std=c++23 -O3 -march=native -I src -I third_party/SPSCQueue-master/include tools/probe_pingpong.cpp -o probe -pthread
./probe
```

### 34.11 不做什么

- 不做动态扩容（`try_grow`/分段增长）：容量构造时定死，满了是背压；要"逻辑无限"就串多条环。
- 不恢复编译期容量版本：没有证据表明 `constexpr N` 能赢过物理游标的代价（§34.4），却要多养一个类型。
- 不再提供"内联/分离"策略参数：由分配器决定地址，比由类模板决定更可控（§30、§33）。

---

## 35. 单条 ping-pong 的性能归因（与 rigtorp、手写掩码环对照）

### 35.1 实测口径

数字全部来自 `tools/probe_pingpong.cpp`，不是 Google Benchmark 的宏基准：

* **同进程三路**：本库、rigtorp/SPSCQueue、一个最小 hand-rolled 掩码环，在同一循环里交替跑，
  排除"先跑的那个吃高频"；
* 生产者绑核 0、消费者绑核 2；容量 1024；每轮 1 MiB 条（`std::uint64_t`）；
* 每路跑 **9 轮取最好**；机器负载噪声约 **±15%**，所以只比较方向与量级，不比较小数点；
* 统计的是"端到端条/秒"：生产者 `try_push` 后自旋等消费者 `try_pop`，队列深度恒为 0~1。

### 35.2 三条路径的实测位置

| 实现 | 单条 ping-pong | 说明 |
|---|---|---|
| rigtorp/SPSCQueue | 207 Mops/s | 2 的幂容量 + 掩码，热路径最薄 |
| 本库（v6） | 174 Mops/s | 任意容量 + 事务 + 唤醒提示 |
| 最小 hand-rolled 掩码环 | 更快（差距与 §35.3 的指令/load 数一致） | 只保留 head/tail + 掩码，无任何附加语义 |

hand-rolled 比 rigtorp 还快，是因为它把最后一点"通用性"也去掉了：容量是编译期常量（无需 `capacity_` load）、
索引与数据指针同处一行（少一次跨行 load）、没有 `pending_` 事务、没有 `has_waiter_` 唤醒提示、也没有
发布屏障以外的任何分支，热路径只剩两次 load、一次 store 和一条 `and`。它是刻意做出来的"下界"，不是可用的库。

结论不是"本库慢"，而是**本库把三件额外的事放进了同一条热路径**，代价约 1.2×；
一旦进入批量，摊薄后反而反超（§35.4）。

### 35.3 汇编级差异

同一编译器（GCC 16.2，`-O3 -march=native`）、同一条 `push` 路径，手工数热路径基本块：

| 项 | rigtorp | 本库 v6 | 差异从哪来 |
|---|---|---|---|
| 指令数 | 约 10–12 条 | 约 18–20 条 | 见下 |
| load 次数 | 5 次 | 7 次 | 多 2 次 |

多出来的指令/load 逐项对应：

1. **`pending_` 事务检查**：写侧要判断"是否已有未提交的 `write_span`"，避免两个事务交错；
   rigtorp 没有事务概念，`try_push` 直接写。
2. **`has_waiter_` 唤醒提示检查**：消费者置位后，生产者在发布时需要决定是否 `notify_one`；
   这是一次私有行读 + 一次条件分支（通常预测为不唤醒）。
3. **任意容量物理游标前进**：`phys += 1; phys >= capacity ? phys - capacity : phys`
   编译成 `cmp` + `cmov`（约 2 条），而 2 的幂容量只需一条 `and`。
4. **`capacity_` 一次 load**：运行期容量存在对象里；rigtorp 的容量是模板参数，编译期立即数。
5. **数据区指针一次 load**：`slots_` 在独立缓存行（§27.2），每次寻址要读它的 `data_`；
   rigtorp 的缓冲区指针也在对象里，但它的索引行与数据指针同线，少一次跨行读。

这 5 项加起来就是"约 6–8 条指令 + 2 次 load"的来源，与实测 1.2× 的差距量级一致。

### 35.4 这些开销买到了什么

| 开销 | 买来的能力 |
|---|---|
| `pending_` 检查 | `write(max)` → `write_span` 事务：`emplace`/`try_emplace`/`commit(n)`/`abort()`，异常安全 |
| `has_waiter_` 检查 | 阻塞唤醒 `wait_pop` / `wait_pop_for` / `wait_pop_until`，且无等待者时不发 `notify` |
| 物理游标 `cmov` | 任意容量精确（`capacity()` 就是构造参数，不取整、不浪费槽位） |
| `capacity_` / `data_` load | 运行期容量 + 分配器提供的数据区（`get_allocator()`、任意容量） |

代价只在**单条、空队列、ping-pong** 这个最不利的形状上最明显。批量路径把事务与索引推进摊到 32 条：

* `try_push(std::span<const T>)` / `try_pop(std::span<T>)` 批量 32 条：约 **350 Mops/s**；
* `write(32)` + 逐条 `emplace` + `commit()`：约 **520 Mops/s**；
* 相比单条 174 Mops/s，分别是 **2×** 与 **3×**。

所以本库的定位不是"单条最快"，而是"单条不落后太多，批量/事务路径反超"。
要单条极限，用最小掩码环；要事务、阻塞唤醒、任意容量，用本库。
