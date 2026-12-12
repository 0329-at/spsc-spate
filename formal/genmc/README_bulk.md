# spate 批量路径与零拷贝路径的 GenMC 验证（扩展）

这份记录补上 `README.md` 里明确标注的建模缺口：**`write/read/drain` 与
`reserve/commit/peek/advance` 未单独建模**。

## 为什么值得补

批量搬运是唯一需要处理**环形回绕**的代码。历史上真正的 bug 就出在这里
（`memcpy` 没按缓冲区末尾截断，单元素路径不受影响、冒烟与双线程测试都没
抓到，只有随机化差分才暴露）。原来的 GenMC 模型只覆盖单元素 push/pop，
结构上不可能发现这类问题。

## 模型要点

- 批量索引用 `(cursor + i) & mask` 表达。这与实现里的「两段拷贝：先
  `[idx, cap)` 再 `[0, rest)`」等价，因此能验证回绕索引。
- 零拷贝路径必须同时验证两条语义：**返回区间不跨缓冲区末尾**、
  **commit/advance 只推进游标（不发布、不释放）**。
- 消费者侧用「读到的值必须严格等于上一条 + 1」的断言覆盖 FIFO、丢失、
  覆盖三类错误（值 = 逻辑序号 + 1，0 表示从未写入）。

## 结果（`sp_bulk_driver.cpp`，生产者交替 write+flush / reserve+commit+flush，
消费者交替 prefetch+read+release / peek+advance+release）

| CAP | ROUNDS | BATCH | 完整执行数 | 结果 |
| --- | --- | --- | --- | --- |
| 2 | 2 | 1 | 310 | No errors |
| 2 | 2 | 2 | 136 | No errors |
| 2 | 3 | 2 | 977 | No errors |
| 4 | 2 | 1 | 109 | No errors |
| 4 | 2 | 3 | 310 | No errors |
| 4 | 3 | 2 | 5555 | No errors |

合计 **7,597 个完整执行**，无断言失败、无数据竞争。

## 反例工程（证明模型有检出能力）

注入 `-DYRB_BUG_NO_TRUNCATE`：让 `reserve()/peek()` 不按缓冲区末尾截断。

```
Error: Non-atomic race!
```

这直接证明「零拷贝返回区间必须截断到缓冲区末尾」不是可省略的优化，而是
正确性前提。

## 由此得到的实现改动

GenMC 模型里的规格断言有两条在实现中没有对应检查，已补上（debug 期生效，
`NDEBUG` 下无开销）：

- `commit(k)`：`assert(k <= plimit_ - pcursor_)` —— 不得越过 reserved window
- `advance(k)`：`assert(k <= cwindow_ - ccursor_)` —— 不得越过 peeked window

## 复现

```sh
docker exec genmc sh -c 'cd /root/work/bulk && \
  genmc --v2 -- -DCAP=4 -DROUNDS=3 -DBATCH=2 sp_bulk_driver.cpp'
```

反例：

```sh
docker exec genmc sh -c 'cd /root/work/bulk && \
  genmc --v2 -- -DCAP=4 -DROUNDS=2 -DBATCH=3 -DYRB_BUG_NO_TRUNCATE sp_bulk_driver.cpp'
```

## 仍未覆盖的部分

- `fill()` / `drain()` 是 `write+flush` / `prefetch+read+release` 的复合，
  模型里已使用但未单独做反例（它们的正确性完全由组成操作保证）。
- 非平凡类型（构造/析构）不在模型范围内，由 `test/spate_gtest_api.cpp` 的
  生命周期用例覆盖。