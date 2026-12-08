# 跨平台基准：Windows 原生 vs Linux 容器

> **口径**：下面 §1–§4 的表格是 2026-11 的历史快照（当时还是"编译期容量 + 独立的堆分配版本"两套 API）。
> 2026-12 的重构把类型统一成 `spsc_ring<T, Allocator>`、基线降到 C++23，当前 Windows 实测见 §5，
> 重构说明见 `DESIGN.md` §34 与 §25.6（所有权拆分）。现在的环只拥有存储，读写方法只在 `split()`
> 交出的 `producer` / `consumer` 句柄上。历史表保留是为了看"跨平台/跨实现的相对关系"，不是当前数字。

同一份代码、同一台机器（i7-4700MQ，4 核 8 线程，2.4 GHz），两套环境各跑一遍：

| 环境 | 编译器 | 说明 |
|---|---|---|
| Windows 11 原生 | MinGW GCC 16.2.0，`-std=c++23 -O3 -march=native` | `xmake run frb_bench` |
| Linux 容器 `my-ubuntu24` | GCC 14.2.0，`-std=c++23 -O3 -march=native` | Docker Desktop（WSL2 后端），`nproc=8`，`cpu.max=max`（不限核） |

两边的基准代码完全一致（`scenarios_bench.cpp` 已加 POSIX 绑核；`spsc_ring_bench.cpp` 本来就有）。
每格取 **2 次运行的中位值**，`--benchmark_min_time=0.25s`，绑核 0 / 2，2^20 次/轮。

> 口径提醒：Linux 侧运行在 Docker Desktop 的虚拟机里，CPU 与宿主 Windows 共享，
> 数字含虚拟机调度噪声；它证明的是"代码在 Linux + futex 上同样工作"，不是"Linux 比 Windows 快多少"。

## 1. 吞吐（Mops/s，单条消息 8 字节，容量 1024）

| 实现 | Linux 容器 | Windows 原生 |
|---|---|---|
| `std::mutex` + `deque` | 5.5 | 12.9 |
| **本设计 单条** | **218** | **178** |
| **本设计 批量 32** | **617** | **357** |
| 本设计 零拷贝（`write`/`commit` + `read`/`pop_front`） | 78 | 72 |
| rigtorp/SPSCQueue master（runtime 容量） | 118 | 159 |
| moodycamel ReaderWriterQueue | 36 | 142 |
| folly ProducerConsumerQueue | 64 | 60 |
| LFQueue SPSC | 93 | 77 |
| LFQueue SPSC 批量 32 | 488 | 332 |
| 本设计（对象放堆上） | 198 | 122 |
| 本设计（容量 16K） | 241 | 102 |
| 本设计 `consume` | 102 | 88 |
| 本设计 批量 1 / 4 / 8 | 159 / 110 / 269 | 143 / 93 / 197 |

> 早期版本里还有一列「手写 V5 复刻」（文章最终版的双侧缓存索引实现，与本库同构）。它在 2026-12 被删除：`rigtorp/SPSCQueue` master 就是那一档的原始实现，留着只是重复。

读法：批量的收益在两个平台上都成立（3× 左右），Linux 上绝对值更高（`-march=native` 生成的
`vmovdqu` 批拷贝更充分 + 更少的调度抖动）。`moodycamel` 在两平台差异极大（36 vs 142），
说明那类"分块 + 自旋"的实现对调度粒度敏感 —— 这也是为什么本设计坚持"一次操作一个名字、
批量走 span"，把重试策略留给调用方。

## 2. 时延（ns，单条在途 ping-pong，每轮 2 万样本）

| 实现 | Linux p50 | Linux p99 | Windows p50 | Windows p99 |
|---|---|---|---|---|
| `std::mutex` | 1091 | 4378 | 1343 | 18 065 |
| **本设计 单条** | **67** | **152** | **79** | **122** |
| rigtorp master | 71 | 45 | 103 | 122 |
| moodycamel | 171 | 234 | 118 | 155 |
| folly PCQ | 143 | 163 | 99 | 197 |
| LFQueue SPSC | 149 | 179 | 124 | 178 |

## 3. 真实场景

| 场景 | Linux 容器 | Windows 原生 |
|---|---|---|
| 行情推送 32B × 64 条一簇 | 106 – 148 M ticks/s（3.4 – 4.7 GB/s） | 96 – 187 M ticks/s（3.1 – 4.9 GB/s），4 轮差异大 |
| 日志事件 96B（消费者读完整条） | 16 – 23 M events/s | 21 – 27 M events/s |
| 任务移交 16B + 轻量哈希 | 128 – 180 M tasks/s | 100 – 425 M tasks/s |
| 反压（消费者 ~150 ns/条） | 161 – 170 ns/条 | 157 – 162 ns/条 |

## 4. 空闲 → 唤醒：把"内核唤醒成本"单独量出来

这是我这一轮最重要的发现：**先前的"突发时延"在 Windows 上根本没测到空闲**。
MinGW 的 `std::this_thread::sleep_for(200µs)` 会退化成 `Sleep(0)`（定时器粒度 1ms），
生产者实际上没有停下来，所以消费者从未睡下去，量到的只是背靠背的入队/出队。
改成忙等 200µs（`idle_wait()`）之后，两边才可比：

