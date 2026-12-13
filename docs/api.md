# `spsc::spate<T, N>` API 参考

C++23 单头文件。`N` 是不小于 2 的二次幂，全部槽位可用；队列内联存储、不可复制或移动，数据通路不分配内存。

## 类型与线程模型

- `T` 必须是非数组、无 cv 限定的对象类型，析构不抛异常。
- `std::atomic<std::size_t>` 与 `std::atomic<bool>` 必须始终 lock-free。
- 一个生产者线程、一个消费者线程；同一线程可以串行扮演两个角色，但不能并发。
- 对象必须活到两端都停止访问；析构会销毁尚未消费的元素。
- 容量辅助：`spsc::spate_capacity(n)` 是 `constexpr`，把任意请求规整到不小于 2 的二次幂，可直接用于模板参数：`spsc::spate<T, spsc::spate_capacity(1000)>`。
- 两端共享状态之间的间隔由 `SPSC_SEPARATION` 宏决定（默认 128，s390x 为 256）。刻意不用 `std::hardware_destructive_interference_size`：它会随编译器和 `-mcpu` 变化，从而改变对象布局。
- 存储完全内联，**数据通路零分配**。容量很大时对象也很大，请用 `std::make_unique<spsc::spate<T, N>>()` 放到堆上，而不要放在线程栈里。

## 接口

### 生产者

| 方法 | 语义 |
| --- | --- |
| `write(const T* src, n)` | 复制最多 n 个元素到本地，不发布；`n == 0` 不访问指针 |
| `write(factory, n)` | 用 `factory(i)` 返回的 `T` 纯右值在槽内构造，不发布 |
| `move_write(T* src, n)` | 从非 const 源移动构造；可平凡复制时退化为复制，源不会被清空 |
| `flush()` | 一次 release store 发布此前的全部本地写入；游标未动时跳过 |
| `close()` | `flush()` 后置关闭位，此后不得再写 |
| `wait_write(src 或 factory, n)` | 满环时先 `flush()` 再退避等待；成功后自动 `flush()` |
| `wait_write_time(..., limit)` | 同上，`limit` 为 `std::chrono::milliseconds` |
| `write_available()` | 刷新并返回本地可写槽数，不预留 |
| `stop_requested()` | 观察消费者提前退出的信号 |

### 消费者

| 方法 | 语义 |
| --- | --- |
| `prefetch()` | acquire 读取发布位置，打开快照窗口，返回窗口内可读数 |
| `read(T* dst, n)` | 从当前窗口读出，不归还；`n == 0` 不访问指针 |
| `read(visitor, n)` | 以 `T&` 原位访问窗口内元素，返回后由队列处理析构 |
| `copy_read(T* dst, n)` | 强制拷贝赋值读出，即使类型可移动也不移动 |
| `release()` | 一次 release store 归还此前的全部消费；游标未动时跳过 |
| `discard(n)` | 跳过并销毁窗口内前 n 个元素，不复制出去；同样需要 `release()` 才归还空间 |
| `wait_read(dst 或 visitor, n)` | 先 `prefetch()` 再退避等待；成功后自动 `release()` |
| `wait_read_time(..., limit)` | 同上，超时返回 `0` |
| `wait_write_until(..., deadline)` / `wait_read_until(..., deadline)` | 用绝对时间点替代相对时长，循环调用不会累积计时误差 |
| `finished()` | 已关闭且已读完；先观察关闭，再读最终发布位置 |
| `request_stop()` | 通知生产者停止，不清空已提交数据 |

### 观察

| 方法 | 语义 |
| --- | --- |
| `static constexpr capacity()` | 编译期容量 `N` |
| `size()` | `tail - head` 的近似值，仅供监控，不能用于正确性判断 |

## 边界语义

1. **发布前不可见。** `write` 只推进本地游标；`flush()` 的 release store 是唯一可见点。
2. **归还前不复用。** `read` 只推进本地游标；`release()` 的 release store 让生产者看到空间。
3. **窗口是快照。** `prefetch()` 之后生产者再发布的数据，必须重新 `prefetch()` 才可见。
   `read` / `discard` 只能作用于已打开的窗口；非 `NDEBUG` 构建下，窗口未打开就读取（且确实有数据）会触发断言。
