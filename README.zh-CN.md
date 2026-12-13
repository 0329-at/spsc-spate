[English](README.md) | 简体中文

[![CI](https://github.com/0329-at/spsc-spate/actions/workflows/ci.yml/badge.svg)](https://github.com/0329-at/spsc-spate/actions/workflows/ci.yml)

# spsc::spate

`spsc::spate<T, N>` 是一个 C++23 单头文件的有界 SPSC 队列，面向吞吐量优化。每个实例只允许一个生产者和一个消费者；容量 `N` 在编译期确定，必须是 2 的幂且不小于 2，全部槽位可用，数据通路不分配堆内存。

## 设计：显式批量边界

采用 ypipe 式的三段协议，**写入与发布分离，消费与归还分离**。一批元素只付一次跨核同步。

| 角色 | 本地阶段（无共享写） | 边界（一次 release） |
| --- | --- | --- |
| 生产者 | `write(...)` 推进本地游标 | `flush()` 发布 |
| 消费者 | `prefetch()` 开窗，`read(...)` 推进本地游标 | `release()` 归还 |

`write` 之后不 `flush`，数据对消费者不可见；`read` 之后不 `release`，空间对生产者不可复用。这两个边界就是全部的同步点。收尾用 `close()`（= `flush()` + 置关闭位）和 `finished()`（关闭且已读完）。

## 快速开始

`wait_write` / `wait_read` 把“等待 + 交接”合成一次调用，适合直接上手：

```cpp
#include <spsc/spate.hpp>

#include <array>
#include <cstddef>
#include <thread>

int main() {
    constexpr std::array input{10, 20, 30, 40};
    spsc::spate<int, 8> queue;
    std::array<int, 4> received{};
    std::size_t count = 0;

    std::thread consumer([&] {
        std::array<int, 4> batch{};
        // 读到 0 表示生产者已关闭且队列已读空。
        while (const auto n = queue.wait_read(batch.data(), batch.size())) {
            for (std::size_t i = 0; i < n; ++i) received[count++] = batch[i];
        }
    });

    for (std::size_t sent = 0; sent < input.size();) {
        sent += queue.wait_write(input.data() + sent, input.size() - sent);
    }
    queue.close();
    consumer.join();
    return count == input.size() && received == input ? 0 : 1;
}
```

## 手动控制边界

需要自己决定批大小时，用非阻塞接口把多次写入攒成一次发布：

```cpp
// 生产者：写本地，最后一次 flush 发布
const auto written = queue.write(src, n);
queue.flush();

// 消费者：开窗，读窗口，统一归还
const auto ready = queue.prefetch();
const auto taken = queue.read(dst, ready);
queue.release();
```

`prefetch()` 打开的是一份快照：生产者之后发布的数据必须重新 `prefetch()` 才可见。

## 原位路径

`write` / `read` 是重载，按参数类型分派：传指针走拷贝，传可调用对象走原位，编译期解析，不会歧义。

```cpp
q.write(input.data(), n);                          // 复制已有缓冲区
q.write([](std::size_t i) noexcept { return T{i}; }, n);  // 在槽内直接构造
q.read(buffer.data(), n);                          // 复制出来
q.read([](T& v) noexcept { use(v); }, n);          // 以 T& 原位访问
```

工厂与访问器让**不可复制、不可移动的类型**也能入队。两个回调都必须 `noexcept`，不得重入队列，也不得把引用留到回调之后。

## 阻塞与超时

- `wait_write(src 或 factory, n)`：满环时先 `flush()` 让消费者能推进，再退避等待；写入成功后自动 `flush()`。
- `wait_read(dst 或 visitor, n)`：先 `prefetch()` 再退避等待；读取成功后自动 `release()`。
- 带 `_time` 后缀的版本接受 `std::chrono::milliseconds`，超时返回 `0`；带 `_until` 后缀的版本接受绝对时间点，循环里不会累积计时误差。
- `discard(n)` 跳过窗口内前 `n` 个元素（协议错误后丢弃损坏记录），不复制出去，但仍需 `release()` 才归还空间。
- 无限等待必须端到端收尾：`wait_write` 依赖消费者 `request_stop()`，`wait_read` 依赖生产者 `close()`。速率不确定时优先用 `wait_*_time`。

## 关闭与协作停止

- 生产者写完最后一批后调用 `close()`；此后不得再写。
- 消费者读空且 `finished()` 为真时即可退出。
- 消费者提前退出时调用 `request_stop()`，生产者在批次之间和满环重试前检查 `stop_requested()`。这是协作信号，不清空已提交数据。

见[提前停止示例](examples/early_stop.cpp)。

## 性能

与三个成熟库同机对比，`u64` 批量路径，单位 ns/元素（越低越好）：

| 批次 | spate | LFQueue 批量 | moodycamel | rigtorp |
| ---: | ---: | ---: | ---: | ---: |
| 16 | 5.43 | 4.07 | 8.46 | 22.92 |
| 32 | 3.40 | 2.91 | 11.32 | 23.78 |
| 64 | 1.89 | 1.71 | 10.06 | 22.20 |
| 128 | 1.40 | 1.65 | 11.69 | 21.10 |
| 256 | 1.23 | 1.24 | 7.91 | 20.91 |
| 512 | 1.14 | 1.08 | 10.28 | 20.31 |

测试条件：Windows / MinGW GCC 16.2，`-O3 -DNDEBUG`，容量 4096，生产者和消费者绑定到不同物理核，五轮中位数。LFQueue 的批量接口与本库同量级；moodycamel 与 rigtorp 是逐元素接口，差距来自每元素一次同步，而不是实现质量。

单元素吞吐（用批量接口逐条调用）约 45 ns/元素，明显慢于 rigtorp 的 22 ns：本库每次 `read` 前要 `prefetch`、之后要 `release`，单条就付两次原子。**逐条高频场景不要这样用**，应改用 `wait_*` 或自行攒批。

这些数字只描述一台机器上的特定载荷与拓扑，请在目标环境用实际消息重测。

CI 在 Linux x64 / GCC 上会跑一组 `Bulk/spate` 与 `Bulk/LFQueue_batch` 的对比，并把 Google Benchmark 的 JSON 结果作为 `benchmark-data-linux-x64-gcc` artifact 上传。CI runner 的绝对数字波动较大，适合看趋势与相对关系，不适合当作发布基线；发布数据请在固定拓扑的机器上用同一份基准重跑。

提高吞吐的三个办法：

- **攒批再 `flush()`**：每次 `flush()` 是一次跨核 release 写，n 个元素摊成 1/n。
- **用工厂与访问器避免复制**：大载荷省掉一次 `memcpy`。
- **消费端攒够再 `release()`**：减少一次跨核写，但会缩小生产者可用容量。

## 构建与测试

把 `include/` 加入搜索路径即可；CMake 可用 `add_subdirectory()` 或安装后的 `find_package(spate CONFIG REQUIRED)` 链接 `spate::spate`。

容量是模板参数，可用 `spsc::spate_capacity(n)` 在编译期规整：`spsc::spate<Msg, spsc::spate_capacity(1000)>`。存储完全内联，数据通路不分配内存；容量大时请用 `std::make_unique` 放到堆上。

```sh
xmake run spate_quickstart     # 阻塞式批量传输
xmake run spate_patterns       # 原位构造与处理
xmake run spate_early_stop     # 背压下的协作停止
xmake run spate_gtest          # 41 项正确性测试，需要 GoogleTest
xmake run spate_gbench         # Google Benchmark 套件（Bulk/Elems/Cap/ZC/Rtt/Mismatch/Stability）
```

库本身没有第三方依赖。类型要求与完整语义见 [API 参考](docs/api.md)，版本变更见[变更记录](CHANGELOG.md)，许可证为 [MIT](LICENSE)。

## 验证

正确性覆盖批量传输、对象生命周期、显式边界、关闭时序和并发；另有 [GenMC 有界模型](formal/genmc/README.md) 检查同步抽象，以及一个用自定义安装目录消费 `find_package` 的冒烟工程。

### 平台与编译器

| 平台 | 状态 |
| --- | --- |
| Windows / MinGW GCC 16.2 | 开发与性能数据的来源，本地实测 |
| Linux x64 / GCC、Clang | CI 覆盖 |
| Linux ARM64 / GCC | CI 覆盖 |
| macOS / Clang | CI 覆盖 |
| Windows / MSVC | CI 覆盖 |

库要求 C++23。更低的编译器版本未经验证，请以上面的矩阵为准。