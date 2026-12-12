# GenMC 验证记录

对象：[`include/spsc/spate.hpp`](../../include/spsc/spate.hpp) 的 push / flush / prefetch / pop / release，
以及 `write/read/drain`、`reserve/commit/peek/advance` 的复合路径。

**结论：受验证的模型上，六条不变量全部被 GenMC 穷举通过（`No errors were detected`，
无断言失败、无数据竞争）；注入的 7 个缺陷变体全部被检出。**

## 1. 模型与边界

### 1.1 协议状态与角色

| 状态 | 归属 | 语义 |
| --- | --- | --- |
| `head_` (atomic) | consumer 写 / producer 读 | 消费者已释放位置 |
| `tail_` (atomic) | producer 写 / consumer 读 | 生产者已发布位置 |
| `pcursor_` / `plimit_` | producer 私有 | 下一写位置 / 可写上界（= refill 时的 head + cap） |
| `ccursor_` / `cwindow_` | consumer 私有 | 下一读位置 / 可读上界（= prefetch 的 tail 快照） |
| `buf_[cap]` | 普通内存 | 环形缓冲；0 为「从未写入」哨兵 |

```text
push()      : if (pcursor_ == plimit_ && !refill()) return false;
              buf_[pcursor_ & mask] = v; ++pcursor_;        // 0 个原子操作
refill()    : head = head_.load(acquire);
              if (pcursor_ - head >= cap) return false;      // 环满
              plimit_ = head + cap;
flush()     : tail_.store(pcursor_, release);
prefetch()  : cwindow_ = tail_.load(acquire);
pop()       : if (ccursor_ == cwindow_) return false;
              out = buf_[ccursor_ & mask]; ++ccursor_;       // 0 个原子操作
release()   : head_.store(ccursor_, release);
```

[`spate_model.hpp`](./spate_model.hpp) 逐条复刻上述语义与内存序，注释标注了对应的方法名。

### 1.2 刻意未建模的部分

- `flags_` / `close()` / `close_from_consumer()`：只用于退出协商，不参与数据可见性。
- `T` 的构造/析构细节：模型用 `int` 赋值模拟 `construct_at` / `move` / `destroy_at`；
  pop 的 `destroy_at` 不复位哨兵，与真实实现一致。
- `alignas(SPSC_SPATE_SEPARATION)` 填充：只影响性能，不影响内存模型语义。
- `write()` 快路径的无符号减法：`plimit_ >= pcursor_` 恒成立（见 4.3），用纸面论证代替机器验证。

### 1.3 规格断言

全部写在 [`spate_model.hpp`](./spate_model.hpp) 的 `pop()` 里：

```cpp
assert(ccursor_ < cwindow_ && "pop outside the prefetched window");          // 不变量 2
assert(v >= 1 && "consumer read a slot the producer never wrote");          // 不变量 1
assert((size_type)v <= cwindow_ && "consumer read past the prefetched window"); // 不变量 2
assert(v == last_value_ + 1 &&
       "FIFO order violated / element lost / slot overwritten");            // 3/5
```

元素值是「逻辑序号 + 1」，所以「第 k 次成功 pop 读到 k+1」同时覆盖 FIFO、无重复、无丢失、无覆盖。

## 2. 用例矩阵与结果

环境：GenMC v0.20.0（RC11 内存模型），每个用例 120s 硬超时；`genmc --v2 -- -D... <driver>.cpp`。
RC11 下 `--bound` 不适用，小模型直接穷举。原始输出由 [`run_all.sh`](./run_all.sh) 生成。

### 2.1 主驱动：CAP × ROUNDS × BATCH（有界非自旋）

| 用例 | 命令行 | 执行数 | 结果 |
| --- | --- | --- | --- |
| A01 | `-DCAP=2 -DROUNDS=2 -DBATCH=1 sp_driver.cpp` | 10 | No errors |
| A02 | `-DCAP=2 -DROUNDS=3 -DBATCH=1 sp_driver.cpp` | 77 | No errors |
| A03 | `-DCAP=2 -DROUNDS=4 -DBATCH=1 sp_driver.cpp` | 310 | No errors |
| A04 | `-DCAP=4 -DROUNDS=2 -DBATCH=1 sp_driver.cpp` | 10 | No errors |
| A05 | `-DCAP=4 -DROUNDS=3 -DBATCH=1 sp_driver.cpp` | 35 | No errors |
| A06 | `-DCAP=4 -DROUNDS=4 -DBATCH=1 sp_driver.cpp` | 126 | No errors |
| A07 | `-DCAP=2 -DROUNDS=2 -DBATCH=2 sp_driver.cpp` | 15 | No errors |
| A08 | `-DCAP=2 -DROUNDS=3 -DBATCH=2 sp_driver.cpp` | 48 | No errors |
| A09 | `-DCAP=4 -DROUNDS=2 -DBATCH=2 sp_driver.cpp` | 10 | No errors |
| A10 | `-DCAP=4 -DROUNDS=3 -DBATCH=2 sp_driver.cpp` | 77 | No errors |
| A11 | `-DCAP=4 -DROUNDS=4 -DBATCH=2 sp_driver.cpp` | 310 | No errors |
| A12 | `-DCAP=2 -DROUNDS=4 -DBATCH=2 sp_driver.cpp` | 136 | No errors |

