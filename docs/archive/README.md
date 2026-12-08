# 归档：旧版设计与调研文档

这里的内容描述的是**旧版** `frb::spsc_ring`（任意容量 + 批量写、零拷贝两阶段发布、
`wait_pop` 阻塞等待、静态容量/运行期容量双形态、基准与跨语言综述等），与当前
`src/frb/spsc_ring.hpp`（`spsc::ring_buffer` 最小核心）**不一致**。

保留原因：历史决策记录与性能数据仍有参考价值（尤其是内存序讨论、各语言 SPSC 实现的
横向对比、伪共享与缓存行的实测）。

当前文档请看：

- [`README.md`](../../README.md)
- [`API.md`](../API.md)

迁移提示：旧版的 `frb::spsc_ring<T>` → `spsc::ring_buffer<T>`；
`write`/`claim` + `commit`/`abort`、`push_bulk`/`pop_bulk`、`consume_all`/`consume_up_to`、
`wait_pop*`、`clear`、`front`/`pop_front` 在最小核心中**不存在**，需要的话要在
`producer`/`consumer` 上重新实现。
