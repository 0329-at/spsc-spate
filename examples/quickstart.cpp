// SPDX-License-Identifier: MIT
// 阻塞式批量拷贝：满环时等待消费者腾出空间，读空时等待新数据。
// xmake run spate_quickstart
// g++ -std=c++23 -O2 -pthread -Iinclude examples/quickstart.cpp -o quickstart
#include <spsc/spate.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <thread>

int main() {
    constexpr std::size_t batch_size = 256;
    constexpr std::uint64_t total = 1'000'003;
    spsc::spate<std::uint64_t, 4096> queue;
    std::uint64_t received = 0;
    bool ordered = true;

    std::thread consumer([&] {
        std::array<std::uint64_t, batch_size> batch;
        for (;;) {
            // 阻塞到有数据；生产者关闭且已读空时返回 0。
            const auto n = queue.wait_read(batch.data(), batch.size());
            if (n == 0) break;
            for (std::size_t i = 0; i < n; ++i) {
                if (batch[i] != received) ordered = false;
                ++received;
            }
        }
    });

    // 主线程是唯一生产者。wait_write 在满环时等待，返回实际写入数。
    std::array<std::uint64_t, batch_size> batch;
    for (std::uint64_t next = 0; next < total;) {
        const auto n = static_cast<std::size_t>(
            std::min<std::uint64_t>(batch.size(), total - next));
        for (std::size_t i = 0; i < n; ++i) batch[i] = next + i;
        next += queue.wait_write(batch.data(), n);
    }
    queue.close();
    consumer.join();

    std::cout << "received = " << received << ", ordered = " << std::boolalpha << ordered << '\n';
    return ordered && received == total ? 0 : 1;
}