### 2.2 自旋加强驱动

| 用例 | 命令行 | 执行数 | 结果 |
| --- | --- | --- | --- |
| S01 | `-DCAP=2 -DROUNDS=2 -DBATCH=1 sp_spin.cpp` | 7,140 | No errors |
| S02 | `-DCAP=4 -DROUNDS=2 -DBATCH=1 sp_spin.cpp` | 50,116 | No errors |

### 2.3 六条不变量的专用场景

| 不变量 | 用例 | 命令行 | 执行数 | 结果 |
| --- | --- | --- | --- | --- |
| 1 未 flush 不可见 | I1a / I1b | `-DCAP=2 -DROUNDS=2` / `-DCAP=4 -DROUNDS=3 sc_inv1_noflush.cpp` | 5 / 7 | No errors |
| 2 窗口快照 | I2a / I2b | `-DCAP=2 -DROUNDS=2` / `-DCAP=4 -DROUNDS=3 sc_inv2_snapshot.cpp` | 35 / 56 | No errors |
| 3 无覆盖 | I3a / I3b | `-DCAP=2` / `-DCAP=4 sc_inv3_nooverwrite.cpp` | 1 / 1 | No errors |
| 4 release 后可重用 | I4a / I4b | `-DCAP=2` / `-DCAP=4 sc_inv4_reuse.cpp` | 1 / 1 | No errors |
| 5 无丢失 | I5a / I5b | `-DCAP=2 -DROUNDS=2 -DBATCH=1` / `-DCAP=4 -DROUNDS=4 -DBATCH=1 sc_inv5_noloss.cpp` | 1 / 1 | No errors |
| 6 无竞争 + 配对 | I6a / I6b | `-DCAP=2 -DROUNDS=2 -DBATCH=1` / `-DCAP=4 -DROUNDS=2 -DBATCH=1 sc_inv6_sync.cpp` | 1,140 / 7,140 | No errors |

### 2.4 批量与零拷贝路径

驱动 `sp_bulk_driver.cpp` 让生产者交替执行 `write+flush` / `reserve+commit+flush`，
消费者交替执行 `prefetch+read+release` / `peek+advance+release`。

| CAP | ROUNDS | BATCH | 执行数 | 结果 |
| --- | --- | --- | --- | --- |
| 2 | 2 | 1 | 310 | No errors |
| 2 | 2 | 2 | 136 | No errors |
| 2 | 3 | 2 | 977 | No errors |
| 4 | 2 | 1 | 109 | No errors |
| 4 | 2 | 3 | 310 | No errors |
| 4 | 3 | 2 | 5,555 | No errors |

合计 **7,397 个执行**，无断言失败、无数据竞争。模型用 `(cursor + i) & mask` 表达批量索引，
与实现的「两段拷贝」等价；零拷贝路径同时验证「返回区间不跨缓冲区末尾」与「commit/advance
只推进游标、不发布不释放」。

复现：

```sh
genmc --v2 -- -DCAP=4 -DROUNDS=3 -DBATCH=2 sp_bulk_driver.cpp
```

### 2.5 阴性对照：注入缺陷必须被检出

| 变体 | 破坏点 | 检出 |
| --- | --- | --- |
| B1 / B6 | `flush()` 改 `relaxed` | `Non-atomic race` |
| B2 | `flush()` 整个删掉 | `Assertion violation` |
| B3 | `prefetch()` 改 `relaxed` | `Non-atomic race` |
| B4 / B5 | `refill()` 改 `relaxed` | `Non-atomic race` |
| B7 | `reserve`/`peek` 不按缓冲区末尾截断（`SPATE_BUG_NO_TRUNCATE`） | `Non-atomic race` |

典型签名（B1/B3/B6）：

```text
Error: Non-atomic race!
    (1, 13): Wna (buf_E[0], 1)   <- 生产者写槽 0
    (2, 26): Rna (buf_E[0], 1)   <- 消费者读槽 0（两者之间没有 happens-before 边）
```

B4/B5 是**跨轮槽位重用**的竞争：消费者尚未 release（`head_` 未前进），生产者用 relaxed 读
`head_` 后直接重写槽 0。注意 `CAP=2 ROUNDS=2` 下该缺陷不暴露，必须让 `pcursor_` 跨过 `cap`
（`ROUNDS >= 4`）才会触发。

## 3. 六条不变量的结论

