[简体中文](README.zh-CN.md) | English

[![CI](https://github.com/0329-at/spsc-spate/actions/workflows/ci.yml/badge.svg)](https://github.com/0329-at/spsc-spate/actions/workflows/ci.yml)

# spsc::spate

`spsc::spate<T, N>` is a **bounded single-producer/single-consumer ring queue** built for **throughput**:
one object, one header, zero dependencies, lock-free and wait-free. It publishes in batches and returns
slots in batches, so cross-core synchronization is paid **once per batch instead of once per element**.

It is meant for data-plane pipelines where one thread moves as much data as it can while another drains
it as fast as it can — market-data fan-out, log and telemetry shipping, audio/video frame hand-off, IPC
staging buffers. It is **not** a request/response channel: on a single-element ping-pong other SPSC
queues are 14–19 % faster, and that trade-off is deliberate (see §6).

```cpp
#include <spsc/spate.hpp>

#include <cstdint>
#include <thread>

int main() {
    spsc::spate<std::uint64_t, 1024> q;   // one object, on the stack or on the heap

    std::thread producer([&] {
        for (std::uint64_t i = 0; i < 1000; ++i) {
            if (!q.push(i)) break;        // 0 atomics; false when the ring is full
        }
        q.close();                        // flush + set the "producer done" flag
    });

    std::uint64_t received = 0;
    for (;;) {
        if (q.prefetch() == 0) {          // 1 acquire load opens the window
            if (q.producer_closed()) break;
            std::this_thread::yield();
            continue;
        }
        std::uint64_t v = 0;
        while (q.pop(v)) ++received;      // 0 atomics
        q.release();                      // 1 release store
    }
    producer.join();
    return received == 1000 ? 0 : 1;
}
```

| Property | Value |
| --- | --- |
| Topology | SPSC — exactly one producer thread and one consumer thread |
| Capacity | Compile-time template parameter `N` (power of two, minimum 2); the buffer is embedded in the object |
| Waiting | None: every call returns immediately (`false` / `0`); polling is the caller's policy |
| Atomics | 0 per element to write and to read; 1 release store + 1 acquire load per batch |
| Copy | Optional: `write`/`read` copy, `reserve`/`commit` + `peek`/`advance` write and read in place |
| Language | **C++23** |
| Dependencies | None; a single header, `include/spsc/spate.hpp` |
| Element type | any `T` with nothrow move construction and nothrow destruction; zero-copy additionally requires trivially copyable |
| Lifetime | the object must outlive both threads: no shared ownership, no reference counting |
| Platforms | x86-64, arm64, ppc64, s390x; GCC, Clang, MSVC |

### Design goals

| Goal | How it is met |
| --- | --- |
| Amortize synchronization | each end keeps a private cursor; the two shared atomics are touched only at batch boundaries |
| One allocation, one object | the buffer is allocated once in the constructor; `spate` is neither copyable nor movable |
| No hidden cost | no locks, no spinning, no virtual dispatch, no `std::function`, no per-element atomics |
| Predictable memory behaviour | fixed capacity, no growth, no reallocation; a full ring fails instead of blocking |

### Non-goals

| Non-goal | Reason |
| --- | --- |
| MPMC, priority or fairness | this is an SPSC queue; any other split of work across threads is UB |
| Blocking / waiting when full or empty | every call returns immediately; the waiting policy belongs to the caller |
| Unbounded growth | the capacity is fixed at construction |
| Runtime polymorphism | no virtual queues and no `std::function`: that is the precondition for zero per-element atomics |

---

## Table of contents

1. [What is this](#1-what-is-this)
2. [Why it is fast](#2-why-it-is-fast)
3. [Quick start](#3-quick-start)
4. [Five usage forms](#4-five-usage-forms)
5. [Configuration and sizing](#5-configuration-and-sizing)
6. [When not to use it](#6-when-not-to-use-it)
7. [Known pitfalls](#7-known-pitfalls)
8. [Correctness guarantees](#8-correctness-guarantees)
9. [Build, test, and benchmarks](#9-build-test-and-benchmarks)
10. [Data sources and measurement conditions](#10-data-sources-and-measurement-conditions)
11. [API overview](#11-api-overview)
12. [Integration](#12-integration)
13. [License](#13-license)

---

## 1. What is this

`spsc::spate` applies the **publish in batches, return in batches** idea to a fixed-capacity ring.
It does not aim for the lowest latency of a single operation, but for **throughput**: one thread pushes
data across as fast as it can, the other takes it out as fast as it can.

The design has exactly one core decision: **each end keeps a private cursor, and the two ends touch the
shared atomic variables only at batch boundaries.**

Two consequences follow, and they are why this library exists at all:

| Consequence | Meaning |
| --- | --- |
| Throughput is flat in the element count | a batch of *n* costs the same shared-memory traffic as a batch of 1 |
| Element size is nearly free up to 64 B | above that, the zero-copy path removes the copy altogether |

| Role | Methods | Owning thread |
| --- | --- | --- |
| Producer | `push` / `write` / `fill` / `reserve` / `commit` / `flush` / `close` | the single producer thread |
| Consumer | `prefetch` / `pop` / `read` / `drain` / `peek` / `advance` / `release` | the single consumer thread |
| Observation | `capacity` / `empty` / `available` / `pending` / `size_approx` / `producer_closed` / `consumer_closed` | any |

On the same object the two ends use **different methods**. Any other split of work across threads is
undefined behavior (UB).

## 2. Why it is fast

The bulk of the cost of one queue traversal is not the payload copy, but **cache-line migration plus the
visibility cost of atomic publication**. The cost breakdown measured on `u64` (see the header comment of
`include/spsc/spate.hpp`):

| Cost item | Time per element | Share |
| --- | --- | --- |
| Payload copy (8-byte `memcpy`) | 0.17 ns | 4% |
| Synchronization (release/acquire) + the cache line migrating between two cores | ≈ 3.73 ns | 96% |
| Total | 3.9 ns | 100% |

In other words, **saving the copy does not matter much; saving the synchronization that every element
pays once is what matters**. Batching cuts the shared-memory traffic per batch from `O(n)` down to
`O(1)`:

| Path | Atomics per element (produce / consume) | Atomics per batch (produce / consume) | How often the shared cache line is flushed |
| --- | --- | --- | --- |
| Element-at-a-time publication (`push`+`flush` / `prefetch`+`pop`+`release`) | 1 / 2 | — | Every element: the producer flushes `tail_`, the consumer flushes `head_` |
| Batch (`write`+`flush` / `prefetch`+`read`+`release`) | 0 / 0 | 1 / 1 | Every batch: each end flushes once |
| Zero-copy (`reserve`/`commit`/`flush`, `peek`/`advance`/`release`) | 0 / 0 | 1 / 1 | Every batch: each end flushes once, and there is **no memcpy** |

A second corollary: **the larger the element, the more the zero-copy path is worth**. `write`/`read` pay
an extra `memcpy` that the other core never sees, whereas `reserve`/`peek` let the producer write straight
into the ring and the consumer read straight from it. Measured (`ZC/*`, ns/element):

| Element type | batch | Zero-copy | Copy | Speedup |
| --- | --- | --- | --- | --- |
| `u64` (8 B) | 64 | 1.18 | 1.61 | 1.37× |
| `u64` (8 B) | 256 | 0.70 | 1.02 | 1.46× |
| 64 B | 64 | 12.05 | 13.99 | 1.16× |
| 64 B | 256 | 12.40 | 16.62 | 1.34× |
| 128 B | 64 | 15.60 | 21.51 | 1.38× |
| 128 B | 256 | 25.50 | 29.36 | 1.15× |

 > Reruns recorded in the header comment give 1.9× for `u64`, 1.5× for 64 B and 1.2× for
 > 128 B. The direction is stable; absolute values vary with machine and run.

## 3. Quick start

Put `include/` on the header search path, then compile the file below (`-I include`, C++23):

```cpp
// quickstart.cpp — produce one million u64 values; the consumer only counts them
#include <spsc/spate.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <print>
#include <thread>
#include <vector>

int main() {
    constexpr std::size_t kCap = 4096;    // must be a power of two; >= 4 * batch is recommended
    constexpr std::size_t kBatch = 256;
    constexpr std::uint64_t kTotal = 1'000'000;

    spsc::spate<std::uint64_t, kCap> q;
    std::uint64_t received = 0;

    std::thread consumer([&] {
        std::vector<std::uint64_t> buf(kBatch);
        for (;;) {
            if (q.prefetch() == 0) {              // one acquire load opens the window
                if (q.producer_closed()) break;   // close() flushes internally, so the data is visible by now
                std::this_thread::yield();
                continue;
            }
            const std::size_t k = q.read(buf.data(), kBatch);
            received += k;
            q.release();                          // return the k slots to the producer
        }
    });

    std::vector<std::uint64_t> buf(kBatch);
    std::uint64_t next = 0;
    while (next < kTotal) {
        const std::size_t n = std::min(kBatch, static_cast<std::size_t>(kTotal - next));
        for (std::size_t i = 0; i < n; ++i) buf[i] = next + i;
        const std::size_t k = q.fill(buf.data(), n);   // write + flush: one publication per batch
        next += k;
        if (k == 0) std::this_thread::yield();         // ring is full: let the consumer run, do not re-flush
    }
    q.close();                                // must be called on the producer thread
    consumer.join();

    std::println("received = {}", received);
    return received == kTotal ? 0 : 1;
}
```

This example is a compiled, runnable file: [`examples/quickstart.cpp`](examples/quickstart.cpp).

```sh
xmake run spate_quickstart                                                          # with the build file
g++ -std=c++23 -O2 -Iinclude examples/quickstart.cpp -o quickstart -lstdc++exp && ./quickstart   # without it
```

Three ordering requirements; getting them wrong means UB or a dead wait:

1. **`close()` is called by the producer thread after the last batch has been written** (internally it
   calls `flush()` first and only then sets the flag).
2. **The consumer exits via `producer_closed()`**: the flag may only be checked once `prefetch() == 0`.
   Because the flag is set only after the `flush`, seeing the flag means the data is guaranteed to be visible.
3. **Destroy the queue object only after both sides have `join()`ed.**

## 4. Five usage forms

The snippets below are the exact functions from [`examples/patterns.cpp`](examples/patterns.cpp), a
single runnable program (`xmake run spate_patterns`). They assume `Quote` is a message type of your own
(of the form `struct Quote { std::uint64_t ts; double px; };`).

### 4.1 Single element: `push` / `flush` + `prefetch` / `pop` / `release`

```cpp
std::uint64_t single_element(auto& q, std::uint64_t v) {
    if (q.push(v)) q.flush();          // publish only on success; do not add a flush on failure
    std::uint64_t sum = 0, out = 0;
    if (q.prefetch() == 0) return 0;   // nothing visible in the window
    while (q.pop(out)) sum += out;     // zero atomics
    q.release();                       // one release store returns the slots
    return sum;
}
```

`push` returning `false` means the ring is full; `pop` returning `false` means the window is exhausted.
Neither blocks. **This is the left end of the spectrum** — two atomic operations per element; use it only
for the occasional single element.

### 4.2 Batch write: `write` / `fill`

```cpp
std::size_t bulk_write(auto& q, const std::vector<Quote>& batch) {
    const std::size_t k = q.write(batch.data(), batch.size());  // copies in only, does not publish
    if (k != 0) q.flush();
    return k;                                                  // 0 means the ring is full
}

std::size_t bulk_fill(auto& q, const std::vector<Quote>& batch) {
    return q.fill(batch.data(), batch.size());                 // write + flush
}
```

`write` returns how many elements were actually written (`0..min(n, capacity)`): it may **partially
succeed** because the ring is full, so the caller has to advance its own cursor by the return value.
`fill` is `write + flush` merged; wherever the pattern is "accumulate a batch, then publish", calling
`fill` directly saves one call and one branch.

### 4.3 Batch read: `read` / `drain`

```cpp
std::size_t bulk_read(auto& q, std::vector<Quote>& dst) {
    if (q.prefetch() == 0) return 0;
    const std::size_t k = q.read(dst.data(), dst.size());      // never more than the open window
    q.release();
    return k;
}

std::size_t bulk_drain(auto& q, std::vector<Quote>& dst) {
    return q.drain(dst.data(), dst.size());                    // prefetch + read + release
}
```

`read` **does not open a window by itself**: it can only read the window that the previous `prefetch()`
opened, so on the hot path either call `prefetch` + `read` + `release` as a pair, or use the merged
version `drain` directly. `drain` pays only 1 `acquire load` + 1 `release store` per batch. Note that
`drain` still calls `release()` when the ring is empty, in order to preserve the equivalence
`drain == prefetch + read + release` (`release()` skips pointless repeated writes internally).

### 4.4 Zero-copy: `reserve` / `commit` + `peek` / `advance`

```cpp
void zero_copy(auto& q) {
    std::size_t n = 0;
    if (std::uint64_t* p = q.reserve(256, n); p != nullptr && n != 0) {
        for (std::size_t i = 0; i < n; ++i) p[i] = i;
        q.commit(n);            // confirm that n elements were written (does not publish)
        q.flush();
    }
    std::size_t m = 0;
    if (const std::uint64_t* r = q.peek(m); r != nullptr && m != 0) {
        std::uint64_t sum = 0;
        for (std::size_t i = 0; i < m; ++i) sum += r[i];
        q.advance(m);           // advance the read cursor (does not return space)
        q.release();
        (void)sum;
    }
}
```

The zero-copy path is available only for `trivially copyable` `T` (a `requires` constraint; non-trivial
types must go through the construct/destruct path of `push` / `write`). Two hard rules:

- The returned range **never crosses the end of the buffer**, and its length is returned through the
  out-parameter `n` / `m`. Wrap-around only makes one round trip shorter; it never splits into two
  copies of murky semantics.
- `commit(k)` must pair with the preceding `reserve()`, and one `reserve` may be committed only once;
  `advance(k)` likewise pairs with `peek()`. A `k` larger than the reserved/opened length fails an
  assertion in debug builds (no overhead under `NDEBUG`).

### 4.5 Close semantics

```cpp
// when the producer thread finishes: flush + set kProducerClosed (one release store)
void producer_finish(auto& q) {
    q.close();
}

// the consumer's exit condition: no visible data, and the producer has finished
bool consumer_should_stop(auto& q) {
    if (q.prefetch() != 0) return false;   // there is still data: take it first
    return q.producer_closed();            // drained + producer finished
}

// when the consumer finishes (optional): tell the producer "I will not take any more data"
void consumer_finish(auto& q) {
    q.close_from_consumer();
}
```

| Method | Meaning |
| --- | --- |
| `close()` | The producer is done: `flush()` first, then set `kProducerClosed`. Idempotent; the flag only goes up |
| `producer_closed()` | The consumer uses it to decide when it is safe to exit |
| `close_from_consumer()` | The consumer is done: set `kConsumerClosed` (without touching the data path) |
| `consumer_closed()` | The producer uses it to decide when to give up producing |

The two flags are independent of each other and do not imply "the data has been drained" either — after
`close()` the consumer can still take out all the remaining data (the `flush` inside `close()` guarantees
that).

## 5. Configuration and sizing

### 5.1 Hard constraints

| Constraint | Explanation |
| --- | --- |
| `N` must be a power of two (at least 2) | The ring indexes slots with a mask, so this is a hard requirement; a non-conforming `N` fails a compile-time `static_assert`. For an arbitrary request, compute it with `spate_round_up(n)` |
| `capacity >= 4 * batch` | Otherwise the producer keeps hitting a full ring and throughput collapses (see 5.3) |
| `T` must be nothrow destructible and nothrow move constructible | compile-time `static_assert` |
| The object uses a 64 B-aligned heap buffer and is itself `alignas(SPSC_SPATE_SEPARATION)` | 128 B by default (x86-64 / aarch64 / ppc64), 256 B on s390x, 64 B elsewhere; override with `-DSPSC_SPATE_SEPARATION=<n>` |
| `SPSC_SPATE_NOINLINE` | Overrides the `noinline` attribute of the cold path `refill()` (by default it is chosen per compiler) |

### 5.2 Recommended starting point

| Parameter | Recommendation | Rationale |
| --- | --- | --- |
| `capacity` | **4096** | `cap` only enters the throughput plateau from 1024 on; 4096 leaves room for 8–16 batches of 256–512 |
| `batch` | **256–512** | the minimum of the batch sweep sits at 256 (1.05 ns/element) |
| Element size | `<= 64 B` gives the best return | at 128 B the zero-copy benefit shrinks to 1.15–1.38× |
| Threads | pin the two ends to different physical cores | on the same core or on SMT sibling cores the results are completely different |

### 5.3 Measured: batch size (`u64`, `cap=4096`, ns/element)

| batch | **spate** | LFQueue_batch | rigtorp(-emu) | moodycamel(-emu) |
| --- | --- | --- | --- | --- |
| 1 | 46.5 | 49.1 | 10.1 | 12.9 |
| 2 | 20.0 | 27.2 | 13.6 | 8.12 |
| 4 | 9.37 | 17.5 | 26.6 | 20.5 |
| 8 | 5.26 | 9.37 | 16.9 | 9.71 |
| 16 | 3.14 | 7.93 | 15.0 | 7.37 |
| 32 | 3.05 | 3.02 | 13.6 | 8.95 |
| 64 | 1.60 | 2.00 | 14.8 | 9.15 |
| 128 | 1.37 | 1.51 | 16.7 | 9.52 |
| 256 | **1.05** | 1.03 | 16.5 | 7.70 |
| 512 | 1.39 | **0.885** | 14.4 | 10.8 |

- `rigtorp` / `moodycamel` have no batch API, so here an element-at-a-time loop **emulates** batching
  (suffix `-emu`); they are therefore handicapped in this table by construction. This table is about
  "the shape of spate's own curve", not a selection comparison.
- `batch <= 32` is not recommended: each element still pays 3 ns or more. `batch in {256, 512}` is the
  plateau.
- In the 512 column spate trails LFQueue SPSCQueueBatch (a true batch interface): for that column the
  `prod_full` counter rises from 51 thousand in the 256 column to 2.07 million, which shows that
  `cap=4096` holds only 8 batches of 512 and the producer is already hitting a full ring frequently.
  Either lower the batch, or raise `cap` to `>= 4 * batch`.

### 5.5 How big should one batch be

The lower bound of `batch` is set by the crossover point between "fixed cost per batch / variable cost
per element": on the curve there is still a step from 32 to 64 (3.05 → 1.60 ns/element), and choosing
256–512 is what amortizes the two fixed atomic operations fully into the noise. The upper bound is set by
the latency requirement — the larger the batch, the longer the consumer waits before it sees the first
element, and the more likely a burst in which "a whole batch becomes visible at once" is in the queue.
If you need low tail latency, drop `batch` to 64 and accept 1.6 ns/element.

### 5.6 Latest measurements (this machine, 2026-12)

Medians of 3 runs × 5 repetitions, 8-core 2.394 GHz Windows/MinGW, `spate<T, N>` only:

| Case | Result |
| --- | --- |
| Bulk `u64`, batch 1 / 8 / 64 / 256 / 512 | 37.9 / 4.50 / 1.90 / 0.94 / 0.84 ns per element |
| Bulk copy, `u64` / 64 B / 128 B (batch 256) | 0.93 / 13.2 / 27.2 ns per element |
| Zero-copy, `u64` / 64 B / 128 B (batch 256) | 0.52 / 11.2 / 15.0 ns per element |
| Bulk `write`+`read` vs element `push`+`pop` | 0.36 vs 2.80 (`u64`), 3.13 vs 8.78 (64 B), 11.2 vs 17.4 ns (128 B) |
| Single-element round trip | 270 ns |
| Construction, 4 KB / 256 KB / 512 KB ring | 2.5 / 2.7 / 2.8 ns (zero-filling removed: −95 ~ −99.98%) |
| `flush()` guard, idle producer | 163 M vs 67 M consumer polls/s (+144%) |
| `release` vs `release_lazy(cap/2)`, consumer 64 / producer 256 | 487 vs 799 Mops/s |

The last three rows come from targeted probes (`bench/compare_paths.cpp` and a pinned flush probe)
rather than `spate_gbench`: they cover what the batch suite does not exercise.

## 6. When not to use it

This library is a single-goal, **throughput-first** design. In the scenarios below it performs worse than
plain alternatives; that is an explicit design trade-off:

| Scenario | Measured | Conclusion |
| --- | --- | --- |
| Single-element ping-pong (request/response, one round trip per round) | 250.6 ns/round trip (rigtorp 210.7, moodycamel 219.2, LFQueue 315.5) | 14–19% behind, **no advantage**. Using it only pays for an extra layer of batch bookkeeping |
| A loop with `batch = 1` | 46.5 ns/element, moodycamel 12.9 in the same column (about 3.6× apart) | one `flush` per element, i.e. degraded to element-at-a-time publication, the worst possible usage |
| Multiple producers / multiple consumers | — | this is an SPSC queue; the protocol does not support it |
| Need blocking semantics (wait when full, wait when empty) | — | every API is non-blocking; the waiting policy is up to the caller |
| Need unbounded growth | — | the capacity is fixed; a full ring means `false` / `0` |
| Need shared ownership (each end holds its own handle, whoever leaves last destroys) | — | a single object, no reference counting; the object must outlive both threads |
| Need to pick the queue implementation at run time | — | no virtual functions, no `std::function`: that is the precondition for its zero atomics |

In one sentence: **if you poll element by element in one thread and every element must be seen by the
other side immediately, do not use `spsc::spate`.**

## 7. Known pitfalls

### 7.1 Do not "add one more flush" after a failed write

`push` / `write` returning 0 or `false` means the ring is full; at that point `flush()` has nothing to
publish. The default guard (`SPSC_SPATE_GUARD_REDUNDANT_FLUSH=1`) skips the store, but the call is
still wasted work; the unguarded variant performs a release store to `tail_` — exactly the cache line
the consumer is polling. A wasted flush only takes that line back from the consumer. Measured (element-at-a-time
loop): **37 ns → 55 ns/element, a 35% degradation**.

```cpp
// wrong
if (!q.push(v)) { q.flush(); }      // flushes tail_ for nothing
// right
if (q.push(v)) { q.flush(); }       // publish only when something was really written
```

### 7.2 `push` / `write` do not publish, `pop` / `read` do not return

Two symmetric "do nots":

- Not calling `flush()` after writing: the data stays behind the producer's private cursor and the
  consumer's `prefetch()` sees 0. This is a feature, not a bug — it is what lets you publish a whole
  batch at once.
- Not calling `release()` after reading: the slots are not returned to the producer, and the producer
  eventually stops at "ring full". This is a feature too — it lets you consume a whole batch and then
  return it in one go.

`reserve` / `commit` and `peek` / `advance` are likewise half-finished products that "do not publish /
do not return": after `commit` you still need `flush()`, and after `advance` you still need `release()`.

### 7.3 The window is a snapshot; new data needs a new window

`prefetch()` copies `tail_` into the consumer's private window `cwindow_`. No matter how many more
batches the producer `flush()`es afterwards, the current window never grows; `pop` / `read` compare only
against this snapshot. To see new data within the current batch, you can only call `prefetch()` again
(or call `drain` once more). Caching the return value of `prefetch` and reusing it across loop iterations
is the most common cause of "the data is clearly there but cannot be read".

### 7.4 The object must outlive both threads

There is no shared ownership and no reference counting — that is the price it pays for getting the
per-element atomic operations down to 0. Destroy the object only after both threads have `join()`ed;
wrapping it in a `std::shared_ptr` is also possible, but that only moves lifetime management outside the
queue, it is not a property of the queue.

### 7.5 Other pitfalls

| Pitfall | Explanation |
| --- | --- |
| `N` below 2 or not a power of two | the `static_assert` in the class fires: the ring needs a power-of-two size of at least 2, and N = 1 cannot distinguish "empty" from "full" |
| Mixing the methods of the two ends | calling `prefetch` / `release` on the producer thread, or `flush` / `push` on the consumer thread, is UB (a non-atomic data race) |
| Zero-copy out of bounds | the `k` in `commit(k)` must not exceed the length returned by `reserve`; the same holds for `advance(k)`. It asserts in debug and silently corrupts the protocol in release |
| `size_approx()` is not a length | it reads both shared cursors with `relaxed` and is for observation only (logging/monitoring); it must not be used for correctness decisions |
| `empty()` / `available()` are consumer-side concepts | they read the consumer's private window; calling them from the producer is meaningless |
| No zero-copy for non-trivial types | `reserve` / `peek` carry `requires std::is_trivially_copyable_v<T>`; to construct/destruct objects in bulk through a borrowed pointer, use `push` / `write` |
| A single-element `push` also goes through `refill` | pushing again on a full ring enters the cold path and reads `head_` once (`noinline`); do not put it in a tight branch of the hot loop |

## 8. Correctness guarantees

Two layers of evidence, from formal semantics down to behavioral assertions.

### 8.1 GenMC formal verification

The protocol itself is verified with [GenMC](https://plv.mpi-sws.org/genmc/) (v0.20.0, RC11 memory
model, exhaustive exploration of the execution space):

| Model | Configuration | Result |
| --- | --- | --- |
| Main protocol (`push`/`flush`/`prefetch`/`pop`/`release`, three cursors) | 12 combinations of `CAP × ROUNDS × BATCH`, 1,164 executions in total | `No errors` |
| Main protocol, spin-hardened (forces all operations to succeed, exploring more interleavings) | 2 combinations, 57,256 executions in total | `No errors` |
| 6 scenarios dedicated to the invariants (invisible before flush / window snapshot / no overwrite / reusable after release / no loss / no race) | 12 scenarios | `No errors` |
| Batch and zero-copy extensions (`write`/`read`/`drain`, `reserve`/`commit`/`peek`/`advance`, wrap-around indexing, not crossing the end) | 6 combinations, 7,397 executions in total | `No errors` |

Negative controls show that the model does have detection power: turning any `release` / `acquire` into
`relaxed`, deleting the `flush()`, or letting `reserve`/`peek` not truncate at the end of the buffer makes
GenMC report `Non-atomic race` or an assertion violation. All 7 injected defects are detected.

Details:

 - [`formal/genmc/README.md`](formal/genmc/README.md) — the protocol model, the paper proof of the six invariants, the case matrices (including the batch and zero-copy paths) and the negative controls

### 8.2 GoogleTest: 83 test cases

`test/spate_gtest_api.cpp` is grouped by public API (Capacity / Visibility / Bounds / Wrap / Bulk /
ZeroCopy / Lifetime / Close / Observer / Randomized / Threaded): 12 suites, 83 test cases, and four
classes of invariants are each asserted by their own cases:

| Invariant | How it is asserted |
| --- | --- |
| I1 data is invisible to the consumer before `flush` | `prefetch() == 0` after `push`/`write`/`reserve+commit` |
| I2 `prefetch` opens a snapshot | further `flush`es by the producer do not grow an already opened window |
| I3 the producer can only reuse slots after `release` | `prefetch`/`pop` themselves do not return space |
| I4 unflushed data is unreadable at any moment | includes "appending writes while a window is already open" |

## 9. Build, test, and benchmarks

```sh
# install the header-only library (writes dist/include/spsc/spate.hpp)
xmake install -o dist

# the 83 API correctness cases (on the order of 0.1 s); `xmake run` builds on demand
xmake run spate_gtest

# seven benchmark groups, filtered as needed (benchmarks stay out of the default build)
xmake run spate_gbench --benchmark_filter=Bulk
xmake run spate_gbench --benchmark_filter='ZC/|Rtt/'
xmake run spate_gbench --benchmark_filter=Cap

# the multi-dimension cross-library suite behind bench/results_dimensions*.csv
xmake run spate_dimensions

# the two runnable examples
xmake run spate_quickstart
xmake run spate_patterns
```

`spate_dimensions` is Windows-only: it picks and pins cores through `GetLogicalProcessorInformationEx`.
Everything else builds on any platform the toolchain supports.

`spate_paths` covers two paths `spate_gbench` does not: bulk `write`/`read` vs element-wise
`push`/`pop`, and `release` vs `release_lazy`. Run `xmake run spate_paths` (copy path) or
`xmake run spate_paths lazy` (publication rate).

The seven angles of the benchmark (one `BENCHMARK` group each, selectable by prefix with
`--benchmark_filter`):

| Group | What it sweeps | Configuration |
| --- | --- | --- |
| `Bulk/` | batch size 1–512 | `u64`, `cap=4096` |
| `Elems/` | element size `u8`/`u64`/32 B/64 B/128 B | `batch in {64, 256}` |
| `ZC/` | zero-copy vs `write`/`read` | `u64`/64 B/128 B, `batch in {64, 256}` |
| `Rtt/` | single-element ping-pong round trip | `u64`, `cap=4096` |
| `Mismatch/` | fast producer, slow consumer (busy-wait injected on the consumer side) | 0/40/160 reference cycles per element |
| `Stability/` | variance across windows with the same configuration | 5 repetitions |

Five build details:

1. **gtest / benchmark are optional dependencies.** If `has_package("gtest")` / `has_package("benchmark")`
   is false, `xmake.lua` skips the `spate_gtest` / `spate_gbench` targets; the library itself and
   `spate_dimensions` (no third-party include) still build. Install them with `xmake require gtest benchmark`,
   or point xmake at a system-wide gtest/benchmark for your toolchain.
2. **Only the header is installed.** The test and benchmark binaries set `set_default(false)`: they are
   built when named explicitly (or on demand by `xmake run`) and never end up in `xmake install`.
3. If xmake cannot detect a toolchain on its own (for example MinGW installed outside `PATH`), configure
   one explicitly: `xmake f --toolchain=mingw --mingw=<mingw-root>`.
4. The fairness conventions of the benchmark are written in the header of `bench/spate_gbench.cpp`: the
   two end threads are reused across iterations, the window boundary uses a gen-counter handshake of
   `release`/`acquire` (thread creation is not counted), three threads are pinned to three different
   physical cores, and every benchmark first runs a 4096-element verification window (the
   `verify_errors` counter). Opponents without a batch API emulate batching with an element-at-a-time
   loop and are marked `-emu`.
5. The examples print through C++23 `<print>`. With libstdc++ (GCC/MinGW) the terminal backend lives in
   `libstdc++exp`, so `xmake.lua` adds `-lstdc++exp` on Windows and Linux; libc++ on macOS needs no extra
   flag. If you compile by hand with GCC, add `-lstdc++exp` to the link line.

### Platform and compiler support

| Item | Support |
| --- | --- |
| Compilers | GCC, Clang and MSVC in C++23 mode (the header uses `std::bit_ceil`, `std::assume_aligned`, `requires` clauses and `std::construct_at`) |
| CI | Linux g++ / clang++, macOS clang++, Windows MSVC |
| Architectures | x86-64 / arm64 / ppc64 use 128 B separation, s390x 256 B, anything else 64 B; override with `-DSPSC_SPATE_SEPARATION=<bytes>` |
| Cold path | `refill()` is `noinline`; override the attribute with `-DSPSC_SPATE_NOINLINE=<attr>` before including the header |
| Alignment | the buffer is embedded in the object, aligned to `max(alignof(T), 64)`; the object itself is `alignas(SPSC_SPATE_SEPARATION)` |

## 10. Data sources and measurement conditions

Every number in this document has a source; there are no estimates:

| Number | Source |
| --- | --- |
| the 0.17 ns / 3.9 ns cost breakdown, `+35%` (37→55 ns), `cap=256` 2.6–4.4 ns, `cap=4096` ~0.6 ns, zero-copy 1.9×/1.5×/1.2× | measurements recorded in the header comment of `include/spsc/spate.hpp` |
| all tables in 5.3 / section 2 (Bulk, ZC, Rtt) | `bench/spate_gbench.cpp` (commands below), `manual_time`, `min_time=0.15 s` per group, taking the `ns_per_elem` / `ns_per_rtt` reported by gbench |
| cross-check of every table on the multi-dimension suite | `bench/results_dimensions.csv` (4-round medians) and `bench/results_dimensions_raw.csv` (per-round values), both from `bench/compare_dimensions.cpp` |
| GenMC execution counts | the case matrices in `formal/genmc/README.md` |
| 83 test cases / 12 suites | the actual output of `xmake run spate_gtest` (`83 tests from 11 test suites ran`, `[  PASSED  ] 83 tests`); on Linux/macOS it is 85, adding the two out-of-bounds death tests |

```sh
xmake run spate_gbench --benchmark_filter=Bulk
xmake run spate_gbench --benchmark_filter='Rtt/|ZC/'
```

A note on reading the numbers: repeated runs of the same configuration scatter noticeably (the
`Stability/` group exists to quantify that). **Look at trends, at orders of magnitude, at knee points;
do not compare absolute values across machines.** On a new machine, run `Stability/` and `Rtt/` first,
then decide your own `capacity` / `batch`.

## 11. API overview

### Producer (the single thread)

| Method | Returns | Notes |
| --- | --- | --- |
| `spate()` | — | capacity is the template parameter `N`; the buffer is embedded in the object, no heap allocation |
| `bool push(const T&)` / `bool push(T&&)` | whether it was written | does not publish; returns `false` when the ring is full |
| `size_type write(const T* src, size_type n)` | number actually written | does not publish; may partially succeed |
| `size_type fill(const T* src, size_type n)` | number actually written | `write + flush` |
| `T* reserve(size_type n, size_type& out_n)` | start address of a writable range | trivially copyable only; never crosses the end; `out_n <= n` |
| `void commit(size_type k)` | — | confirms that `k` elements were written; does not publish; pairs with `reserve` |
| `void flush()` | — | one release store that publishes everything written before it; skipped when the producer cursor has not moved |
| `void close()` | — | `flush` + set `kProducerClosed` |
| `size_type pending()` | written but unpublished count | for observation |

### Consumer (the other thread)

| Method | Returns | Notes |
| --- | --- | --- |
| `size_type prefetch()` | how many can be read this time | one acquire load opens the window |
| `bool pop(T& out)` | whether one element was taken | zero atomics; returns `false` when the window is exhausted |
| `size_type read(T* dst, size_type n)` | number actually read | never more than the opened window; does not open a window by itself |
| `size_type drain(T* dst, size_type n)` | number actually read | `prefetch + read + release` |
| `const T* peek(size_type& out_n)` | start address of a readable range | trivially copyable only; opens a window on demand; never crosses the end |
| `void advance(size_type k)` | — | advances the read cursor; does not return space; pairs with `peek` |
| `void release()` | — | one release store that returns the consumed slots; skipped when the cursor has not moved |
| `void release_lazy(size_type threshold)` | — | release only when `threshold` elements have accumulated, or the window is empty; `0` is equivalent to `release()` |
| `void close_from_consumer()` | — | sets `kConsumerClosed` |

### Shared queries

| Method | Notes |
| --- | --- |
| `capacity()` | the compile-time capacity `N` |
| `empty()` / `available()` | consumer-side window state |
| `size_approx()` | rough length, observation only, not for correctness |
| `producer_closed()` / `consumer_closed()` | close flags (read with `acquire`) |
| `spate_round_up(n)` | `constexpr`: rounds any n up to the smallest power of two (returns 2 for `< 2`), usable at compile time |
| `spate_valid_capacity(n)` | `constexpr` predicate: `n >= 2` and a power of two |

---

## 12. Integration

`spsc::spate` is one header and has no dependencies; there is nothing to link against.

### Copy the header

Put `include/spsc/spate.hpp` anywhere on your include path and compile with C++23:

```sh
g++ -std=c++23 -O2 -Iinclude main.cpp -o app
```

### CMake

Install the package once, then consume the exported target:

```sh
cmake -S . -B build && cmake --install build --prefix /your/prefix
```

```cmake
find_package(spate CONFIG REQUIRED)
target_link_libraries(app PRIVATE spate::spate)
```

If you prefer vendoring, an `INTERFACE` target works the same way:

```cmake
add_library(spate INTERFACE)
target_include_directories(spate INTERFACE third_party/spate/include)
target_compile_features(spate INTERFACE cxx_std_23)
target_link_libraries(app PRIVATE spate)
```

### xmake

```lua
add_includedirs("third_party/spate/include")   -- or dist/include after `xmake install -o dist`
```

### Install

```sh
xmake install -o dist      # writes dist/include/spsc/spate.hpp
```

**Requirements**: C++23 (`std::bit_ceil`, `std::assume_aligned`, `requires` clauses, `std::construct_at`). The examples also use `<print>`; with GCC link with `-lstdc++exp`.
Tests need GoogleTest and the benchmarks need Google Benchmark; both are optional and never required by
the library itself.

## 13. License

MIT — see [LICENSE](LICENSE).

The benchmarks link against third-party queues vendored under [`third_party/`](third_party/); their
licenses are reproduced there, and [`third_party/PATCHES.md`](third_party/PATCHES.md) records the one
change made to them.

## Appendix: Relation to other SPSC queues

The benchmarks compare against three widely used SPSC queues:

| Library | Publication strategy | Batch API | Relation to this library |
| --- | --- | --- | --- |
| `rigtorp/SPSCQueue` | immediate per-element publication | none | better single-element latency (210.7 vs 250.6 ns/round trip); loses in batch scenarios |
| `moodycamel/ReaderWriterQueue` | immediate per-element publication (lock-free but spinning) | none | as above; noticeably faster at `batch=1` (12.9 vs 46.5 ns/element) |
| `LFQueue SPSCQueue` | immediate per-element publication | none | 315.5 ns round trip; its batch version is slower still (436.1 ns, the slowest here) |
| `LFQueue SPSCQueueBatch` | true batch (`publish_batch`) | yes | the only opponent that publishes "at the same frequency"; at `batch in {256, 512}` it and this library trade wins |

**Conclusion**: batching is not unique to this library; the trade-off here is **making it the only
usage** — there is no "fast path" branch that publishes element by element, and therefore none of the
nondeterminism and extra state that a branch brings. The cost is that at `batch = 1` it is the slowest
of them all (see section 6).
