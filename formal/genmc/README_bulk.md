# spate 批量路径与零拷贝路径的 GenMC 验证（扩展）

本文覆盖 `README.md` 中标注为未建模的其余路径：**`write/read/drain` 与
`reserve/commit/peek/advance`**。

## 为什么单独立模型

批量搬运是唯一需要处理**环形回绕**的代码：单元素模型
结构上覆盖不到回绕索引，也覆盖不到「返回区间不跨缓冲区末尾」这条约束。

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

合计 **7,397 个完整执行**，无断言失败、无数据竞争。

## 阴性对照：不截断必须被检出

注入 `-DSPATE_BUG_NO_TRUNCATE`：让 `reserve()/peek()` 不按缓冲区末尾截断。

```
Error: Non-atomic race!
```

这直接证明「零拷贝返回区间必须截断到缓冲区末尾」不是可省略的优化，而是
正确性前提。

## 与实现对应的断言

模型里的规格断言有两条在实现中同样以 `assert` 形式存在（debug 期生效，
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
  genmc --v2 -- -DCAP=4 -DROUNDS=2 -DBATCH=3 -DSPATE_BUG_NO_TRUNCATE sp_bulk_driver.cpp'
```

## 仍未覆盖的部分

- `fill()` / `drain()` 是 `write+flush` / `prefetch+read+release` 的复合，
  模型里已使用但未单独做阴性对照（它们的正确性完全由组成操作保证）。
- 非平凡类型（构造/析构）不在模型范围内，由 `test/spate_gtest_api.cpp` 的
  生命周期用例覆盖。