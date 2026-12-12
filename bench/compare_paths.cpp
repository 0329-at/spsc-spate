// bench/compare_paths.cpp
// 两组对照，补 spate_gbench 未覆盖的路径：
//   1) copy：批量 write/read（memcpy 路径） vs 逐元素 push/pop（构造/析构路径）
//   2) lazy：消费者每批 release() vs release_lazy(capacity/2)，生产者 256 / 消费者 64
// 用法：compare_paths [copy|lazy]（默认 copy）
#include <spsc/spate.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#ifdef _WIN32
#    include <windows.h>
static void pin(int core) { SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << core); }
#else
static void pin(int) {}
#endif

namespace {

using clock_type = std::chrono::steady_clock;

struct Msg64 { unsigned char b[64]; };
struct Msg128 { unsigned char b[128]; };

template <class T>
double bench_bulk(int iters) {
    constexpr std::size_t kBatch = 256;
    spsc::spate<T, 4096> q;
    std::vector<T> buf(kBatch);
    const auto t0 = clock_type::now();
    for (int i = 0; i < iters; ++i) {
        (void)q.write(buf.data(), kBatch);
        q.flush();
        (void)q.prefetch();
        (void)q.read(buf.data(), kBatch);
        q.release();
    }
    const auto t1 = clock_type::now();
    return std::chrono::duration<double, std::nano>(t1 - t0).count() / (iters * kBatch);
}

template <class T>
double bench_element(int iters) {
    constexpr std::size_t kBatch = 256;
    spsc::spate<T, 4096> q;
    std::vector<T> buf(kBatch);
    const auto t0 = clock_type::now();
    for (int i = 0; i < iters; ++i) {
        for (std::size_t j = 0; j < kBatch; ++j) (void)q.push(buf[j]);
        q.flush();
        (void)q.prefetch();
        for (std::size_t j = 0; j < kBatch; ++j) (void)q.pop(buf[j]);
        q.release();
    }
    const auto t1 = clock_type::now();
    return std::chrono::duration<double, std::nano>(t1 - t0).count() / (iters * kBatch);
}

double run_lazy(bool lazy) {
    constexpr std::size_t kCap = 4096;
    constexpr std::size_t kProd = 256;
    constexpr std::size_t kCons = 64;
    constexpr std::uint64_t kTotal = 2000000;

    spsc::spate<std::uint64_t, kCap> q;
    std::thread cons([&] {
        pin(4);
        std::vector<std::uint64_t> buf(kCons);
        std::uint64_t got = 0;
        while (got < kTotal) {
            if (q.prefetch() == 0) {
                if (q.producer_closed()) break;
                std::this_thread::yield();
                continue;
            }
            got += q.read(buf.data(), kCons);
            if (lazy) {
                q.release_lazy(kCap / 2);
            } else {
                q.release();
            }
        }
    });

    pin(2);
    std::vector<std::uint64_t> src(kProd);
    std::uint64_t sent = 0;
    const auto t0 = clock_type::now();
    while (sent < kTotal) {
        const std::size_t n = std::min<std::size_t>(kProd, kTotal - sent);
        for (std::size_t i = 0; i < n; ++i) src[i] = sent + i;
        const std::size_t k = q.fill(src.data(), n);
        sent += k;
        if (k == 0) std::this_thread::yield();
    }
    q.close();
    cons.join();
    const auto t1 = clock_type::now();
    return kTotal / std::chrono::duration<double>(t1 - t0).count() / 1e6;
}

} // namespace

int main(int argc, char** argv) {
    const bool lazy_mode = (argc > 1 && std::strcmp(argv[1], "lazy") == 0);
    if (lazy_mode) {
        const double release_rate = run_lazy(false);
        const double lazy_rate = run_lazy(true);
        std::printf("release      %.2f Mops/s\n", release_rate);
        std::printf("release_lazy %.2f Mops/s\n", lazy_rate);
        return 0;
    }

    constexpr int kIters = 20000;
    std::printf("u64    bulk %7.2f ns/elem | element %7.2f ns/elem\n",
                bench_bulk<std::uint64_t>(kIters), bench_element<std::uint64_t>(kIters));
    std::printf("Msg64  bulk %7.2f ns/elem | element %7.2f ns/elem\n",
                bench_bulk<Msg64>(kIters), bench_element<Msg64>(kIters));
    std::printf("Msg128 bulk %7.2f ns/elem | element %7.2f ns/elem\n",
                bench_bulk<Msg128>(kIters), bench_element<Msg128>(kIters));
    return 0;
}
