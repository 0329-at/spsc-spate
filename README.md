[简体中文](README.zh-CN.md) | English

# spsc::spate

A throughput-first **bounded SPSC ring queue**: a single object, a single header, zero dependencies,
lock-free and wait-free. It applies ypipe-style batch flush / prefetch to a fixed-capacity ring, so that
**the cost of cross-core synchronization is amortized from per-element to per-batch**.

```cpp
// sketch: Msg's definition, the batch construction and consume() are omitted
#include <spsc/spate.hpp>

spsc::spate<Msg> q(4096);   // one object, on the stack or on the heap

// producer thread
for (auto& m : batch) q.push(m);   // 0 atomics
q.flush();                         // 1 release store

// consumer thread
if (q.prefetch() > 0) {            // 1 acquire load opens the window
    Msg m;
    while (q.pop(m)) consume(m);   // 0 atomics
    q.release();                   // 1 release store
}
```

| Property | Value |
| --- | --- |
| Topology | SPSC (strictly one reader, one writer) |
| Capacity | Bounded; the requested value is rounded up to the smallest power of two (minimum 2) |
| Blocking semantics | None: failure returns `false` / `0`; it neither spins nor blocks |
| Dependency | **C++23** (`set_languages("cxx23")`) |
| Files | Only `include/spsc/spate.hpp` |
| Ownership | No shared ownership: the object must outlive both threads |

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

---

## 1. What is this

`spsc::spate` is a C++ port of the design of [yring](https://crates.io/crates/yring) (Rust): it applies
ZeroMQ's ypipe idea — **publish in batches, return in batches** — to a fixed-capacity ring. It does not
aim for the lowest latency of a single operation, but for **throughput**: one thread pushes data across
as fast as it can, the other takes it out as fast as it can.

The design has exactly one core decision: **each end keeps a private cursor, and the two ends touch the
shared atomic variables only at batch boundaries.**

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
`include/spsc/spate.hpp`, i7-4700MQ):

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
into the ring and the consumer read straight from it. Measured on this machine (`ZC/*`, ns/element):

| Element type | batch | Zero-copy | Copy | Speedup |
| --- | --- | --- | --- | --- |
| `u64` (8 B) | 64 | 1.18 | 1.61 | 1.37× |
| `u64` (8 B) | 256 | 0.70 | 1.02 | 1.46× |
| 64 B | 64 | 12.05 | 13.99 | 1.16× |
| 64 B | 256 | 12.40 | 16.62 | 1.34× |
| 128 B | 64 | 15.60 | 21.51 | 1.38× |
| 128 B | 256 | 25.50 | 29.36 | 1.15× |

> The same group of experiments recorded in the header comment (i7-4700MQ) gives 1.9× for `u64`, 1.5×
> for 64 B and 1.2× for 128 B. The magnitude and the direction agree; absolute values vary with the machine.

## 3. Quick start

Put `include/` on the header search path, then compile the file below (`-I include`, C++23):

```cpp
// quickstart.cpp — produce one million u64 values; the consumer only counts them
#include <spsc/spate.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

int main() {
    constexpr std::size_t kCap = 4096;    // rounded up to a power of two; >= 4 * batch is recommended
    constexpr std::size_t kBatch = 256;
    constexpr std::uint64_t kTotal = 1'000'000;

    spsc::spate<std::uint64_t> q(kCap);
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

    std::printf("received = %llu\n", static_cast<unsigned long long>(received));
    return received == kTotal ? 0 : 1;
}
```

Three ordering requirements; getting them wrong means UB or a dead wait:

1. **`close()` is called by the producer thread after the last batch has been written** (internally it
   calls `flush()` first and only then sets the flag).
2. **The consumer exits via `producer_closed()`**: the flag may only be checked once `prefetch() == 0`.
   Because the flag is set only after the `flush`, seeing the flag means the data is guaranteed to be visible.
3. **Destroy the queue object only after both sides have `join()`ed.**

## 4. Five usage forms

The snippets below are each independently compilable. They assume `Quote` is a message type of your own
(of the form `struct Quote { std::uint64_t ts; double px; };`).

### 4.1 Single element: `push` / `flush` + `prefetch` / `pop` / `release`

