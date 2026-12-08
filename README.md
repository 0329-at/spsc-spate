# spsc — 最小核心的无锁 SPSC 环形缓冲区

单写单读（SPSC）场景下的有界环形队列，C++20 起可用。设计直接对齐 rigtorp/SPSCQueue：
两条单调游标、两侧各自缓存对端索引、槽位就地构造、无锁、无系统调用。

- 头文件只有 `src/frb/spsc_ring.hpp`（约 390 行），无外部依赖。
- 生产者、消费者是两个 **move-only 句柄**；`ring_buffer` 本身**不提供** push/pop，只能 `split()`。
- 容量任意（构造时指定，0 也合法），不要求 2 的幂、不取整。

## 快速上手

```cpp
#include <frb/spsc_ring.hpp>
#include <cstdint>
#include <thread>
#include <utility>

int main() {
    auto [feed, drain] = spsc::ring_buffer<std::uint64_t>::split(1024);

    std::uint64_t sum     = 0;
    std::thread   consumer([drain = std::move(drain), &sum]() mutable {
        std::uint64_t v = 0;
        for (int i = 0; i < 1000; ++i) {
            drain.pop(v);   // 空则自旋（cpu_pause）
            sum += v;
        }
    });

    for (std::uint64_t i = 0; i < 1000; ++i) {
        feed.push(i);       // 满则自旋
    }
    consumer.join();
    return sum == 499500 ? 0 : 1;
}
```

也可以先构造环、再交出去：

```cpp
spsc::ring_buffer<int> ring(64);
auto [feed, drain] = std::move(ring).split();   // ring 变成空壳，capacity() == 0
```

或一步拿到一对句柄（等价于先构造再 `std::move(ring).split()`）：

```cpp
auto [feed, drain] = spsc::ring_buffer<int>::split(64);
```

`split` 只有一个入口：既可以是静态的 `ring_buffer<T>::split(capacity, alloc)`，
也可以是已有环的 `std::move(ring).split()`。没有额外的工厂函数。

## API 一览

| 类型 | 说明 |
| --- | --- |
| `spsc::ring_buffer<T, Allocator = std::allocator<T>>` | 拥有存储的环；move-only；`split()`（实例或静态均只有一个入口） |
| `spsc::producer<T, Allocator>` | 写端句柄：`try_push` / `push` |
| `spsc::consumer<T, Allocator>` | 读端句柄：`try_pop(T&)` / `try_pop<U>()` / `pop` |

公共观测（三种类型都有）：`size_approx()`、`empty()`、`full()`、`capacity()`；环另有 `get_allocator()`。

- `try_push(args...)`：满返回 `false`，否则就地构造并发布。
- `push(args...)`：满则自旋，直到成功。
- `try_pop(T& out)`：空返回 `false`；非空把元素**移动/拷贝赋值**到 `out` 并销毁槽内对象。
- `try_pop<U>()`：返回 `std::optional<U>`，要求 `U` 可由 `T&&` 不抛异常构造。
- `pop(T& out)`：空则自旋。

完整语义（异常、约束、内存序、移动后行为）见 [docs/API.md](docs/API.md)。

## 语义要点

1. **单写单读**：`producer` 只能在一个线程用，`consumer` 只能在一个线程用，两个线程分别持有。
2. **句柄是 move-only**：不能拷贝；把句柄 move 进别的对象后，原对象变成空句柄。
3. **环形对象自己不 push/pop**：`ring_buffer` 只有 `split()/capacity()/get_allocator()`，
   从类型上就避免了“同一个对象两边都能用”的误用。
4. **空句柄是误用**：对已 move 走的句柄调用 `try_push`/`try_pop` 返回 `false`，
   且 `empty()` 与 `full()` 同时为 `true`。Debug 构建下写/读接口会 `assert` 失败，
   Release 下静默 no-op。这属于“不要这么用”，不是正常状态。
5. **`size_approx()` 是近似值**：两侧游标并发推进，返回值只用于观察/背压，不要拿它做正确性判断。
6. **没有阻塞等待**：`push`/`pop` 自旋（`cpu_pause`）。需要超时/事件驱动请在外面套条件变量，
   或用 `atomic::wait` 自己做——本库刻意不内置。
7. **元素在最后一个句柄销毁时被析构**：析构按 `tail..head` 逐个销毁未消费元素；
   销毁时不得有线程还在 push/pop。

## 内存布局

`ring_state` 里每个热点字段独占一条缓存行（`spsc::detail::separation_size`，
默认 x86-64/aarch64/ppc64 = 128、s390x = 256、其它 64，可用 `-DSPSC_FALSE_SHARING_RANGE=N` 覆盖）：

```
[ head_            ]  生产者写、消费者读
[ tail_            ]  消费者写、生产者读
[ 生产者私有行     ]  prod_tail_cache_ / write_phys_
[ 消费者私有行     ]  cons_head_cache_ / read_phys_
[ 分配器 + 槽指针  ]  alloc_ / slots_ / capacity_
```

槽区由分配器单独分配，与游标行不相邻。

## 载荷约束

在类实例化时静态检查：

- `T` 析构不抛异常；
- `T` 至少有“不抛异常的移动构造”或“不抛异常的拷贝构造”之一；
- `T` 至少有“不抛异常的移动赋值”或“不抛异常的拷贝赋值”之一。

## 构建与测试

```bash
g++ -std=c++23 -O2 -Wall -Wextra -I src your.cpp -o your -pthread
```

仓库用 xmake：`xmake build`、`xmake run frb_test`、`xmake run frb_bench`。
`src/test`、`src/bench` 已迁移到当前头文件；`examples/` 仍是旧版 API（`frb::spsc_ring`、`wait_pop`、
`try_claim` 等），需要逐个移植，本 README 与 `docs/API.md` 只描述当前头文件。

## 文档

- [docs/API.md](docs/API.md) — 逐接口参考、异常表、内存序说明。
- [docs/BENCHMARKS.md](docs/BENCHMARKS.md) — 吞吐/时延基准，含环境与复现步骤。
- `docs/archive/` — 旧版设计文档（大环 API、批量、零拷贝、等待、基准、跨语言综述等），
  只作历史参考，与当前头文件**不**一致。