| 基准 | Linux 容器 p50 | Linux p99 | Windows p50 | Windows p99 |
|---|---|---|---|---|
| `scenario/4` 消费者 `wait_pop`（真睡） | **23 µs** | 68 µs | **9.8 – 12.8 µs** | 239 µs – 3.2 ms |
| `scenario/6` 消费者纯自旋（不睡） | **300 ns** | 8.8 – 19.7 µs | **400 – 500 ns** | 3 – 172 µs |

结论三条：

1. **自旋基线两个平台都是 300 ns** —— 环本身没有问题，"空闲后第一条消息"并不慢。
2. **把消费者放进内核的代价是 9 – 23 µs**：Windows/MinGW 上 `std::atomic::wait` 是 libstdc++ 的
   mutex+condvar 代理（实测等待期间 0% CPU、单次唤醒约 200 µs，探针见 `tools/probe_wait_backend.cpp`），
   Linux 上是真 futex，但在 Docker Desktop 的虚拟机里
   futex 唤醒要跨虚拟化调度，反而更贵。
3. **p99 都很丑**（几十到几百 µs）：这是这台机器 + 虚拟机 + 后台负载的真实分布，
   不是环形缓冲的缺陷；换裸机 Linux 会显著改善，这也是 `scenario/6` 存在的意义 ——
   它给了"没有内核"时的对照，任何时延异常都能先和它比一比。

## 5. 当前实测（2026-12 重构后，Windows 原生）

MinGW GCC 16.2，`-std=c++23 -O3 -march=native`，1MiB 条/轮，容量 1024，绑核 0/2，
`probe_pingpong` 取 9 轮里的最好值（同进程交替对照 rigtorp）。当前 API 是
`auto [feed, drain] = frb::spsc_ring<T>::split(1024);`——下表 `try_push` / `try_pop` / `write` 都调在句柄上：

| 场景 | 吞吐 |
|---|---|
| 单条 `try_push`/`try_pop`（紧耦合 ping-pong） | ~174 Mops/s（5.7 ns/条） |
| `try_push(span)` / `try_pop(span)` 32 条 | ~350 Mops/s（2.9 ns/条） |
| `write(32)` + `commit` | ~520 Mops/s（1.9 ns/条） |
| 载荷 8B / 16B / 32B / 64B | 166 / 126 / 19.5 / 18.4 Mops/s |
| 对照 `rigtorp::SPSCQueue` 单条 | 同档（约 1.0×，单条噪声 ±15%） |
| 对照 `moodycamel::ReaderWriterQueue` | 180 Mops/s（方差大） |
| 单条时延 p50 / p99 / p99.9 | 63–85 / 96–120 / 144–189 ns |

基准名：`throughput/2_frb_single`、`throughput/3_frb_bulk32`、`throughput/26_frb_write32`；
逐 API 在 `api/1..12`，时延在 `latency/0..6`。已删除：`throughput/13_frb_dyn_*`、
`throughput/27_frb_separate*`、`throughput/28_frb_separate_bulk32`、`latency/7_frb_dyn_single`、
`latency/8_frb_separate`（统一类型后没有这些分支；`26_frb_write32` 即原来的 claim32 档）。

## 6. 复现

```powershell
# Windows
xmake build -a
xmake run frb_bench --benchmark_filter=throughput/ --benchmark_min_time=0.25s
xmake run frb_bench --benchmark_filter=scenario/

# 只跑本篇当前口径的三项
build/windows/x64/release/frb_bench.exe --benchmark_filter='throughput/(2_frb_single|3_frb_bulk32|26_frb_write32)/'

# Linux 容器：一条命令（自动同步源码 → 容器内编译 → 跑）
powershell -ExecutionPolicy Bypass -File tools/run_bench_linux.ps1
powershell -ExecutionPolicy Bypass -File tools/run_bench_linux.ps1 -Filter 'scenario/' -MinTime 1s
```

`tools/run_bench_linux.ps1` 做的事：`docker cp src/`+`third_party/` 到 `/work`，然后
`docker exec my-ubuntu24 bash /work/tools/bench_linux_build.sh <filter> <min_time>`，
后者就是上面的 `g++-14` 编译命令 + 运行。容器需要 `libbenchmark-dev`（`apt install`，1.8.3 可用）。

注意：Google Benchmark 把 CPU 信息打到 stderr，所以用 `powershell -File` 调用时若把
`2>&1` 合流进管道，PowerShell 会把 stderr 行当成错误记录、脚本最后返回 1 —— 那是噪声，不是基准失败
（`docker exec ... ./bench_linux ...; echo rc=$?` 实测为 0）。

## 7. 已知的口径陷阱

1. **Google Benchmark 的 SI 后缀**：大于 1000 的 counter 会打印成 `p50_ns=1.31557k`，
   用 `([\d.]+)` 直接解析会读成 1.3 —— 聚合脚本必须先处理 `k`/`M`。
2. **吞吐是"饱和吞吐"**：生产者和消费者都全速跑，环深度会自然堆到几百；
   它不等于"时延敏感系统里的可用吞吐"。
3. **时延是单条在途**：生产者送一条后等确认，不含排队；和"1 万条积压"的延迟不是一回事。
4. **容器数字含虚拟机噪声**：`nproc=8` 但没有 `cpu.max` 限制，宿主 Windows 同时在跑别的东西。

改动前后最容易踩的坑：数据区句柄必须独占一条缓存行，否则单条吞吐掉到 52 Mops/s（`DESIGN.md` §34.5，
回归测试 `SpscRingStorage.DataHandleSitsOnItsOwnCacheLine`）。
