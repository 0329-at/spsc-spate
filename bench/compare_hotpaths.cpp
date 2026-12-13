// SPDX-License-Identifier: MIT
// 单线程与双线程 SPSC 吞吐基准，无第三方依赖。
//   g++ -std=c++23 -O3 -DNDEBUG -pthread -Iinclude bench/compare_hotpaths.cpp -o hotpaths
//   hotpaths [tiles_per_sample] [samples] [--threaded | --threaded-hot]
// 输出 CSV，单位为 ns/元素。--threaded 把序号生成和逐字校验计入计时；
// --threaded-hot 先单独严格校验，再计时重复热块。
#include <spsc/spate.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <latch>
#include <memory>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
#    include <windows.h>
#elif defined(__linux__)
#    include <pthread.h>
#    include <sched.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;
constexpr std::size_t kCapacity = 4096;
// 批次 72 能整除这块输入但不能整除环容量，可覆盖跨环尾的双段批量拷贝。
constexpr std::size_t kTile = 2304;
constexpr std::size_t kWarmupTiles = 8;
// 让两个线程落在不同物理核上；失败时保持调度器默认行为。
constexpr int kProducerCore = 2;
constexpr int kConsumerCore = 4;

void pin_this_thread(int core) noexcept {
#if defined(_WIN32)
    if (SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << core) == 0) {
        std::fprintf(stderr, "warning: pinning to CPU %d failed (error %lu)\n", core,
                     static_cast<unsigned long>(GetLastError()));
    }
#elif defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    if (pthread_setaffinity_np(pthread_self(), sizeof(set), &set) != 0) {
        std::fprintf(stderr, "warning: pinning to CPU %d failed\n", core);
    }
#else
    (void)core;
#endif
}

#if defined(_MSC_VER)
#    define HOTPATH_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#    define HOTPATH_NOINLINE __attribute__((noinline))
#else
#    define HOTPATH_NOINLINE
#endif

[[noreturn]] void fail(const char* message) {
    std::fprintf(stderr, "%s\n", message);
    std::exit(EXIT_FAILURE);
}

template <class T>
using Queue = spsc::spate<T, kCapacity>;

// 每次调用视为一个批次：写本地后立刻发布，开窗读完后立刻归还。
template <class T>
std::size_t write(Queue<T>& q, const T* data, std::size_t n) {
    const auto k = q.write(data, n);
    q.flush();
    return k;
}

template <class T>
std::size_t read(Queue<T>& q, T* data, std::size_t n) {
    q.prefetch();
    const auto k = q.read(data, n);
    q.release();
    return k;
}

template <class T>
bool done(Queue<T>& q) {
#ifdef SPATE_BENCH_LEGACY
    return q.closed_and_empty();
#else
    return q.finished();
#endif
}

// 通过独立函数边界保留输出；单线程计时区外校验。
template <class T>
HOTPATH_NOINLINE void transfer(Queue<T>& q, const T* src, T* dst,
                               std::size_t tiles, std::size_t batch) {
    for (std::size_t tile = 0; tile < tiles; ++tile) {
        for (std::size_t i = 0; i < kTile; i += batch) {
            if (write(q, src + i, batch) != batch || read(q, dst + i, batch) != batch) {
                fail("single-thread transfer did not complete");
            }
        }
    }
}

// 高位区分样本，低位为全流序号。最大请求 1,000,000 个 tile，序号仍小于 2^40。
template <std::size_t Words>
std::uint64_t payload_word(std::uint64_t seed, std::size_t tile, std::size_t i, std::size_t word) {
    return (seed << 40) + (static_cast<std::uint64_t>(tile) * kTile + i) * Words + word + 1;
}

template <std::size_t Words>
void set_payload(std::vector<std::array<std::uint64_t, Words>>& src, std::uint64_t seed,
                 std::size_t tile = 0) {
    for (std::size_t i = 0; i < src.size(); ++i) {
        for (std::size_t word = 0; word < Words; ++word) {
            src[i][word] = payload_word<Words>(seed, tile, i, word);
        }
    }
}

template <bool Checked, std::size_t Words>
double threaded_transfer(Queue<std::array<std::uint64_t, Words>>& q,
                          std::vector<std::array<std::uint64_t, Words>>& src,
                          std::vector<std::array<std::uint64_t, Words>>& dst,
                          std::size_t tiles, std::size_t batch, std::uint64_t seed) {
    using T = std::array<std::uint64_t, Words>;
    std::latch ready(1), start(1);
    std::thread consumer([&] {
        pin_this_thread(kConsumerCore);
        ready.count_down();
        start.wait();
        for (std::size_t tile = 0; tile < tiles; ++tile) {
            std::size_t received = 0;
            while (received < kTile) {
                const auto count =
                    read(q, dst.data() + received, std::min(batch, kTile - received));
                if (count == 0) {
                    if (done(q)) fail("producer closed before transferring all items");
                    std::this_thread::yield();
                }
                received += count;
            }
            if constexpr (Checked) {
                // 由全局逻辑位置生成期望值，不接触生产者正在复用的源块。
                for (std::size_t i = 0; i < dst.size(); ++i) {
                    for (std::size_t word = 0; word < Words; ++word) {
                        if (dst[i][word] != payload_word<Words>(seed, tile, i, word)) {
                            fail("threaded payload or stream order validation failed");
                        }
                    }
                }
            }
        }
        T extra{};
        for (;;) {
            if (read(q, &extra, 1) != 0) fail("received unexpected extra item");
            if (done(q)) break;
            std::this_thread::yield();
        }
    });
    ready.wait();
    pin_this_thread(kProducerCore);
    const auto begin = Clock::now();
    start.count_down();
    for (std::size_t tile = 0; tile < tiles; ++tile) {
        if constexpr (Checked) set_payload(src, seed, tile);
        std::size_t sent = 0;
        while (sent < kTile) {
            const auto count = write(q, src.data() + sent, std::min(batch, kTile - sent));
            if (count == 0) std::this_thread::yield();
            sent += count;
        }
    }
    q.close();
    consumer.join();
    const auto end = Clock::now();
    if constexpr (!Checked) {
        if (src != dst) fail("threaded hot-buffer result validation failed");
    }
    return std::chrono::duration<double, std::nano>(end - begin).count();
}

