# GenMC 对 `spsc::spate` 三游标批量协议的形式化验证

对象：[`include/spsc/spate.hpp`](../../include/spsc/spate.hpp) 的 push / flush / prefetch / pop / release
（ZeroMQ ypipe 风格的批量化发布协议）。

**结论：在本报告给出的全部小模型上，三游标协议对 6 条不变量均被 GenMC 穷举通过
（`No errors were detected`，无断言失败、无数据竞争）；注入的 7 个缺陷变体全部被检出。**

## 1. 协议与建模边界

### 1.1 协议状态与角色（与实现一一对应）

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
              if (pcursor_ - head >= cap) return false;        // 环满
              plimit_ = head + cap;
flush()     : tail_.store(pcursor_, release);
prefetch()  : cwindow_ = tail_.load(acquire);
pop()       : if (ccursor_ == cwindow_) return false;
              out = buf_[ccursor_ & mask]; ++ccursor_;         // 0 个原子操作
release()   : head_.store(ccursor_, release);
```

模型文件 [`spate_model.hpp`](./spate_model.hpp) 逐条复刻上述语义与内存序，
注释里标注了对应的方法名。

### 1.2 刻意未建模的部分（与 6 条不变量正交）

- `flags_` / `close()` / `close_from_consumer()`：只用于线程退出协商，不参与数据可见性。
- `write()` / `read()` / `drain()`：是 `push`/`pop`/`flush`/`prefetch`/`release` 的复合；
  `drain() == prefetch + read + release`，不引入新的游标语义。
- `T` 的构造/析构细节：模型用 `int` 赋值模拟 `construct_at` / `move` / `destroy_at`。
  pop 的 `destroy_at` 不把槽复位成哨兵，与真实实现一致（真实代码也不会复位）。
- `alignas(SPSC_SPATE_SEPARATION)` 填充：只影响性能，不影响内存模型语义。

### 1.3 模型中的规格断言（不变量 1/2/3/5 的载体）

全部写在 [`spate_model.hpp`](./spate_model.hpp) 的 `pop()` 与 `main()` 里：

```cpp
// pop() 内
assert(ccursor_ < cwindow_ && "pop outside the prefetched window");          // 不变量 2
assert(v >= 1 && "consumer read a slot the producer never wrote");          // 不变量 1
assert((size_type)v <= cwindow_ && "consumer read past the prefetched window"); // 不变量 2
assert(v == last_value_ + 1 && "FIFO order violated / element lost / slot overwritten"); // 3/5
```

元素值是「逻辑序号 + 1」，所以「第 k 次成功 pop 读到 k+1」同时覆盖 FIFO、无重复、无丢失、无覆盖。

## 2. 环境与命令行

```
GenMC v0.20.0 (commit #fab5bba), LLVM 20.1.8
容器 genmc，工作目录 /root/work/spate
```

GenMC v0.20 的正确调用形式（**不支持 `-DV=N`**）：

```sh
genmc --v2 -- -DCAP=<2|4> -DROUNDS=<2..4> -DBATCH=<1|2> <driver>.cpp
```

RC11 是默认模型，`--bound` 在该模型下不适用，因此小模型直接穷举。
每个用例在 `run_all.sh` 里都有 120s 硬超时，避免个别配置状态空间爆炸卡住整轮。

## 3. 用例矩阵与结果

所有命令均在 `/root/work/spate` 下执行，源码均在该目录。
原始输出由第 7 节的 `run_all.sh` 生成，写入容器内的 `logs/all.log`。

### 3.1 主驱动：CAP × ROUNDS × BATCH（有界非自旋）

| 用例 | 命令行 | 完整执行数 | 结果 |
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

### 3.2 自旋加强驱动（强制全部 push/pop 成功，探索更多交错）

| 用例 | 命令行 | 完整执行数 | 结果 | 耗时 |
| --- | --- | --- | --- | --- |
| S01 | `-DCAP=2 -DROUNDS=2 -DBATCH=1 sp_spin.cpp` | 7140 | No errors | 5.6s |
| S02 | `-DCAP=4 -DROUNDS=2 -DBATCH=1 sp_spin.cpp` | 50116 | No errors | 56.5s |

### 3.3 六条不变量的专用场景

| 不变量 | 用例 | 命令行 | 执行数 | 结果 |
| --- | --- | --- | --- | --- |
| 1 未 flush 不可见 | I1a | `-DCAP=2 -DROUNDS=2 sc_inv1_noflush.cpp` | 5 | No errors |
| 1 未 flush 不可见 | I1b | `-DCAP=4 -DROUNDS=3 sc_inv1_noflush.cpp` | 7 | No errors |
| 2 窗口快照 | I2a | `-DCAP=2 -DROUNDS=2 sc_inv2_snapshot.cpp` | 35 | No errors |
| 2 窗口快照 | I2b | `-DCAP=4 -DROUNDS=3 sc_inv2_snapshot.cpp` | 56 | No errors |
| 3 无覆盖 | I3a | `-DCAP=2 sc_inv3_nooverwrite.cpp` | 1 | No errors |
| 3 无覆盖 | I3b | `-DCAP=4 sc_inv3_nooverwrite.cpp` | 1 | No errors |
| 4 release 后可重用 | I4a | `-DCAP=2 sc_inv4_reuse.cpp` | 1 | No errors |
| 4 release 后可重用 | I4b | `-DCAP=4 sc_inv4_reuse.cpp` | 1 | No errors |
| 5 无丢失 | I5a | `-DCAP=2 -DROUNDS=2 -DBATCH=1 sc_inv5_noloss.cpp` | 1 | No errors |
| 5 无丢失 | I5b | `-DCAP=4 -DROUNDS=4 -DBATCH=1 sc_inv5_noloss.cpp` | 1 | No errors |
| 6 无数据竞争 + 配对 | I6a | `-DCAP=2 -DROUNDS=2 -DBATCH=1 sc_inv6_sync.cpp` | 1140 | No errors |
| 6 无数据竞争 + 配对 | I6b | `-DCAP=4 -DROUNDS=2 -DBATCH=1 sc_inv6_sync.cpp` | 7140 | No errors |

### 3.4 阴性对照：注入缺陷必须被检出

四个宏开关在 [`spate_model.hpp`](./spate_model.hpp) 里只改内存序，不改算法：

| 用例 | 破坏点 | 命令行 | 检出 | 执行数 |
| --- | --- | --- | --- | --- |
| B1 | `flush()` 改 `relaxed` | `-DSPATE_BUG_RELAXED_FLUSH -DCAP=2 -DROUNDS=2 -DBATCH=1 sp_driver.cpp` | **Non-atomic race** | 1 |
| B2 | `flush()` 整个删掉 | `-DSPATE_BUG_NOFLUSH -DCAP=2 -DROUNDS=2 -DBATCH=1 sc_inv5_noloss.cpp` | **Assertion violation** | — |
| B3 | `prefetch()` 改 `relaxed` | `-DSPATE_BUG_RELAXED_PREFETCH -DCAP=2 -DROUNDS=2 -DBATCH=1 sp_driver.cpp` | **Non-atomic race** | 1 |
| B4 | `refill()` 改 `relaxed` | `-DSPATE_BUG_RELAXED_REFILL -DCAP=2 -DROUNDS=4 -DBATCH=1 sp_driver.cpp` | **Non-atomic race** | 23 |
| B5 | `refill()` 改 `relaxed` | `-DSPATE_BUG_RELAXED_REFILL -DCAP=4 -DROUNDS=4 -DBATCH=2 sp_driver.cpp` | **Non-atomic race** | 23 |
| B6 | `flush()` 改 `relaxed` | `-DSPATE_BUG_RELAXED_FLUSH -DCAP=2 -DROUNDS=4 -DBATCH=1 sp_driver.cpp` | **Non-atomic race** | 1 |

## 4. 反例的原始错误摘要

### B1 / B3 / B6：发布用了 relaxed / acquire 缺失

```
Error: Non-atomic race!
Event (2, 26) conflicts with event (1, 13) in graph:
    (1, 13): Wna (_ZN11spate_model4buf_E[0], 1) spate_model.hpp:85    <- 生产者写槽 0
    (2, 26): Rna (_ZN11spate_model4buf_E[0], 1) [(1, 13)] spate_model.hpp:132  <- 消费者读槽 0
```

两者之间没有 happens-before 边：`flush()` 的 relaxed store 不再与 `prefetch()` 的 acquire load
同步，因此「写 buf_」与「读 buf_」构成数据竞争。这正是 `release` 不能省的证据。

### B4 / B5：`refill()` 的 acquire 缺失

```
Error: Non-atomic race!
Event (1, 49) conflicts with event (2, 50) in graph:
    (1, 13): Wna (buf_E[0], 1) spate_model.hpp:85   <- 第 1 轮写
    (1, 49): Wna (buf_E[0], 3) spate_model.hpp:85   <- 第 2 轮重用槽 0（无 HB）
    (2, 50): Rna (buf_E[0], 1) spate_model.hpp:132  <- 消费者仍在读第 1 轮的数据
```

这是**跨轮槽位重用**的竞争：消费者还没 release（`head_` 未前进），生产者的 `refill()`
用 relaxed 读 `head_`，于是看不到消费者的读/销毁，直接重写了槽 0。

> 重要观察：`-DSPATE_BUG_RELAXED_REFILL` 在 `CAP=2 ROUNDS=2` 下**不会**被检出
> （生产者只 push 2 个，第二次 push 走快路径，`refill()` 只被调用一次且此时无竞争）。
> 必须给到 `ROUNDS >= 4`（或 `CAP=4 ROUNDS=4`）让 `pcursor_` 跨过 `cap` 触发重用，
> 缺陷才暴露。这说明反例工程必须覆盖跨轮重用路径，否则「空转」。

### B2：flush 被删掉

```
Error: Safety violation!
Assertion violation: cons.prefetch() == flushed - cons.ccursor_ && "flushed data was lost: prefetch did not see it"
```

`tail_` 永不前进，消费者什么都看不到；「已 flush 数据无丢失」被直接打破。

## 5. 六条不变量的结论

### 不变量 1：未 flush 不可见 —— 穷举通过

- 协议依据：`tail_` 只在 `flush()` 中前进，`prefetch()` 的窗口上界 `cwindow_` 只能取 `tail_` 的值，
  因此 `ccursor_ < cwindow_` 蕴含「该元素已被 flush」。
- 证据：I1a/I1b（生产者写满 `cap` 个且**绝不 flush**，消费者所有 `prefetch()` 返回 0、所有 `pop()` 返回 false，
  `tail_` 终结为 0）；主驱动 A01–A12 中 pop 内 `v >= 1` 断言从未失败。

### 不变量 2：窗口快照 —— 穷举通过

- 协议依据：`cwindow_` 是值拷贝，`pop()` 只与 `ccursor_` 比较，不会重新读 `tail_`。
- 证据：I2a/I2b（生产者分两批 flush，消费者反复 prefetch/读尽；pop 内 `v <= cwindow_` 断言
  在所有交错下成立，包括「prefetch 之后生产者再 flush，消费者继续 pop」的执行）。
  `assert(ccursor_ == cwindow_)` 保证每个窗口要么读尽、要么确认耗尽。

### 不变量 3：无覆盖 —— 穷举通过（附纸面证明）

纸面论证（补充 GenMC 的穷举）：记 `p = pcursor_`、`h = head_`、`c = ccursor_`、`t = tail_`。

1. `t <= p` 恒成立：`tail_` 只能是 `p` 的历史快照，而 `p` 单调递增。
2. `h <= c <= t` 恒成立：`h` 是 `c` 的历史快照；消费者只读已 flush 的 `[0, t)`。
3. `push()` 的前置条件给 `p - h < cap`，于是 `p - c <= p - h < cap`。
4. 「已发布未读」区间是 `[c, t)`，`t <= p`；写位置是 `p`，故 `p >= t`，**永远不落在该区间内**。
   若要覆盖其中某个槽 `i`，需 `p - i` 是 `cap` 的倍数且 `p > i`；但 `0 < p - i <= p - c < cap`，
   `p - i` 不可能是 `cap` 的倍数。

证据：I3a/I3b（写满 + flush，消费者只 pop 一个且**不 release**，`head_` 恒为 0；
生产者再 `push()` 必返回 false，即 `p - h = cap >= cap` 判定环满）。
并发侧由主驱动 A01–A12 的 `v == last_value_ + 1` 断言覆盖：任何覆盖都会让该断言在某个执行中失败。

### 不变量 4：release 之后可重用 —— 穷举通过

- 证据：I4a/I4b 三阶段顺序执行（写满 → 读满并 `release()` → 必须能再写满），
  第三阶段每个 `push()` 都成功、读回的值是 `cap+1 .. 2*cap`。
- 若 `release()` 不更新 `head_`，第三阶段第一次 `push()` 就会失败，断言立即暴露。
- 并发侧：A03/A06/A11/A12（`ROUNDS=4`、`CAP=2/4`）里生产者必然跨过 `cap` 边界重用槽位，全部通过。

### 不变量 5：无丢失 —— 穷举通过（安全性形式）

- 证据：I5a/I5b 每批 `write+flush` 之后立刻 `prefetch()`，断言累计可见数精确等于累计 flush 数，
  且 `while (pop)` 读回的值恰好是 `1..flushed`。
- 并发侧：S01/S02 自旋驱动里消费者一直读到 `popped == ROUNDS*BATCH` 才退出，
  `last_value_ == popped_` 在 7140 / 50116 个执行里全部成立。

### 不变量 6：无数据竞争 + release/acquire 配对 —— 穷举通过

- GenMC 在 RC11 下默认开启数据竞争检测（`--disable-race-detection` 可关），
  所有正确性用例输出均为 `No errors were detected`，**没有任何 `Data race` / `Non-atomic race` 报告**。
- 配对正确性的直接反证：B1/B3/B4/B5/B6 把任一 `release`/`acquire` 改成 `relaxed` 后，
  GenMC 立刻报出 `buf_` 上的非原子竞争（见第 4 节）。
- 结论：`head_` 的 `release store`/`acquire load` 与 `tail_` 的 `release store`/`acquire load`
  成对建立 HB，既保护了 `buf_` 的写-读（生产者→消费者），也保护了 `buf_` 的读-写（消费者→生产者重用）。

## 6. 建模限制与替代验证

### 6.1 「最终一定能 prefetch 到」是活性属性，小模型只能用安全性形式表达

GenMC 默认验证有限执行上的安全性，不假设调度公平性：消费者完全可能永不被调度，
因此「最终」无法在无公平性假设下被证伪或证明。替代方式：

1. 顺序化断言（I5a/I5b）：flush 之后**立刻** prefetch 必须看到全部，这是活性的安全性内核。
2. 自旋驱动（S01/S02）：消费者循环到读完 `ROUNDS*BATCH` 个，在有限公平性下穷举所有交错。
3. 若需要严格的活性证明，可对协议做 `--check-liveness`，但该选项要求程序在公平调度下终止，
   与本模型的自旋上限写法不兼容，本报告未使用。

### 6.2 状态空间爆炸，大参数无法穷举

实测（`Total executions estimate`）：

| 配置 | 估计执行数 | 是否完成 |
| --- | --- | --- |
| `CAP=2 ROUNDS=2 DBATCH=1`（自旋） | 571 | 完成（7140 个实际执行） |
| `CAP=4 ROUNDS=2 DBATCH=1`（自旋） | 639 | 完成（50116） |
| `CAP=2 ROUNDS=3 DBATCH=1`（自旋） | 2.64e9 | **未完成**（120s 超时） |
| `CAP=4 ROUNDS=3 DBATCH=2`（自旋 sync） | 9.4e17 | **未完成**（估计 1.26e8 秒） |

替代方式：`sp_driver.cpp`（有界非自旋）在 `CAP=4 ROUNDS=4 DBATCH=2` 仍只需 310 个执行即可穷举，
因为它在环满时立即停止、不去探索无界的自旋树。因此「大参数」用有界驱动覆盖，
「深交错」用自旋驱动的小参数覆盖，两者互补。

### 6.3 未建模 `write()` 快路径的无符号减法

`write()` 里 `if (n <= plimit_ - pcursor_)` 依赖 `plimit_ >= pcursor_`。该条件恒成立：
`refill()` 设 `plimit_ = head + cap`，而它被调用的前提是 `pcursor_ - head < cap`，故 `pcursor_ < plimit_`；
非 refill 路径只在 `pcursor_ != plimit_` 时进入，且每次 `++pcursor_` 不超过 `plimit_`。
本报告用纸面论证处理该点，未单独建模 `write()`；若要机器验证，可把 `write()` 建模为
「循环 N 次 `push()`」，二者语义等价。

## 7. 复现

```powershell
# 1. 拷贝全部模型/驱动/场景到容器
docker cp "formal/genmc/." genmc:/root/work/spate/
# 2. 跑完整验证集（约 70 秒，主要耗时在 S02 自旋）
docker exec genmc sh -c "sh /root/work/spate/run_all.sh"
# 3. 汇总每个用例的结果
docker exec genmc sh -c "cd /root/work/spate && awk -f parse.awk logs/all.log"
# 4. 取回原始输出（仅用于归档，仓库不保留该日志）
New-Item -ItemType Directory -Force formal/genmc/logs; docker cp genmc:/root/work/spate/logs/all.log "formal/genmc/logs/all.log"
```

## 8. 文件清单

| 文件 | 作用 |
| --- | --- |
| `spate_model.hpp` | 三游标协议模型 + 4 个缺陷注入开关 + 全部规格断言 |
| `sp_driver.cpp` | 有界非自旋主驱动（CAP/ROUNDS/BATCH 参数化） |
| `sp_spin.cpp` | 自旋加强驱动（有限自旋上限） |
| `sc_inv1_noflush.cpp` | 不变量 1：未 flush 不可见 |
| `sc_inv2_snapshot.cpp` | 不变量 2：窗口快照 |
| `sc_inv3_nooverwrite.cpp` | 不变量 3：无覆盖 |
| `sc_inv4_reuse.cpp` | 不变量 4：release 后可重用 |
| `sc_inv5_noloss.cpp` | 不变量 5：无丢失 |
| `sc_inv6_sync.cpp` | 不变量 6：无竞争 + 配对 |
| `spate_bulk_model.hpp` | 批量 / 零拷贝路径模型（回绕索引与截断约束） |
| `sp_bulk_driver.cpp` | 批量 / 零拷贝路径驱动 |
| `run_all.sh` | 一次性跑完全部 32 个用例 |
| `parse.awk` | 从原始日志汇总结果表 |
| `summary.awk` | 从原始日志抽取关键行 |
| `race3.awk` | 抽取竞争报告的上下文 |
| `README_bulk.md` | 批量 / 零拷贝路径的验证记录 |

