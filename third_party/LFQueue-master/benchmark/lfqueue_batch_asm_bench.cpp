#include <atomic>
#include <cstdint>
#include <thread>
#include <pthread.h>
#include <sched.h>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <chrono>
#include <iostream>
#include <algorithm>

#include "../adapters/my_ring_adapter.hpp"

constexpr size_t N = 1 << 16;
constexpr size_t OPS = 10'000'000;
constexpr size_t PAYLOAD_POOL = 4096;

static inline void cpu_relax()
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}

struct Payload2
{
    uint16_t value;
};

struct Payload4
{
    uint32_t value;
};

struct Payload8
{
    uint64_t value;
};

struct Payload16
{
    uint64_t a;
    uint64_t b;
};

struct alignas(32) Payload32
{
    uint64_t a, b, c, d;
};

struct alignas(64) Payload64
{
    uint64_t a, b, c, d, e, f, g, h;
};

#ifndef PAYLOAD_SIZE
#define PAYLOAD_SIZE 8
#endif

static_assert(sizeof(Payload2) == 2);
static_assert(sizeof(Payload4) == 4);
static_assert(sizeof(Payload8) == 8);
static_assert(sizeof(Payload16) == 16);
static_assert(sizeof(Payload32) == 32);
static_assert(sizeof(Payload64) == 64);

#if PAYLOAD_SIZE == 2
using Payload = Payload2;
#elif PAYLOAD_SIZE == 4
using Payload = Payload4;
#elif PAYLOAD_SIZE == 8
using Payload = Payload8;
#elif PAYLOAD_SIZE == 16
using Payload = Payload16;
#elif PAYLOAD_SIZE == 32
using Payload = Payload32;
#elif PAYLOAD_SIZE == 64
using Payload = Payload64;
#else
#error Unsupported PAYLOAD_SIZE
#endif

template <typename T>
T make_value(uint64_t v)
{
    T out{};
    std::memcpy(
        &out,
        &v,
        std::min(sizeof(T), sizeof(v)));
    return out;
}

static void pin_thread(int cpu)
{
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(cpu, &cpuset);

    pthread_setaffinity_np(
        pthread_self(),
        sizeof(cpu_set_t),
        &cpuset);
}

template <typename T>
__attribute__((noinline)) void producer(
    LFQueueAdapter<T> &q,
    std::atomic<bool> &start)
{
    pin_thread(2);

    std::vector<T> payloads(PAYLOAD_POOL);

    uint64_t value = 42;

    for (size_t i = 0; i < PAYLOAD_POOL; ++i)
    {
        payloads[i] = make_value<T>(value++);
    }

    while (!start.load(std::memory_order_acquire))
    {
        cpu_relax();
    }

    for (size_t i = 0; i < OPS; ++i)
    {
        const T &payload =
            payloads[i & (PAYLOAD_POOL - 1)];

        while (!q.enqueue(payload))
        {
            cpu_relax();
        }
    }
}

template <typename T>
__attribute__((noinline)) void consumer(
    LFQueueAdapter<T> &q,
    std::atomic<bool> &start)
{
    pin_thread(4);

    while (!start.load(std::memory_order_acquire))
    {
        cpu_relax();
    }

    T out{};

    uint64_t checksum = 0;

    for (size_t i = 0; i < OPS; ++i)
    {
        while (!q.dequeue(out))
        {
            cpu_relax();
        }

        const uint8_t *p =
            reinterpret_cast<const uint8_t *>(&out);

        checksum += p[0];
        checksum += p[sizeof(T) - 1];
    }

    asm volatile("" ::"r"(checksum) : "memory");
}

template <typename T>
int run_benchmark()
{
    LFQueueAdapter<T> q(N);

    std::atomic<bool> start{false};

    std::thread prod(
        producer<T>,
        std::ref(q),
        std::ref(start));

    std::thread cons(
        consumer<T>,
        std::ref(q),
        std::ref(start));

    std::this_thread::sleep_for(
        std::chrono::milliseconds(1000));

    auto t0 =
        std::chrono::steady_clock::now();

    start.store(
        true,
        std::memory_order_release);

    prod.join();
    cons.join();

    auto t1 =
        std::chrono::steady_clock::now();

    double sec =
        std::chrono::duration<double>(
            t1 - t0)
            .count();

    double throughput =
        OPS / sec / 1e6;

    std::cout
        << "Payload Size: "
        << sizeof(T)
        << " bytes\n";

    std::cout
        << "Throughput: "
        << throughput
        << " M ops/sec\n";

    return 0;
}

int main()
{
    return run_benchmark<Payload>();
}