# Changelog

## 0.7.0

首个稳定接口：ypipe 式显式批量边界。

### 接口

- 生产者：`write(const T* src, n)` 复制、`write(factory, n)` 原位构造，均只写本地；`flush()` 一次发布；`close()` = flush + 关闭。
- 消费者：`prefetch()` 开窗并返回可读数；`read(T* dst, n)` 复制、`read(visitor, n)` 原位访问，均不归还；`release()` 一次归还；`finished()` 判断关闭且读完。
- 阻塞档：`wait_write` / `wait_read` 完成一次完整交接（内部 flush / release），`wait_*_time` 接受超时。
- 协作停止：`request_stop()`（消费者）/ `stop_requested()`（生产者）。
- 观察：`size()` 近似长度、`write_available()` 本地可写、静态 `capacity()`。

### 设计要点

- 写入与发布、消费与归还分离，批量粒度由调用方决定，一批只付一次跨核同步。
- `write` / `read` 按参数类型重载：指针走拷贝，可调用对象走原位，编译期分派不会歧义。
- 非 `NDEBUG` 构建下带协议自检：关闭后写入、游标越过窗口会触发断言；release 构建无额外分支。
- `close()` 幂等，重复调用不会重复 `flush()`。
- 测试用 GoogleTest、基准用 Google Benchmark，统一由 xmake 的 `add_requires` / `add_packages` 引入；删除了两套手写计时的重复探针。
- 生产者状态（含发布水位）与消费者状态（含窗口与归还水位）各占独立缓存行，去掉未使用的缓存字段；`sizeof` 反而更小。
- 非 `NDEBUG` 构建下，窗口未打开就读取会触发断言；`read`/`discard` 的工厂与访问器约束与 `wait_*` 共用同一组概念，诊断信息更直接。
- 批量写入区分语义：`write` 拷贝构造，`move_write` 移动构造（源被移走）。批量读出新增 `copy_read` 强制拷贝赋值；`read` 保持“能移动就移动”的默认策略。
- 工厂与访问器支持不可复制、不可移动的类型。
- 缓冲区内联，按 `max(alignof(T), 64)` 对齐；两端游标各自缓存，按批推进。

### 已知边界

- 只支持单生产者单消费者；不提供阻塞等待之外的调度策略。
- 单元素高频场景每次 `prefetch()` 都会 acquire，应改用 `wait_*` 或自行攒批。
- GenMC 模型检查简化的同步抽象，不覆盖对象生命周期与关闭协议。