enum class Mode { local, threaded_checked, threaded_hot };

template <std::size_t Words>
void run_case(std::size_t batch, std::size_t tiles, std::size_t samples, Mode mode) {
    using T = std::array<std::uint64_t, Words>;
    std::vector<T> src(kTile), dst(kTile);
    std::vector<double> times;
    times.reserve(samples);
    if (mode == Mode::threaded_hot) {
        // 未计时的唯一序号校验，至少经过一次环尾，内存保持为固定大小。
        auto check = std::make_unique<Queue<T>>();
        (void)threaded_transfer<true>(*check, src, dst, kWarmupTiles, batch, 0);
    }
    for (std::size_t sample = 0; sample < samples; ++sample) {
        auto queue = std::make_unique<Queue<T>>();
        set_payload(src, 2 * sample + 1);
        if (mode != Mode::local) {
            auto warmup = std::make_unique<Queue<T>>();
            if (mode == Mode::threaded_checked) {
                (void)threaded_transfer<true>(*warmup, src, dst, kWarmupTiles, batch,
                                              2 * sample + 1);
            } else {
                (void)threaded_transfer<false>(*warmup, src, dst, kWarmupTiles, batch,
                                               2 * sample + 1);
            }
        } else {
            transfer(*queue, src.data(), dst.data(), kWarmupTiles, batch);
            if (src != dst) fail("warmup payload validation failed");
        }
        set_payload(src, 2 * sample + 2);
        double ns = 0.0;
        if (mode == Mode::threaded_checked) {
            ns = threaded_transfer<true>(*queue, src, dst, tiles, batch, 2 * sample + 2);
        } else if (mode == Mode::threaded_hot) {
            ns = threaded_transfer<false>(*queue, src, dst, tiles, batch, 2 * sample + 2);
        } else {
            const auto begin = Clock::now();
            transfer(*queue, src.data(), dst.data(), tiles, batch);
            ns = std::chrono::duration<double, std::nano>(Clock::now() - begin).count();
            T extra{};
            if (src != dst || read(*queue, &extra, 1) != 0) {
                fail("sample payload validation failed");
            }
        }
        times.push_back(ns / static_cast<double>(tiles * kTile));
    }
    std::sort(times.begin(), times.end());
    const double median = (times[(samples - 1) / 2] + times[samples / 2]) / 2.0;
    const char* const name = mode == Mode::threaded_checked ? "threaded_checked" :
                             mode == Mode::threaded_hot ? "threaded_hot" : "bulk";
    std::printf("%s,%zu,%zu,%zu,%zu,%.4f,%.4f,%.4f\n", name, sizeof(T), batch,
                tiles * kTile, samples, median, times.front(), times.back());
}

template <std::size_t Words>
void run_payload(std::size_t tiles, std::size_t samples, Mode mode) {
    for (const std::size_t batch : {1, 8, 64, 72, 256}) {
        run_case<Words>(batch, tiles, samples, mode);
    }
}

bool parse_positive(std::string_view text, std::size_t max, std::size_t& result) {
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), result);
    return error == std::errc{} && end == text.data() + text.size() && result != 0 && result <= max;
}

} // namespace

int main(int argc, char** argv) {
    auto mode = Mode::local;
    // 末尾的标志可以任意组合、任意顺序。
    for (bool matched = true; matched && argc > 1;) {
        const std::string_view last = argv[argc - 1];
        matched = true;
        if (last == "--threaded") mode = Mode::threaded_checked;
        else if (last == "--threaded-hot") mode = Mode::threaded_hot;
        else matched = false;
        if (matched) --argc;
    }
    std::size_t tiles = mode == Mode::local ? 512 : 128;
    std::size_t samples = 7;
    if (argc > 3 || (argc > 1 && !parse_positive(argv[1], 1'000'000, tiles)) ||
        (argc > 2 && !parse_positive(argv[2], 99, samples))) {
        fail("usage: hotpaths [tiles_per_sample (1..1000000)] [samples (1..99)]"
             "  [--threaded | --threaded-hot]");
    }
    std::puts("path,payload_bytes,batch,items_per_sample,samples,"
              "median_ns_per_item,min_ns_per_item,max_ns_per_item");
    run_payload<1>(tiles, samples, mode);
    run_payload<8>(tiles, samples, mode);
    run_payload<16>(tiles, samples, mode);
}
