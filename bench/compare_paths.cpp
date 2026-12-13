// SPDX-License-Identifier: MIT
// 双线程对照：相同批量和载荷，比较 write/read 拷贝与 produce/consume 原位访问。
// xmake run spate_paths；输出 ns/元素和每秒处理量。
#include <spsc/spate.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <latch>
#include <memory>
#include <thread>

namespace {

using Clock = std::chrono::steady_clock;
constexpr std::size_t kCapacity = 4096;
constexpr std::size_t kMaxBatch = 256;
constexpr std::uint64_t kItems = 1u << 20;

[[noreturn]] void fail() {
    std::fputs("payload, order, or count mismatch\n", stderr);
    std::abort();
}

template <std::size_t Words>
using Payload = std::array<std::uint64_t, Words>;

template <std::size_t Words>
Payload<Words> payload(std::uint64_t sequence) noexcept {
    Payload<Words> result;
    for (std::size_t i = 0; i < Words; ++i) {
        result[i] = sequence * Words + i;
    }
    return result;
}

template <bool InPlace, std::size_t Words>
double run(std::size_t batch) {
    using T = Payload<Words>;
    auto queue = std::make_unique<spsc::spate<T, kCapacity>>();
    auto& q = *queue;
    std::latch ready(1), start(1);
    std::thread consumer([&] {
        std::array<T, kMaxBatch> buffer;
        std::uint64_t seen = 0;
        auto check = [&](const T& value) noexcept {
            if (seen == kItems || value != payload<Words>(seen)) fail();
            ++seen;
        };
        ready.count_down();
        start.wait();
        for (;;) {
            std::size_t count;
            if constexpr (InPlace) {
                q.prefetch();
                count = q.read(check, batch);
                q.release();
            } else {
                q.prefetch();
                count = q.read(buffer.data(), batch);
                q.release();
                for (std::size_t i = 0; i < count; ++i) check(buffer[i]);
            }
            if (count == 0) {
                if (q.finished()) break;
                std::this_thread::yield();
            }
        }
        if (seen != kItems) fail();
    });
    std::array<T, kMaxBatch> buffer;
    ready.wait();
    const auto begin = Clock::now();
    start.count_down();
    for (std::uint64_t sent = 0; sent < kItems;) {
        const auto wanted = std::min(batch, static_cast<std::size_t>(kItems - sent));
        if constexpr (!InPlace) {
            for (std::size_t i = 0; i < wanted; ++i) buffer[i] = payload<Words>(sent + i);
        }
        for (std::size_t offset = 0; offset < wanted;) {
            std::size_t count;
            if constexpr (InPlace) {
                count = q.write([base = sent + offset](std::size_t i) noexcept {
                    return payload<Words>(base + i);
                }, wanted - offset);
            } else {
                count = q.write(buffer.data() + offset, wanted - offset);
            }
            q.flush();
            if (count == 0) std::this_thread::yield();
            offset += count;
        }
        sent += wanted;
    }
    q.close();
    consumer.join();
    const double ns = std::chrono::duration<double, std::nano>(Clock::now() - begin).count();
    return ns / static_cast<double>(kItems);
}

template <std::size_t Words>
void compare() {
    for (const std::size_t batch : {64, 256}) {
        std::array<double, 5> copy{}, in_place{};
        for (std::size_t i = 0; i < copy.size(); ++i) {
            if (i % 2 == 0) {
                copy[i] = run<false, Words>(batch);
                in_place[i] = run<true, Words>(batch);
            } else {
                in_place[i] = run<true, Words>(batch);
                copy[i] = run<false, Words>(batch);
            }
        }
        std::sort(copy.begin(), copy.end());
        std::sort(in_place.begin(), in_place.end());
        const double a = copy[copy.size() / 2];
        const double b = in_place[in_place.size() / 2];
        std::printf("%zu,%zu,%.4f,%.4f,%.3f,%.3f\n", sizeof(Payload<Words>), batch, a, b,
                    1e3 / a, 1e3 / b);
    }
}

} // namespace

int main(int argc, char**) {
    if (argc != 1) {
        std::fputs("usage: compare_paths\n", stderr);
        return EXIT_FAILURE;
    }
    std::puts("payload_bytes,batch,copy_ns_per_item,in_place_ns_per_item,copy_mops,in_place_mops");
    compare<1>();
    compare<8>();
    compare<16>();
}
