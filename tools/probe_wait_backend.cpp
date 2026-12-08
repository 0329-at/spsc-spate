// probe_wait_backend.cpp — 探测本工具链上 std::atomic::wait 的**后端行为**。
//
// 问题：头文件里说"Linux 上是 futex，Windows/MinGW 上退化为 yield 自旋"。后者是推测，
// 不是实测。这个探针用进程 CPU 时间判定真实行为：
//
//   * 若 wait 真正进入内核阻塞  -> 这段时间进程几乎不耗 CPU（CPU 增量 ≈ 0）
//   * 若 wait 是用户态自旋     -> CPU 增量 ≈ 墙钟增量（还多）
//
// 同时测一次"notify -> wait 返回"的唤醒延迟，作为对照。
//
// 构建：g++ -std=c++26 -O2 -pthread probe_wait_backend.cpp -o probe_wait_backend
// 运行：./probe_wait_backend      （输出墙钟、CPU、判定与唤醒延迟）

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

#if defined(_WIN32)
#    include <windows.h>
#else
#    include <time.h>
#endif

namespace {

using clk = std::chrono::steady_clock;

double thread_cpu_seconds() {
#if defined(_WIN32)
    FILETIME creation, exit, kernel, user;
    if (!GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user)) {
        return -1.0;
    }
    auto to_seconds = [](const FILETIME& ft) {
        ULARGE_INTEGER v;
        v.LowPart  = ft.dwLowDateTime;
        v.HighPart = ft.dwHighDateTime;
        return static_cast<double>(v.QuadPart) * 1e-7; // 100ns 单位
    };
    return to_seconds(kernel) + to_seconds(user);
#else
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
#endif
}

std::atomic<std::uint64_t> g_head{0};
std::atomic<bool>          g_ready{false};

} // namespace

int main() {
    // ---------------------------------------------------------------- 场景 1
    // 消费者线程：head 还是 0 时调用 wait(0)，主线程 300ms 后改成 1 并 notify。
    std::atomic<double> wait_cpu{0.0};
    std::atomic<double> wait_wall{0.0};

    std::thread waiter([&] {
        const std::uint64_t old = g_head.load(std::memory_order_relaxed);
        g_ready.store(true, std::memory_order_release);

        const auto cpu0 = thread_cpu_seconds();
        const auto t0   = clk::now();
        g_head.wait(old); // 值变成 1 之前一直等
        const auto t1 = clk::now();
        const auto cpu1 = thread_cpu_seconds();

        wait_cpu.store(cpu1 - cpu0);
        wait_wall.store(std::chrono::duration<double>(t1 - t0).count());
    });

    while (!g_ready.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    const auto wake_t0 = clk::now();
    g_head.store(1, std::memory_order_release);
    g_head.notify_one();
    waiter.join();
    const auto wake_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(clk::now() - wake_t0).count();

    const double wall = wait_wall.load();
    const double cpu  = wait_cpu.load();

    std::printf("wait 墙钟 = %8.3f ms\n", wall * 1e3);
    std::printf("wait CPU  = %8.3f ms  (%.0f%% 的时间在跑 CPU)\n", cpu * 1e3,
                wall > 0.0 ? cpu / wall * 100.0 : 0.0);
    std::printf("notify -> 返回延迟 = %lld ns\n", static_cast<long long>(wake_ns));

    const double ratio = wall > 0.0 ? cpu / wall : 0.0;
    if (ratio < 0.10) {
        std::printf("判定：wait 进入内核阻塞（用户态几乎不耗 CPU）\n");
    } else {
        std::printf("判定：wait 在用户态空转（自旋/yield 循环）\n");
    }

    // ---------------------------------------------------------------- 场景 2
    // 对照：同样的墙钟时间内做 pause 自旋，看 CPU 占比长什么样。
    std::atomic<bool> stop{false};
    std::atomic<double> spin_cpu{0.0};
    std::thread spinner([&] {
        const auto cpu0 = thread_cpu_seconds();
        const auto t0   = clk::now();
        while (!stop.load(std::memory_order_relaxed)) {
#if defined(__i386__) || defined(__x86_64__)
            __builtin_ia32_pause();
#else
            std::this_thread::yield();
#endif
        }
        const auto cpu1 = thread_cpu_seconds();
        spin_cpu.store(cpu1 - cpu0);
        (void)t0;
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    stop.store(true, std::memory_order_relaxed);
    spinner.join();
    std::printf("对照：pause 自旋 300ms 的 CPU = %.3f ms\n", spin_cpu.load() * 1e3);

    return 0;
}
