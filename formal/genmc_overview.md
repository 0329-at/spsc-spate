# GenMC 对 per-slot lap 协议的形式化验证

对象：`E:\fast_ring_buffer\include\spsc\ring.hpp` 的单元素 push/pop fast path
（`try_push_at` / `pop_front_impl`，`SPSC_MAINTAIN_OBSERVERS` 关闭）。

## 1. 环境

- 容器：Docker `genmc`（ubuntu:latest，Ubuntu 26.04 LTS），宿主机 Windows。
- GenMC：**v0.20.0 (commit #fab5bba)**，源码构建。
- 构建链：LLVM/clang **20.1.8**（`apt install llvm-20 llvm-20-dev clang-20 libclang-20-dev lld-20 libstdc++-16-dev`）
- 构建：`cmake -DCMAKE_BUILD_TYPE=Release -DLLVM_DIR=/usr/lib/llvm-20/lib/cmake/llvm ..` + `make -j8` + `cmake --install .`
  （生成 `/usr/local/bin/genmc` 与 `/usr/local/lib/genmc/libgenmc_lib.a`，后者提供 pthread 模型）。

`genmc --version` 原始输出：

```
GenMC (https://plv.mpi-sws.org/genmc):
  GenMC v0.20.0 (commit #fab5bba)
  Built with LLVM 20.1.8 (RelWithDebInfo)
```

内存模型：GenMC 默认 `--rc11`（C/C++11 内存模型）。命令行已验证支持 `--sc/--tso/--rc11/--imm/--arm8`。

## 2. 模型与命令行

| 文件 | 作用 |
| --- | --- |
| `lap_model.hpp` | 从 ring.hpp 手工提取的 lap 协议（`std::atomic<size_t> lap[N]`，init `lap[i]=i`） |
| `ring_driver.cpp` | 有界 2 线程驱动：各自尝试 `ROUNDS*CAP` 次 push/pop |
| `spin_driver.cpp` | 自旋重试驱动：强制探索更多 push/pop 交错 |
| `model_n1_bug.cpp` | capacity=1 缺陷复现（修复前行为） |
| `min.cpp` | GenMC 冒烟测试（release/acquire 正确同步） |
| `api_check.cpp` | 确认修复后 `make_ring(1)` 被拒绝 |
| `final_verify.sh` | 一次性跑完下面全部用例 |
| `logs/final.log` | 全部原始输出 |

统一命令行（在容器内 `/root/work` 下）：

```
genmc --v2 -- -DCAP=<2|4> -DROUNDS=<1|2|3|4> ring_driver.cpp
genmc --v2 -- -DCAP=2 -DROUNDS=1 spin_driver.cpp
genmc --v2 -- -DCAP=1 model_n1_bug.cpp
```

注意：GenMC v0.20 用 `--bound=<N> --bound-type=context --sc` 取代旧的 `-DV=N`；RC11 下不支持 bound，
因此小模型直接穷举。（旧式 `-DV=2` 会报 `Unknown command line argument`。）

## 3. 结果

| 用例 | 执行 | 结果 |
| --- | --- | --- |
| A1 CAP=2 ROUNDS=1 | 3 | No errors |
| A2 CAP=2 ROUNDS=2 | 9 | No errors |
| A3 CAP=2 ROUNDS=4 | 21 | No errors |
| A4 CAP=4 ROUNDS=1 | 5 | No errors |
| A5 CAP=4 ROUNDS=2 | 25 | No errors |
| A6 CAP=4 ROUNDS=3 | 45 | No errors |
| B1 CAP=2 ROUNDS=1（自旋） | 91 | No errors |
| C1 CAP=1（修复前缺陷） | — | **Safety violation**（断言失败，EXIT=42） |
| 冒烟 min.cpp | 2 | No errors |

全部正确性用例均为 `*** Verification complete. No errors were detected.`，
即 GenMC 对该程序的执行空间做了穷举（RC11 下无 bound），没有断言失败、没有数据竞争报告。

## 4. 结论

1. **lap 协议在 capacity>=2 时正确**：穷举所有执行后没有发现
   - 未初始化/已被取走槽位的读取（`v != 0` 断言）,
   - FIFO 乱序或重复消费（`v > last_value` 断言）,
   - 生产者覆盖未被取走的槽位（第 2 轮写前 `payload == 0` 断言）,
   - 数据竞争（GenMC 自动检测，无报告）。
2. **capacity==1 是缺陷**：GenMC 复现了反例——生产者第 2 次 push 时
   `lap[0]==1 == tail_==1` 前置条件恒成立，于是在消费者未取走时覆盖 payload，
   触发 `producer overwrote an unconsumed slot`；消费者的 pop 要求 `lap == head+1`，
   再也匹配不上，数据全部丢失。这与 ring.hpp:267-273 修复注释的描述一致。
   修复后该配置被 API 拒绝（`make_ring` 抛 `invalid_argument`，`static_ring` 有 `N>=2` 的 `static_assert`）。
3. 修复未改变 push/pop 的 lap 协议（`lap.load(acquire) != tail_` / `!= head_+1`，
   `lap.store(release)`），新增的 in-flight 机制只作用于 `close()`，因此上述模型对修复版仍然适配。

## 5. 复现

```powershell
# 容器内首次构建（已完成，记录在此）
docker exec genmc sh -c 'apt-get install -y llvm-20 llvm-20-dev clang-20 libstdc++-16-dev build-essential cmake libgmp-dev libboost-all-dev git'
docker exec genmc sh -c 'cd /root/genmc && mkdir build && cd build && cmake -DCMAKE_BUILD_TYPE=Release -DLLVM_DIR=/usr/lib/llvm-20/lib/cmake/llvm .. && make -j8 && cmake --install .'
# 跑全部用例
docker cp verify_genmc/lap_model.hpp genmc:/root/work/
docker cp verify_genmc/ring_driver.cpp genmc:/root/work/
docker cp verify_genmc/spin_driver.cpp genmc:/root/work/
docker cp verify_genmc/model_n1_bug.cpp genmc:/root/work/
docker cp verify_genmc/final_verify.sh genmc:/root/work/
docker exec genmc sh -c 'cd /root/work && sh final_verify.sh'
```