**1 未 flush 不可见**：`tail_` 只在 `flush()` 中前进，`cwindow_` 只能取 `tail_` 的快照，
因此 `ccursor_ < cwindow_` 蕴含该元素已被 flush。I1a/I1b 中消费者所有 `prefetch()` 返回 0、
`pop()` 返回 false，`tail_` 终结为 0。

**2 窗口快照**：`cwindow_` 是值拷贝，`pop()` 只与 `ccursor_` 比较，不重读 `tail_`。
I2a/I2b 覆盖「prefetch 之后生产者再 flush，消费者继续 pop」的交错。

**3 无覆盖**：记 `p = pcursor_`、`h = head_`、`c = ccursor_`、`t = tail_`。
`t <= p`；`h <= c <= t`；`push()` 的前置条件给出 `p - h < cap`，于是 `p - c < cap`。
写位置 `p` 永远不落在已发布未读区间 `[c, t)` 内，因此不可能覆盖。I3a/I3b 验证「写满 + flush
+ 只 pop 不 release」后生产者再 push 必失败；A01–A12 的 `v == last_value_ + 1` 断言覆盖并发侧。

**4 release 后可重用**：I4a/I4b 三阶段顺序执行（写满 → 读满并 release → 必须能再写满），
第三阶段读回 `cap+1 .. 2*cap`；若 `release()` 不更新 `head_`，第三阶段第一次 push 就会失败。

**5 无丢失**：I5a/I5b 每批 write+flush 后立刻 prefetch，累计可见数精确等于累计 flush 数；
S01/S02 在 7,140 / 50,116 个执行里 `last_value_ == popped_` 全部成立。

**6 无数据竞争 + 配对**：所有正确性用例输出 `No errors were detected`，没有 `Data race` /
`Non-atomic race`；把任一 release/acquire 改成 relaxed（B1–B6）立刻报竞争，说明配对是必需的。

## 4. 建模限制

### 4.1 活性属性只能用安全性形式表达

GenMC 不假设调度公平性，「最终一定能 prefetch 到」无法直接证明。替代方式：顺序化断言
（I5a/I5b：flush 之后立刻 prefetch 必须看到全部）、自旋驱动（S01/S02：消费者读完
`ROUNDS*BATCH` 个后退出）。`--check-liveness` 要求程序在公平调度下终止，与本模型的自旋上限
写法不兼容，本报告未使用。

### 4.2 状态空间爆炸，大参数只能靠有界驱动

| 配置（自旋） | 估计执行数 | 是否完成 |
| --- | --- | --- |
| `CAP=2 ROUNDS=2` | 571 | 完成（7,140） |
| `CAP=4 ROUNDS=2` | 639 | 完成（50,116） |
| `CAP=2 ROUNDS=3` | 2.64e9 | 未完成（120s 超时） |
| `CAP=4 ROUNDS=3 DBATCH=2` | 9.4e17 | 未完成 |

因此「大参数」用有界非自旋的 `sp_driver.cpp` 覆盖（`CAP=4 ROUNDS=4` 仍只需 310 个执行），
「深交错」用自旋驱动的小参数覆盖，两者互补。

### 4.3 `write()` 快路径的纸面论证

`write()` 的 `if (n <= plimit_ - pcursor_)` 依赖 `plimit_ >= pcursor_`：`refill()` 设
`plimit_ = head + cap`，而调用它的前提是 `pcursor_ - head < cap`，故 `pcursor_ < plimit_`；
非 refill 路径只在 `pcursor_ != plimit_` 时进入。要机器验证可把 `write()` 建模为「循环 N 次
`push()`」，二者语义等价。

## 5. 复现

```powershell
# 1. 拷贝模型/驱动/场景到容器
docker cp "formal/genmc/." genmc:/root/work/spate/
# 2. 跑完整验证集（约 70 秒，主要耗时在 S02 自旋）
docker exec genmc sh -c "sh /root/work/spate/run_all.sh"
# 3. 汇总每个用例的结果
docker exec genmc sh -c "cd /root/work/spate && awk -f parse.awk logs/all.log"
```

## 6. 文件清单

| 文件 | 作用 |
| --- | --- |
| `spate_model.hpp` | 三游标协议模型 + 4 个缺陷注入开关 + 规格断言 |
| `spate_bulk_model.hpp` | 批量 / 零拷贝路径模型（回绕索引与截断约束） |
| `sp_driver.cpp` | 有界非自旋主驱动（CAP / ROUNDS / BATCH 参数化） |
| `sp_spin.cpp` | 自旋加强驱动（有限自旋上限） |
| `sp_bulk_driver.cpp` | 批量 / 零拷贝路径驱动 |
| `sc_inv1_noflush.cpp` … `sc_inv6_sync.cpp` | 六条不变量的专用场景 |
| `run_all.sh` | 一次性跑完主协议 / 自旋 / 不变量 / 阴性对照 32 个用例（批量路径见 2.4） |
| `parse.awk` | 从原始日志汇总结果表 |
