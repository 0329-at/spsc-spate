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

#include "../adapters/my_ring_batching_adapter.hpp"

constexpr size_t BATCH_SIZE = 32;
constexpr size_t OPS = 50'000'000;
constexpr size_t BATCH_OPS = OPS / BATCH_SIZE;
constexpr size_t N = 1 << 16;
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
    LFQueueBatchAdapter<T> &q,
    std::atomic<bool> &start)
{
    pin_thread(2);

    std::vector<T> payloads(PAYLOAD_POOL);

    for (size_t i = 0; i < PAYLOAD_POOL; ++i)
    {
        payloads[i] = make_value<T>(i);
    }

    while (!start.load(std::memory_order_acquire))
    {
        cpu_relax();
    }

    for (size_t i = 0; i < BATCH_OPS; ++i)
    {
        size_t base =
            (i * BATCH_SIZE) &
            (PAYLOAD_POOL - 1);

        while (
            q.enqueue_batch(
                &payloads[base],
                BATCH_SIZE) != BATCH_SIZE)
        {
            cpu_relax();
        }
    }

    q.flush();
}

template <typename T>
__attribute__((noinline)) void consumer(
    LFQueueBatchAdapter<T> &q,
    std::atomic<bool> &start)
{
    pin_thread(4);

    alignas(64) T batch[BATCH_SIZE];

    uint64_t checksum = 0;

    while (!start.load(std::memory_order_acquire))
    {
        cpu_relax();
    }

    for (size_t i = 0; i < BATCH_OPS; ++i)
    {
        while (
            q.dequeue_batch(
                batch,
                BATCH_SIZE) != BATCH_SIZE)
        {
            cpu_relax();
        }

        const uint8_t *p =
            reinterpret_cast<uint8_t *>(&batch[0]);

        checksum += p[0];
    }

    asm volatile("" ::"r"(checksum) : "memory");
}

template <typename T>
int run_benchmark()
{
    LFQueueBatchAdapter<T> q(N);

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