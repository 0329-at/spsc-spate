[简体中文](README.zh-CN.md) | English

[![CI](https://github.com/0329-at/spsc-spate/actions/workflows/ci.yml/badge.svg)](https://github.com/0329-at/spsc-spate/actions/workflows/ci.yml)

# spsc::spate

`spsc::spate<T, N>` is a single-header C++23 bounded SPSC queue built for throughput. Each instance has exactly one producer and one consumer. Capacity `N` is a compile-time power of two, at least 2; every slot is usable and the data path never allocates.

## Design: explicit batch boundaries

The protocol is ypipe-style: **writes and publication are separate, consumption and reclamation are separate**. A batch pays one cross-core synchronization, not one per element.

| Role | Local phase (no shared writes) | Boundary (one release) |
| --- | --- | --- |
| Producer | `write(...)` advances a local cursor | `flush()` publishes |
| Consumer | `prefetch()` opens a window, `read(...)` advances a local cursor | `release()` reclaims |

Without `flush()` the data stays invisible to the consumer; without `release()` the space stays unusable by the producer. Those two boundaries are the entire synchronization cost. A stream ends with `close()` (= `flush()` + closed flag) and `finished()` (closed and drained).

## Quick start

`wait_write` / `wait_read` combine waiting with a full handoff, which is the shortest path, to a working pipeline:

```cpp
#include <spsc/spate.hpp>

#include <array>
#include <cstddef>
#include <thread>

int main() {
    constexpr std::array input{10, 20, 30, 40};
    spsc::spate<int, 8> queue;
    std::array<int, 4> received{};
    std::size_t count = 0;

    std::thread consumer([&] {
        std::array<int, 4> batch{};
        // Returns 0 once the producer has closed and nothing is left.
        while (const auto n = queue.wait_read(batch.data(), batch.size())) {
            for (std::size_t i = 0; i < n; ++i) received[count++] = batch[i];
        }
    });

    for (std::size_t sent = 0; sent < input.size();) {
        sent += queue.wait_write(input.data() + sent, input.size() - sent);
    }
    queue.close();
    consumer.join();
    return count == input.size() && received == input ? 0 : 1;
}
```

## Manual boundaries

When you want to control the batch size yourself, use the non-blocking pair and fold several writes into one publication:

```cpp
// Producer: write locally, publish once
const auto written = queue.write(src, n);
queue.flush();

// Consumer: open a window, read it, reclaim once
const auto ready = queue.prefetch();
const auto taken = queue.read(dst, ready);
queue.release();
```

`prefetch()` opens a snapshot: data published afterwards needs a new `prefetch()` to become visible.

## In-place path

`write` / `read` are overloads dispatched by argument type: a pointer copies, a callable constructs or visits in place. The split is resolved at compile time and cannot be ambiguous.

```cpp
q.write(input.data(), n);                                // copy an existing buffer
q.write([](std::size_t i) noexcept { return T{i}; }, n); // construct inside the slot
q.read(buffer.data(), n);                                // copy out
q.read([](T& v) noexcept { use(v); }, n);                // visit as T&
```

The factory and visitor let **non-copyable and non-movable types** cross the queue. Both callbacks must be `noexcept`, must not re-enter the queue, and must not keep the reference.

## Blocking and timeouts

- `wait_write(src or factory, n)` flushes pending local writes so the consumer can make room, then backs off; a successful write flushes automatically.
- `wait_read(dst or visitor, n)` prefetches, backs off, and releases automatically after a successful read.
- The `_time` variants take `std::chrono::milliseconds` and return `0` on timeout; the `_until` variants take an absolute time point, so loops do not accumulate drift.
- `discard(n)` skips the first `n` items of the window without copying them out - useful after a protocol error. Space still comes back only through `release()`.
- Unbounded waits need an end-to-end exit: `wait_write` depends on `request_stop()`, `wait_read` on `close()`. Prefer `wait_*_time` when the rate is unknown.

## Shutdown and cooperative stop

- The producer calls `close()` after the last batch and writes nothing afterwards.
- The consumer exits when a read returns `0` and `finished()` is true.
- A consumer that leaves early calls `request_stop()`; the producer checks `stop_requested()` between batches and before retrying a full ring. It is a cooperative signal and never discards committed data.

See the [early-stop example](examples/early_stop.cpp).

## Performance

Against three established libraries on the same machine, `u64` batch path, ns/element (lower is better):

| Batch | spate | LFQueue batch | moodycamel | rigtorp |
| ---: | ---: | ---: | ---: | ---: |
| 16 | 5.43 | 4.07 | 8.46 | 22.92 |
| 32 | 3.40 | 2.91 | 11.32 | 23.78 |
| 64 | 1.89 | 1.71 | 10.06 | 22.20 |
| 128 | 1.40 | 1.65 | 11.69 | 21.10 |
| 256 | 1.23 | 1.24 | 7.91 | 20.91 |
| 512 | 1.14 | 1.08 | 10.28 | 20.31 |

Measured on Windows with MinGW GCC 16.2, `-O3 -DNDEBUG`, capacity 4096, producer and consumer pinned to different physical cores, five-round medians. LFQueue batch is the same order of magnitude; moodycamel and rigtorp expose per-element interfaces, so the gap is one synchronization per element, not implementation quality.

Single-element throughput through the batch API is about 45 ns/element against rigtorp’s 22 ns: every `read` needs a `prefetch` before and a `release` after, so one item pays two atomics. **Do not drive this library one element at a time**; use `wait_*` or batch yourself.

These numbers describe one machine and one payload; re-measure on your own hardware.

CI runs a `Bulk/spate` versus `Bulk/LFQueue_batch` comparison on Linux x64 / GCC and uploads the Google Benchmark JSON as the `benchmark-data-linux-x64-gcc` artifact. Runner absolute numbers wander; use them for trends and relative shape, not as a release baseline. Re-measure on a fixed topology for numbers you intend to publish.

Three ways to raise throughput:

- **Batch before `flush()`**: each flush is one cross-core release store, so n elements cost 1/n.
- **Use the factory and visitor** to skip the copy for large payloads.
- **Reclaim in batches** with `release()`: fewer cross-core writes, at the cost of a smaller window for the producer.

## Build and test

Add `include/` to your compiler search path, or link `spate::spate` through CMake with `add_subdirectory()` or an installed `find_package(spate CONFIG REQUIRED)`.

Capacity is a template parameter; `spsc::spate_capacity(n)` rounds it up at compile time: `spsc::spate<Msg, spsc::spate_capacity(1000)>`. Storage is fully inline and the data path never allocates, so for large capacities use `std::make_unique` instead of the stack.

```sh
xmake run spate_quickstart     # blocking bulk transfer
xmake run spate_patterns       # in-place construction and processing
xmake run spate_early_stop     # cooperative stop under backpressure
xmake run spate_gtest          # 41 correctness tests, needs GoogleTest
xmake run spate_gbench         # Google Benchmark suite (Bulk/Elems/Cap/ZC/Rtt/Mismatch/Stability)
```

The library has no third-party dependencies. See the [API reference](docs/api.md) for type requirements and full semantics, the [changelog](CHANGELOG.md) for version history, and [MIT](LICENSE) for licensing.

## Verification

Correctness covers bulk transfer, object lifetime, explicit boundaries, shutdown ordering, and concurrency. A bounded [GenMC model](formal/genmc/README.md) checks the synchronization abstraction, and a smoke project consumes the installed package through `find_package`.

### Platforms and compilers

| Platform | Status |
| --- | --- |
| Windows / MinGW GCC 16.2 | Development environment and source of the performance data |
| Linux x64 / GCC, Clang | Covered by CI |
| Linux ARM64 / GCC | Covered by CI |
| macOS / Clang | Covered by CI |
| Windows / MSVC | Covered by CI |

C++23 is required. Older compiler versions are untested; treat the matrix above as the supported set.