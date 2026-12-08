# API 参考

当前头文件：`src/frb/spsc_ring.hpp`，命名空间 `spsc`。

## 0. 三十秒上手

```cpp
#include <frb/spsc_ring.hpp>

auto [feed, drain] = spsc::ring_buffer<int>::split(1024);

feed.push(42);          // 满则自旋
int v = 0;
drain.pop(v);           // 空则自旋
```

或一步拿到一对句柄：

```cpp
auto [feed, drain] = spsc::ring_buffer<int>::split(1024);
```

`split` 是唯一入口：静态版 `ring_buffer<T>::split(capacity, alloc)` 等价于“构造 + `std::move(ring).split()`”，
没有单独的工厂函数。

## 1. 类型一览

| 名称 | 说明 |
| --- | --- |
| `spsc::size_type` | `std::size_t` |
| `spsc::ring_buffer<T, Allocator = std::allocator<T>>` | 拥有数据区的环；move-only；静态 `split(capacity, alloc)` |
| `spsc::producer<T, Allocator>` | 写端句柄；move-only |
| `spsc::consumer<T, Allocator>` | 读端句柄；move-only |

三个类型都提供：`size_approx()`、`empty()`、`full()`、`capacity()`。
`ring_buffer` 另有 `get_allocator()`；句柄没有。

`Allocator` 会被 `rebind` 到内部槽类型 `detail::slot<T>`，只用于分配槽区。因此分配器必须满足分配器要求：
`allocate` 返回的存储要对齐到 `alignof(detail::slot<T>)`（等于 `alignof(T)`）。
`std::allocator` 从 C++17 起支持过对齐类型；自定义分配器只有在 `alignof(T) > alignof(std::max_align_t)` 时才会暴露这一差别。

## 2. `ring_buffer`

### 构造

```cpp
explicit ring_buffer(size_type capacity, const Allocator& alloc = Allocator());
```

- `capacity` 是精确容量，取值 `0..max()`；**不要求 2 的幂**，不向上取整。
- `capacity == 0` 合法：句柄可用，但 `try_push` 恒为 `false`。
- `capacity` 过大（字节数会溢出）抛 `std::invalid_argument`；分配失败抛 `std::bad_alloc`。

### 成员

| 成员 | 说明 |
| --- | --- |
| `capacity()` | 容量（移动后为 0） |
| `get_allocator()` | 构造时给的分配器；移动后返回默认构造的 `Allocator` |
| `split() &&` | 交出存储，返回 `std::pair<producer, consumer>`；本对象变空壳 |
| `static split(capacity, alloc = {})` | 构造临时环再 split |

`ring_buffer` **没有** `try_push`/`try_pop`/`size_approx`/`empty`/`full`——它只负责“拥有”，
读写必须走 split 出来的句柄。这是有意的：从类型上禁止单对象两用。

### 移动后

- `capacity() == 0`；
- 再次 `split()` 得到两个**空句柄**（不抛异常，也没有断言）；
- 对空句柄 `try_push`/`try_pop` 返回 `false`，`push`/`pop` 直接返回。

## 3. `producer`

```cpp
template <class... Args>
  requires std::is_constructible_v<T, Args...>
[[nodiscard]] bool try_push(Args&&... args)
  noexcept(std::is_nothrow_constructible_v<T, Args...>);

template <class... Args>
  requires std::is_constructible_v<T, Args...>
void push(Args&&... args)
  noexcept(std::is_nothrow_constructible_v<T, Args...>);
```

- `try_push`：满时返回 `false`，不构造、不推进游标；成功时就地构造 `T` 并发布。
- `push`：循环 `try_push` + `cpu_pause()` 直到成功；单生产者场景不会饿死。
- 空句柄上调用：`try_push` 返回 `false`，`push` 立即返回（静默）。

## 4. `consumer`

```cpp
[[nodiscard]] bool try_pop(T& out)
  noexcept(std::is_nothrow_move_assignable_v<T> || std::is_nothrow_copy_assignable_v<T>);

template <class U = T>
  requires std::is_nothrow_move_constructible_v<U> &&
           std::is_nothrow_constructible_v<U, T&&>
[[nodiscard]] std::optional<U> try_pop() noexcept;

void pop(T& out) noexcept(/* 同上 */);
```

- `try_pop(T&)`：空返回 `false`；否则把槽内对象**赋值**给 `out`（优先不抛异常的移动赋值，
  否则拷贝赋值），然后销毁槽内对象、推进游标。
