# third_party 补丁说明

这里的代码都是从上游仓库**原样 vendored**，只有一处必要改动：

## shuraih775/LFQueue (`LFQueue-master/include/lockfree/ring.hpp`)

**问题**：MinGW-w64 的 libstdc++ 没有提供 `std::aligned_alloc`（这是 C11 的 C 接口，
MinGW 的 CRT 只给了 `_aligned_malloc` / `_aligned_free`），原文件 4 处
`std::aligned_alloc(...)` 与 4 处 `std::free(buffer_)` 直接编译失败：

```
error: 'aligned_alloc' is not a member of 'std'
```

**补丁**：在 `namespace lockfree {` 之前插入两个静态函数，并把那 8 处替换掉：

```cpp
namespace lockfree {
namespace detail {
inline void* lf_alloc(std::size_t size, std::size_t alignment) {
#if defined(_WIN32)
    return ::_aligned_malloc(size, alignment);
#else
    return std::aligned_alloc(alignment, size);
#endif
}
inline void lf_free(void* p) noexcept {
#if defined(_WIN32)
    ::_aligned_free(p);
#else
    std::free(p);
#endif
}
} // namespace detail
} // namespace lockfree
```

然后把 `std::aligned_alloc(` → `lockfree::detail::lf_alloc(`、`std::free(buffer_)` →
`lockfree::detail::lf_free(buffer_)`。**注意**：替换时不要让 shim 自己的函数体被替换
（第一次做的时候用全局字符串替换，把 shim 内部的 `std::aligned_alloc` 也换成了 `lf_alloc`，
变成了自递归，编译期才报错）。

其余三个库（rigtorp/SPSCQueue、moodycamel/ReaderWriterQueue、folly ProducerConsumerQueue）在本机
GCC 16.2 + MinGW 上**零改动**即可编译。

## disruptor-cpp (`disruptor-cpp-main/`)

只解压未接入基准：它的 `CMakeLists.txt` 需要 C++20 且带 `-pthread`，接入成本和收益比不合适；
其设计要点已写进 `DESIGN.md` §17/§18（`Sequence` 用 128B 对齐、`RingBuffer::next()/publish()`
的序列屏障形态与我们的 `reserve()/publish()` 一一对应）。