```cpp
std::uint64_t single_element(spsc::spate<std::uint64_t>& q, std::uint64_t v) {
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
std::size_t bulk_write(spsc::spate<Quote>& q, const std::vector<Quote>& batch) {
    const std::size_t k = q.write(batch.data(), batch.size());  // copies in only, does not publish
    if (k != 0) q.flush();
    return k;                                                  // 0 means the ring is full
}

std::size_t bulk_fill(spsc::spate<Quote>& q, const std::vector<Quote>& batch) {
    return q.fill(batch.data(), batch.size());                 // write + flush
}
```

`write` returns how many elements were actually written (`0..min(n, capacity)`): it may **partially
succeed** because the ring is full, so the caller has to advance its own cursor by the return value.
`fill` is `write + flush` merged; wherever the pattern is "accumulate a batch, then publish", calling
`fill` directly saves one call and one branch.

### 4.3 Batch read: `read` / `drain`

```cpp
std::size_t bulk_read(spsc::spate<Quote>& q, std::vector<Quote>& dst) {
    if (q.prefetch() == 0) return 0;
    const std::size_t k = q.read(dst.data(), dst.size());      // never more than the open window
    q.release();
    return k;
}

std::size_t bulk_drain(spsc::spate<Quote>& q, std::vector<Quote>& dst) {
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
void zero_copy(spsc::spate<std::uint64_t>& q) {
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
void producer_finish(spsc::spate<Quote>& q) {
    q.close();
}

// the consumer's exit condition: no visible data, and the producer has finished
bool consumer_should_stop(spsc::spate<Quote>& q) {
    if (q.prefetch() != 0) return false;   // there is still data: take it first
    return q.producer_closed();            // drained + producer finished
}

// when the consumer finishes (optional): tell the producer "I will not take any more data"
void consumer_finish(spsc::spate<Quote>& q) {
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
| The capacity may be any value | It is automatically rounded up by `std::bit_ceil` to the smallest power of two (minimum 2); query the actual capacity with `capacity()`. It throws `std::length_error` only when the value is too large to be rounded up |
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

### 5.4 Measured: capacity (`u64`, `batch=64`, ns/element)

| capacity | **spate** | LFQueue_batch | moodycamel(-emu) | rigtorp(-emu) |
| --- | --- | --- | --- | --- |
| 16 | 13.6 | 15.3 | 17.1 | 24.6 |
| 64 | 4.94 | 6.47 | 12.4 | 19.4 |
| 256 | 3.72 | 2.02 | 11.4 | 15.1 |
| 1024 | 1.84 | 2.49 | 9.15 | 14.9 |
| 4096 | 1.89 | 1.87 | 8.32 | 14.8 |
| 16384 | 1.85 | 2.31 | 8.37 | 13.2 |

`cap` is basically flat from 1024 on (1.8–1.9 ns); anything larger only adds cache footprint and
producer latency and no longer raises throughput. On the other machine recorded in the header comment
(i7-4700MQ): with `cap=4096` and `batch 256–512` it reaches ~0.6 ns/element, whereas with `cap=256`
any batch is above 2.6 ns (2.6–4.4 ns). **The trend agrees with the table here; the absolute values are
one level apart.**

### 5.5 How big should one batch be

The lower bound of `batch` is set by the crossover point between "fixed cost per batch / variable cost
per element": on the curve there is still a step from 32 to 64 (3.05 → 1.60 ns/element), and choosing
256–512 is what amortizes the two fixed atomic operations fully into the noise. The upper bound is set by
the latency requirement — the larger the batch, the longer the consumer waits before it sees the first
element, and the more likely a burst in which "a whole batch becomes visible at once" is in the queue.
If you need low tail latency, drop `batch` to 64 and accept 1.6 ns/element.

## 6. When not to use it

This library is a single-goal, **throughput-first** design. In the scenarios below it performs worse than
plain alternatives; that is an explicit design trade-off:

| Scenario | Measured | Conclusion |
| --- | --- | --- |
| Single-element ping-pong (request/response, one round trip per round) | 250.6 ns/round trip (rigtorp 210.7, moodycamel 219.2, LFQueue 315.5) | 14–19% behind, **no advantage**. Using it only pays for an extra layer of batch bookkeeping |
| A loop with `batch = 1` | 46.5 ns/element, moodycamel 12.9 in the same column (about 3.6× apart) | one `flush` per element, i.e. degraded to element-at-a-time publication, the worst possible usage |
| Very small capacity (`cap = 16`) | 13.6 ns/element (1.9 with `cap=4096` under the same conditions) | the producer keeps hitting a full ring and the batch amortization is eaten up |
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
publish, yet it **still performs a release store to `tail_`** — exactly the cache line the consumer is
polling. A wasted flush only takes that line back from the consumer. Measured (element-at-a-time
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
| Capacity 1 | throws on construction: with capacity 1 you cannot distinguish "empty" from "full" |
| Mixing the methods of the two ends | calling `prefetch` / `release` on the producer thread, or `flush` / `push` on the consumer thread, is UB (a non-atomic data race) |
| Zero-copy out of bounds | the `k` in `commit(k)` must not exceed the length returned by `reserve`; the same holds for `advance(k)`. It asserts in debug and silently corrupts the protocol in release |
| `size_approx()` is not a length | it reads both shared cursors with `relaxed` and is for observation only (logging/monitoring); it must not be used for correctness decisions |
| `empty()` / `available()` are consumer-side concepts | they read the consumer's private window; calling them from the producer is meaningless |
| No zero-copy for non-trivial types | `reserve` / `peek` carry `requires std::is_trivially_copyable_v<T>`; to construct/destruct objects in bulk through a borrowed pointer, use `push` / `write` |
| A single-element `push` also goes through `refill` | pushing again on a full ring enters the cold path and reads `head_` once (`noinline`); do not put it in a tight branch of the hot loop |

## 8. Correctness guarantees

Three layers of evidence, from formal semantics down to low-level assertions.

### 8.1 GenMC formal verification

The protocol itself is verified with [GenMC](https://plv.mpi-sws.org/genmc/) (v0.20.0, RC11 memory
model, exhaustive exploration of the execution space):

| Model | Configuration | Result |
| --- | --- | --- |
| Main protocol (`push`/`flush`/`prefetch`/`pop`/`release`, three cursors) | 12 combinations of `CAP × ROUNDS × BATCH`, 1,164 executions in total | `No errors` |
| Main protocol, spin-hardened (forces all operations to succeed, exploring more interleavings) | 2 combinations, 57,256 executions in total | `No errors` |
| 6 scenarios dedicated to the invariants (invisible before flush / window snapshot / no overwrite / reusable after release / no loss / no race) | 12 scenarios | `No errors` |
| Batch and zero-copy extensions (`write`/`read`/`drain`, `reserve`/`commit`/`peek`/`advance`, wrap-around indexing, not crossing the end) | 6 combinations, 7,397 executions in total | `No errors` |

Counterexample engineering proves that the model does have detection power — turn any `release` /
`acquire` into `relaxed`, delete the `flush()`, or let `reserve`/`peek` not truncate at the end of the
buffer, and GenMC immediately reports `Non-atomic race` or an assertion failure: all 7 injected defects
were detected.

Details and raw logs:

- [`formal/genmc/README.md`](formal/genmc/README.md) — main protocol, including the paper proof of the six invariants and the GenMC evidence
- [`formal/genmc/README_bulk.md`](formal/genmc/README_bulk.md) — batch/zero-copy extensions, including the counterexample that "wrap-around truncation is a precondition of correctness"

Real bugs this verification has caught in the past: a batch `memcpy` that did not truncate at the end of
the buffer — the single-element path was unaffected, neither the smoke test nor the two-thread stress
test caught it, and only randomized differential testing and the GenMC model exposed it.

### 8.2 GoogleTest: 83 test cases

`test/spate_gtest_api.cpp` is grouped by public API (Capacity / Visibility / Bounds / Wrap / Bulk /
ZeroCopy / Lifetime / Close / Observer / Randomized / Threaded): 11 suites, 83 test cases, and four
classes of invariants are each asserted by their own cases:

| Invariant | How it is asserted |
| --- | --- |
| I1 data is invisible to the consumer before `flush` | `prefetch() == 0` after `push`/`write`/`reserve+commit` |
| I2 `prefetch` opens a snapshot | further `flush`es by the producer do not grow an already opened window |
| I3 the producer can only reuse slots after `release` | `prefetch`/`pop` themselves do not return space |
| I4 unflushed data is unreadable at any moment | includes "appending writes while a window is already open" |

### 8.3 Regression test: 400,103 assertions

`test/spate_test.cpp` is a differential regression that does not use an assertion framework: 7 groups of
functional cases (capacity admission / flush visibility / full-empty boundaries / wrap-around / bulk
transfer / lifetime / close) + zero-copy bulk + randomized differential testing with 2 seeds (against
`std::deque`, covering wrap-around and partial success) + 4 groups of two-thread high-volume runs (batch
1/8/64/1024, up to 2 million elements), printing `400103 checks, 0 failures`.

## 9. Build, test, and benchmarks

```sh
# build (three targets: gtest cases, regression test, benchmark)
xmake build -y spsc_spate_gtest spsc_spate_test spsc_spate_gbench