- `try_pop<U>()`：构造 `optional<U>`（要求不抛异常），例如 `try_pop<double>()` 取 `int` 元素。
- `pop(T&)`：循环 `try_pop` + `cpu_pause()`。
- 空句柄：`try_pop` 返回 `false`，`pop` 立即返回。

## 5. 观测接口

| 成员 | 语义 |
| --- | --- |
| `size_approx()` | `min(capacity, head - tail)`，两侧游标都用 relaxed 读，**只是近似** |
| `empty()` | `size_approx() == 0` |
| `full()` | `size_approx() >= capacity` |
| `capacity()` | 构造时的容量 |

注意：

- `empty()` 为 `true` 不代表消费者立刻能拿到数据之外的任何保证；`full()` 也不能用来决定“能不能写”
  （并发下会变），写侧应直接 `try_push`。
- 空句柄的 `empty()` 与 `full()` **同时**为 `true`。

## 6. 载荷要求

实例化时静态检查：

| 要求 | 触发点 |
| --- | --- |
| `std::is_nothrow_destructible_v<T>` | `ring_buffer` |
| `is_nothrow_move_constructible_v<T> \|\| is_nothrow_copy_constructible_v<T>` | 内部状态类 |
| `is_nothrow_move_assignable_v<T> \|\| is_nothrow_copy_assignable_v<T>` | 内部状态类 |

即：要么移动全套不抛，要么拷贝全套不抛。典型可用类型：整数、指针、`std::string`、
`std::unique_ptr`（可移动）。不可用：拷贝/移动赋值会抛且移动构造会抛的类型。

`T` 不需要默认构造——元素在槽内就地构造。

## 7. 异常

| 操作 | 异常 |
| --- | --- |
| 构造 | `std::invalid_argument`（容量溢出）、`std::bad_alloc` |
| `try_push` / `push` | 仅当 `T` 的构造抛异常（此时槽位未发布，游标未推进） |
| `try_pop` / `pop` | `noexcept`（赋值路径由上面的静态要求兜底） |
| `split`（实例 / 静态） | 实例版 `noexcept`；静态版会构造，可抛 `std::bad_alloc` / `std::invalid_argument` |

## 8. 内存序

每次成功 push：先就地构造、再 `head.store(release)`；
消费者在 `head` 的 acquire 读之后才能看到该槽内容。
每次成功 pop：先读槽、销毁、再 `tail.store(release)`；
生产者在 `tail` 的 acquire 读之后才会复用该槽。

两侧的 `*_cache_` 非原子，只有各自线程访问；`size_approx()` 只读原子量，不加锁、不写。

`~ring_state()`（最后一个句柄销毁时）用 acquire 读两个游标，只是为了把“剩余元素范围”看得更完整；
它**不**能保证“还有线程在并发 push/pop”时的安全。正确用法要求销毁发生在两侧线程都停止访问之后
（线程 join / 互斥量建立 happens-before 即可）。

## 9. 复杂度与成本

- `try_push` / `try_pop`：O(1)，一次缓存未命中（对端游标）时才多发一次 acquire 读。
- `push` / `pop`：O(1) 加自旋。
- 空间：`capacity * sizeof(T)` 加每侧一条缓存行的填充，再加分配器开销。

## 10. 常见坑

1. 把 `producer` 的引用传给第二个线程——SPSC 只允许一个写线程。
2. 用 `size_approx()` 做“是否为空/满”的正确性判断（并发下会变化）。
3. 以为 `split()` 还能再调一次：第二次得到空句柄。
4. 在最后一个句柄销毁时仍有线程在读写——未定义行为。
5. 移动句柄后继续用源句柄：Debug 构建下 `try_push`/`push`/`try_pop`/`pop` 都会 `assert` 失败；
   Release 下是静默 no-op（`try_*` 返回 `false`），数据丢失。
6. 期望 `wait_pop`/超时：本库不提供阻塞等待，`push`/`pop` 是自旋。
7. 容量 `0` 时 `push`/`pop` 会永久自旋（`try_push`/`try_pop` 只是返回 `false`）。
   Debug 构建里有 `assert` 拦住这种调用；Release 下没有运行时检查。

## 11. 与旧版的差异

旧版（见 `docs/archive/`）是 `frb::spsc_ring<T, Allocator>`，还有：批量 `push_bulk`/`pop_bulk`、
零拷贝 `write`/`claim` + `commit`/`abort`、`consume_all`/`consume_up_to`、`wait_pop`/`wait_pop_for`、
`clear`、静态容量版。当前头文件是**最小核心**：只有逐条 push/pop，没有批量、零拷贝、等待。
