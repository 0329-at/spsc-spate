# GenMC 验证记录

## 受验证的协议

[`sp_auto_batch.cpp`](./sp_auto_batch.cpp) 对当前 [`spate`](../../include/spsc/spate.hpp) 的 ypipe 式显式边界建模：

| 角色 | 本地阶段 | 边界 |
| --- | --- | --- |
| 生产者 | `write(requested)` 只推进本地游标 | `flush()` 一次 release store 发布 |
| 消费者 | `prefetch()` acquire 开窗，`read(requested)` 只读窗口 | `release()` 一次 release store 归还 |

收尾是 `close()` = `flush()` + 置关闭位；`finished()` 先 acquire 观察关闭，再用 relaxed 读最终发布位置。

两个线程分别执行有界次数的批量写和读；断言覆盖：

- 发布前不可见：消费者只能读 `prefetch()` 打开的那个窗口。
- 归还前不复用：生产者只能使用 `release()` 之后的空间。
- 消费者读到的每个值都是严格递增的序号，不重不漏。
- 每个槽位有生命周期（空闲 / 已写入待消费 / 已消费待归还）：写前必须空闲、读前必须已写入、`release` 只归还已消费的槽。覆盖未归还的槽或读取未发布的槽都会立即断言。
- 任何并发阶段 `finished() == true` 都必须恰好读完最终发布的所有元素（`spate_premature_done`）。

若观察次数先用完，主线程在两端退出后补读，检查没有丢失或重复，且最终两条共享水位一致。

## 运行

在本目录启用断言运行（需要 GenMC v0.20.0）：

```sh
genmc --v2 -- -std=c++23 -DSPATE_GENMC -DCAP=2 sp_auto_batch.cpp
genmc --v2 -- -std=c++23 -DSPATE_GENMC -DCAP=4 sp_auto_batch.cpp
# 逻辑游标回绕：把水位初始化到 SIZE_MAX - 1
genmc --v2 -- -std=c++23 -DSPATE_GENMC -DCAP=2 -DSPATE_WRAP_CURSOR sp_auto_batch.cpp
# 边界幂等：重复 flush / prefetch / release
genmc --v2 -- -std=c++23 -DSPATE_GENMC -DCAP=2 -DSPATE_REPEAT_BOUNDARIES sp_auto_batch.cpp
# 更大容量：部分写入更频繁，用更少的消费轮次控制状态空间
genmc --v2 -- -std=c++23 -DSPATE_GENMC -DCAP=8 -DROUNDS=4 sp_auto_batch.cpp
# 阴性对照：把 finished 的两次读取倒序，应触发过早结束断言
genmc --v2 -- -std=c++23 -DSPATE_GENMC -DCAP=2 -DSPATE_BROKEN_DONE_ORDER sp_auto_batch.cpp
# 阳性：多轮生产让生产者写回已归还的槽位
genmc --v2 -- -std=c++23 -DSPATE_GENMC -DCAP=2 -DPRODUCE_ROUNDS=3 sp_auto_batch.cpp
# 阴性对照：release 不真正归还槽位，复用时应触发覆盖断言
genmc --v2 -- -std=c++23 -DSPATE_GENMC -DCAP=2 -DPRODUCE_ROUNDS=3 -DSPATE_BROKEN_NO_RECLAIM sp_auto_batch.cpp
```

也可不设 `SPATE_GENMC`，用标准 C++23 线程做冒烟检查：

```sh
g++ -std=c++23 -pthread -DCAP=2 sp_auto_batch.cpp -o sp_auto_batch && ./sp_auto_batch
```

## 边界

模型用整数代表载荷，不覆盖：

- `T` 的构造/析构与对象生命周期；
- `wait_write` / `wait_read` 的退避等待（它们复用 `flush` / `prefetch` 与 `release`）；
- 字节拷贝路径与真实缓存行布局。

有界探索不证明调度公平性或无条件活性。

## 自动化

[`.github/workflows/genmc.yml`](../../.github/workflows/genmc.yml) 在 Ubuntu 24.04 上从官方源码固定提交构建 GenMC v0.20.0，运行 [`check_auto_batch.sh`](./check_auto_batch.sh)：正常与回绕变体必须报告 `No errors were detected` 且执行数非零，阴性对照必须由 `spate_premature_done` 断言报出。

## 历史记录

本目录还保留旧版显式发布协议（`sp_driver.cpp`、`sc_inv*.cpp`、`spate_model.hpp`、`run_all.sh`）的模型与执行统计，仅用于复现旧结论，不适用于当前接口。