4. **关闭不等于排空。** `close()` 只置位；消费者要等 `finished()` 为真才退出。

两个 `wait_*` 入口把等待与交接合成一步：等待期间不调用工厂或访问器，返回 `0` 表示超时或对端已收尾。

## 类型约束

- `write`：可平凡复制且有可用的平凡拷贝构造时用 `memcpy`；否则需能从 `const T&` 不抛异常地构造。
- `read`：可平凡复制时用 `memcpy`；否则优先不抛移动赋值，其次从 `const T&` 不抛拷贝赋值。都不满足时不参与重载。
`read` 的默认策略是“能移动就移动”：可平凡复制时用 `memcpy`，否则优先不抛移动赋值，其次从 `const T&` 不抛拷贝赋值。需要强制拷贝时用 `copy_read`（要求可平凡复制或不抛拷贝赋值）。

`move_write` 要求不抛移动构造；可平凡复制时走 `memcpy`，源数组保持原样。同类库的批量接口基本只做 `memcpy`（LFQueue 的 `enqueue_batch` 即如此），单元素则靠 `push(const T&)` / `push(T&&)` 的完美转发。这里给批量移动单独命名，是因为本库“批量读出优先移动、批量写入默认拷贝”本身不对称。
- 工厂必须 `noexcept` 且返回恰为 `T` 的纯右值；访问器必须可用 `T&` 不抛异常地调用。
- 所有接口 `noexcept`；回调抛出会终止进程。
- 返回 `0` 时 `read` 不写目标缓冲区，调用方需保证目标在此后读取前已初始化。
- `write` 的 `source` 与 `read` 的 `target` 不得指向该队列自身的存储区；两者重叠时 `memcpy` 行为未定义。

## 误用检测

`NDEBUG` 未定义时，写入和读取路径会做协议自检：`close()` 之后继续 `write`/`flush`、生产游标越过自己的窗口、消费游标越过快照窗口，都会触发断言。release 构建里这些检查完全移除，不产生分支。

`close()` 幂等：重复调用不会再次 `flush()`。
## 示例

```cpp
#include <spsc/spate.hpp>

#include <cstddef>
#include <thread>

struct Item {
    int id;
    explicit Item(int v) noexcept : id(v) {}
    Item(const Item&) = delete;
    Item(Item&&) = delete;
};

int main() {
    spsc::spate<Item, 64> queue;
    int sum = 0;

    std::thread consumer([&] {
        // 只处理实际接纳的元素，索引从 0 开始；引用只在回调内有效。
        while (queue.wait_read([&](Item& item) noexcept { sum += item.id; }, 16) != 0) {
        }
    });

    const auto written = queue.wait_write([](std::size_t k) noexcept {
        return Item{static_cast<int>(k)};
    }, 16);
    queue.close();
    consumer.join();
    return written == 16 && sum == 120 ? 0 : 1;   // 0+1+...+15
}
```

## 性能注意

- 每次 `flush()` / `release()` 是一次跨核 release 写；每次 `prefetch()` 是一次 acquire 读。批量越大，摊薄越明显。
- 物理回绕时字节拷贝最多分两段；单元素另有定长拷贝路径。
- 两端各自缓存对端游标，缓存不足时才刷新。
- 生产者状态与消费者状态各占独立的缓存行（`alignas(spate_separation)`，默认 128），发布水位与窗口/归还水位分别并入各自结构，避免每批交接都弹同一条缓存线。
- 单元素高频场景应改用 `wait_*` 或自行攒批：每次 `prefetch()` 都会重新 acquire。

## 验证范围

[GenMC 记录](formal/genmc/README.md) 检查简化的同步抽象，不证明实际 C++ 对象生命周期或关闭协议；行为以[回归测试](../test/spate_gtest_api.cpp)为准。
