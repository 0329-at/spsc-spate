// SPDX-License-Identifier: MIT
// 对 ypipe 式显式批量边界（write/flush、prefetch/read/release）的有界 RC11 模型。
// 不包含生产头文件；只模拟同步协议。
#include <atomic>
#include <cassert>
#include <cstddef>
#include <limits>

#ifdef SPATE_GENMC
#include <pthread.h>
#else
#include <thread>
#endif

#ifndef CAP
#define CAP 2
#endif

#ifndef ROUNDS
#define ROUNDS 6
#endif

#ifndef PRODUCE_ROUNDS
#define PRODUCE_ROUNDS 1
#endif

namespace {
using index_type = std::size_t;
constexpr index_type capacity = CAP;
static_assert(capacity == 2 || capacity == 4 || capacity == 8);

#ifdef SPATE_WRAP_CURSOR
// 首批有 2 个元素，因此所有交错都必须跨过无符号水位的整数上限。
constexpr index_type origin = std::numeric_limits<index_type>::max() - 1;
#else
constexpr index_type origin = 0;
#endif

constexpr index_type minimum(index_type a, index_type b) { return a < b ? a : b; }

struct Cursor {
    index_type local = origin;
    index_type remote = origin;
};

std::atomic<index_type> head{origin};   // 消费者归还位置
std::atomic<index_type> tail{origin};   // 生产者发布位置
std::atomic<bool> closed{false};
Cursor producer;
Cursor consumer;
index_type ring[capacity]{};
// 每个槽的生命周期：0 空闲、1 已写入待消费、2 已消费待归还。
// 最强的两个不变量直接落在这上面：不能覆盖未归还的槽，不能读未发布的槽。
unsigned char slot_owner[capacity]{};
index_type published = origin;   // 生产者私有：上次发布
index_type window = origin;      // 消费者私有：prefetch 打开的上界
index_type released = origin;    // 消费者私有：上次归还
bool observed_done = false;

// 生产者：只推进本地游标，不发布。
index_type write(index_type requested) {
    const auto cursor = producer.local;
    assert(cursor - producer.remote <= capacity);
    auto free = capacity - (cursor - producer.remote);
    if (requested > free) {
        producer.remote = head.load(std::memory_order_acquire);
        assert(cursor - producer.remote <= capacity);
        free = capacity - (cursor - producer.remote);
    }
    const auto count = minimum(requested, free);
    if (count == 0) return 0;
    for (index_type i = 0; i < count; ++i) {
        const auto idx = (cursor + i) & (capacity - 1);
        assert(slot_owner[idx] == 0 && "spate_overwrite_unreleased_slot");
        ring[idx] = (cursor - origin) + i + 1;
        slot_owner[idx] = 1;
    }
    producer.local = cursor + count;
    return count;
}

// 生产者：一次 release store 发布此前的本地写入。
void flush() {
    const auto cursor = producer.local;
    if (cursor != published) {
        published = cursor;
        tail.store(cursor, std::memory_order_release);
    }
}

void close() {
    flush();
    closed.store(true, std::memory_order_release);
}

// 消费者：acquire 读取发布位置，打开快照窗口。
index_type prefetch() {
    window = tail.load(std::memory_order_acquire);
    return window - consumer.local;
}

// 消费者：只读当前窗口，不归还。
index_type read(index_type requested) {
    const auto cursor = consumer.local;
    const auto ready = window - cursor;
    const auto count = minimum(requested, ready);
    if (count == 0) return 0;
    for (index_type i = 0; i < count; ++i) {
        const auto idx = (cursor + i) & (capacity - 1);
        assert(slot_owner[idx] == 1 && "spate_read_unpublished_slot");
        assert(ring[idx] == (cursor - origin) + i + 1);
        slot_owner[idx] = 2;
    }
    consumer.local = cursor + count;
    return count;
}

// 消费者：一次 release store 归还此前的消费。
void release() {
    const auto cursor = consumer.local;
    if (cursor != released) {
        assert(cursor - released <= capacity && "spate_release_exceeds_window");
        for (auto i = released; i != cursor; ++i) {
            const auto idx = i & (capacity - 1);
            assert(slot_owner[idx] == 2 && "spate_release_unconsumed_slot");
#ifndef SPATE_BROKEN_NO_RECLAIM
            slot_owner[idx] = 0;   // 归还给生产者
#endif
        }
        released = cursor;
        head.store(cursor, std::memory_order_release);
    }
}

bool finished() {
#ifdef SPATE_BROKEN_DONE_ORDER
    // 阴性对照：先取得过时的发布位置，再看到关闭。
    const auto visible = tail.load(std::memory_order_relaxed);
    return closed.load(std::memory_order_acquire) && visible == consumer.local;
#else
    // 关闭的 acquire 已覆盖最后一次发布，随后读位置用 relaxed 即可。
    return closed.load(std::memory_order_acquire) &&
           tail.load(std::memory_order_relaxed) == consumer.local;
#endif
}

void produce() {
    assert(write(0) == 0);
    assert(write(2) == 2);
    flush();
#ifdef SPATE_REPEAT_BOUNDARIES
    // 边界幂等：重复发布不应改变可见性。
    flush();
    flush();
#endif
    (void)write(1);   // 容量 2，已写满，返回 0
    (void)write(2);
    // 多轮：消费者 release 之后生产者会复用同一批槽位。
    for (index_type r = 1; r < PRODUCE_ROUNDS; ++r) {
        (void)write(2);
        flush();
    }
    close();
}

void consume() {
    assert(read(0) == 0);
#ifdef SPATE_REPEAT_BOUNDARIES
    // 边界幂等：重复开窗与归还不应改变协议。
    (void)prefetch();
    release();
    release();
#endif
    // 有限尝试消除对公平调度的依赖；先查 finished，使关闭交错可被探索。
    for (index_type i = 0; i < ROUNDS; ++i) {
        if (finished()) {
            observed_done = true;
            return;
        }
        (void)prefetch();
        const auto count = read(i % 2 == 0 ? 1 : 2);
        if (count != 0) release();
    }
}

#ifdef SPATE_GENMC
void* producer_thread(void*) { produce(); return nullptr; }
void* consumer_thread(void*) { consume(); return nullptr; }
#endif
} // namespace

int main() {
#ifdef SPATE_GENMC
    pthread_t tp, tc;
    pthread_create(&tp, nullptr, producer_thread, nullptr);
    pthread_create(&tc, nullptr, consumer_thread, nullptr);
    pthread_join(tp, nullptr);
    pthread_join(tc, nullptr);
#else
    std::thread tp(produce);
    std::thread tc(consume);
    tp.join();
    tc.join();
#endif

    const auto total = producer.local;
    assert(consumer.local - origin <= total - origin);
    if (observed_done && consumer.local != total) {
        assert(false && "spate_premature_done");
    }
    // 若有限尝试先用完，join 后补读，检查全部已接受元素和最终退出。
    (void)prefetch();
    for (;;) {
        const auto drained = read(capacity);
        if (drained == 0) break;
        release();
    }
    assert(consumer.local == total && finished());
    assert(head.load(std::memory_order_relaxed) == total);
    assert(tail.load(std::memory_order_relaxed) == total);
    return 0;
}
