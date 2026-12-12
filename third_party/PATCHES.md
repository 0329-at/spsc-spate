# third_party 说明

这里只保留对比基准（`bench/spate_gbench.cpp`、`bench/compare_dimensions.cpp`）实际 `#include`
的三个上游库及其许可证/README。上游的构建脚本、单元测试、基准程序和 CI 配置不在本仓库，
本仓库也不编译它们。

| 目录 | 保留的文件 | 上游许可证 | 被谁 include |
| --- | --- | --- | --- |
| `SPSCQueue-master/` | `include/rigtorp/SPSCQueue.h`、`LICENSE`、`README.md` | `LICENSE`（MIT） | `<rigtorp/SPSCQueue.h>` |
| `readerwriterqueue-master/` | `readerwriterqueue.h`、`atomicops.h`、`LICENSE.md`、`README.md` | `LICENSE.md`（Simplified BSD） | `<readerwriterqueue.h>` |
| `LFQueue-master/` | `include/ring.hpp` | 上游仓库未附许可证文件 | `<ring.hpp>` |

`LFQueue` 只用于基准对手，且上游未声明许可证——如果这份仓库要正式发布，建议换成有明确许可证的
替代实现，或向作者确认授权。

除了下面这一处必要改动，保留下来的代码与上游完全一致：

## shuraih775/LFQueue (`LFQueue-master/include/ring.hpp`)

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
`lockfree::detail::lf_free(buffer_)`。**注意**：替换时不要把 shim 自身的 `std::aligned_alloc` 也换掉，否则会自递归而编译失败。

其余两个库（rigtorp/SPSCQueue、moodycamel/ReaderWriterQueue）在 Linux 与 MinGW 上
**零改动**即可编译。
