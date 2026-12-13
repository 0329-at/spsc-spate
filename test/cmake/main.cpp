// SPDX-License-Identifier: MIT
#include <spsc/spate.hpp>

#include <array>

int main() {
    spsc::spate<int, 8> queue;
    const std::array input{10, 20, 30};
    std::array<int, input.size()> output{};

    if (queue.write(input.data(), input.size()) != input.size()) return 1;
    queue.flush();                       // 发布本地写入
    queue.close();
    if (queue.finished()) return 1;      // 已关闭但还没读
    queue.prefetch();                    // 打开窗口
    if (queue.read(output.data(), output.size()) != output.size()) return 1;
    queue.release();                     // 归还
    return queue.finished() && input == output ? 0 : 1;
}