# the 83 API correctness cases (on the order of 0.1 s)
xmake run spsc_spate_gtest

# the 400,103-assertion regression (includes the two-thread stress run, also on the order of 0.1 s)
xmake run spsc_spate_test

# seven benchmark groups, filtered as needed
xmake run spsc_spate_gbench --benchmark_filter=Bulk
xmake run spsc_spate_gbench --benchmark_filter='ZC/|Rtt/'
xmake run spsc_spate_gbench --benchmark_filter=Cap
```

The seven angles of the benchmark (one `BENCHMARK` group each, selectable by prefix with
`--benchmark_filter`):

| Group | What it sweeps | Configuration |
| --- | --- | --- |
| `Bulk/` | batch size 1–512 | `u64`, `cap=4096` |
| `Elems/` | element size `u8`/`u64`/32 B/64 B/128 B | `batch in {64, 256}` |
| `Cap/` | capacity 16–16384 | `u64`, `batch=64` |
| `ZC/` | zero-copy vs `write`/`read` | `u64`/64 B/128 B, `batch in {64, 256}` |
| `Rtt/` | single-element ping-pong round trip | `u64`, `cap=4096` |
| `Mismatch/` | fast producer, slow consumer (busy-wait injected on the consumer side) | 0/40/160 reference cycles per element |
| `Stability/` | variance across windows with the same configuration | 5 repetitions |

Two build details:

1. **gtest / benchmark are optional dependencies.** If `has_package("gtest")` / `has_package("benchmark")`
   is false, `xmake.lua` simply skips the `spsc_spate_gtest` and `spsc_spate_gbench` targets — the
   library itself and `spsc_spate_test` still build and run. Install them with `xmake require gtest benchmark`
   (needs MSVC, or a system-wide gtest/benchmark for your toolchain).
2. The fairness conventions of the benchmark are written in the header of `bench/spate_gbench.cpp`: the
   two end threads are reused across iterations, the window boundary uses a gen-counter handshake of
   `release`/`acquire` (thread creation is not counted), three threads are pinned to three different
   physical cores, and every benchmark first runs a 4096-element verification window (the
   `verify_errors` counter). Opponents without a batch API emulate batching with an element-at-a-time
   loop and are marked `-emu`.

## 10. Data sources and measurement conditions

Every number in this document has a source; there are no estimates:

| Number | Source |
| --- | --- |
| the 0.17 ns / 3.9 ns cost breakdown, `+35%` (37→55 ns), `cap=256` 2.6–4.4 ns, `cap=4096` ~0.6 ns, zero-copy 1.9×/1.5×/1.2× | measurements recorded in the header comment of `include/spsc/spate.hpp` (i7-4700MQ) |
| all tables in 5.3 / 5.4 / section 2 (Bulk, Cap, ZC, Rtt) | `bench/spate_gbench.cpp` re-run on this machine when this document was written (commands below), `manual_time`, `min_time=0.15 s` per group, taking the `ns_per_elem` / `ns_per_rtt` reported by gbench |
| historical cross-checks (same magnitude, different absolute values) | `bench/results_dimensions.csv`, `bench/results_dimensions.csv` (the multi-dimension suite of `bench/compare_dimensions.cpp`, median of 4 rounds) |
| GenMC execution counts | the case matrices in `formal/genmc/README.md`, `formal/genmc/README_bulk.md` |
| 84 cases / 400,103 assertions | the actual output of `xmake run spsc_spate_gtest`, `xmake run spsc_spate_test` |

```sh
xmake run spsc_spate_gbench --benchmark_filter='Bulk/|Cap/'
xmake run spsc_spate_gbench --benchmark_filter='Rtt/|ZC/'
```

The measurement conditions on this machine (printed by `bench/spate_gbench.cpp`):
`Run on (8 X 2394 MHz CPU s)`, `logical_cpus=8 main_core=0 prod_core=2 cons_core=4`, i.e. 8 logical CPUs
with the three threads pinned to three different physical cores.

A note on reading the numbers: this machine has 2.4 GHz and 8 threads with only 6 MB of shared L3, so
repeated runs of the same configuration scatter noticeably (the `Stability/` group exists to quantify
that). **Look at trends, at orders of magnitude, at knee points; do not compare absolute values across
machines.** On a new machine, run `Stability/` and `Rtt/` first, then decide your own `capacity` /
`batch`.

## 11. API overview

### Producer (the single thread)

| Method | Returns | Notes |
| --- | --- | --- |
| `explicit spate(size_type capacity)` | — | the requested capacity is rounded up to a power of two (minimum 2); the actual value is in `capacity()` |
| `bool push(const T&)` / `bool push(T&&)` | whether it was written | does not publish; returns `false` when the ring is full |
| `size_type write(const T* src, size_type n)` | number actually written | does not publish; may partially succeed |
| `size_type fill(const T* src, size_type n)` | number actually written | `write + flush` |
| `T* reserve(size_type n, size_type& out_n)` | start address of a writable range | trivially copyable only; never crosses the end; `out_n <= n` |
| `void commit(size_type k)` | — | confirms that `k` elements were written; does not publish; pairs with `reserve` |
| `void flush()` | — | one release store that publishes everything written before it |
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
| `void close_from_consumer()` | — | sets `kConsumerClosed` |

### Shared queries

| Method | Notes |
| --- | --- |
| `capacity()` | the capacity given at construction |
| `empty()` / `available()` | consumer-side window state |
| `size_approx()` | rough length, observation only, not for correctness |
| `producer_closed()` / `consumer_closed()` | close flags (read with `acquire`) |
| `spate_round_up(n)` | `constexpr`: rounds any n up to the smallest power of two (returns 2 for `< 2`), usable at compile time |
| `spate_valid_capacity(n)` | `constexpr` predicate: `n >= 2` and a power of two |

---

## Appendix: Relation to other SPSC queues

The design is taken from the batch flush/prefetch protocol of [yring](https://crates.io/crates/yring)
(Rust), whose idea originates from ZeroMQ's ypipe. Compared with the opponents in the benchmarks here:

| Library | Publication strategy | Batch API | Relation to this library |
| --- | --- | --- | --- |
| `rigtorp/SPSCQueue` | immediate per-element publication | none | better single-element latency (210.7 vs 250.6 ns/round trip); loses in batch scenarios |
| `moodycamel/ReaderWriterQueue` | immediate per-element publication (lock-free but spinning) | none | as above; noticeably faster at `batch=1` (12.9 vs 46.5 ns/element) |
| `LFQueue SPSCQueue` | immediate per-element publication | none | 315.5 ns round trip; its batch version is worse (436.1 ns, the slowest of this round) |
| `LFQueue SPSCQueueBatch` | true batch (`publish_batch`) | yes | the only opponent that publishes "at the same frequency"; at `batch in {256, 512}` it and this library trade wins |

**Conclusion**: batching is not unique to this library; the trade-off here is **making it the only
usage** — there is no "fast path" branch that publishes element by element, and therefore none of the
nondeterminism and extra state that a branch brings. The cost is that at `batch = 1` it is the slowest
of them all (see section 6).