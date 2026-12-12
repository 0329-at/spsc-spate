// examples/patterns.cpp — 五种用法的最小可运行集合。
//
// 每个函数对应 README 第 4 节的一小节，main() 依次运行并打印结果：
//   4.1 单元素 push/flush + prefetch/pop/release
//   4.2 批量写 write / fill
//   4.3 批量读 read / drain
//   4.4 零拷贝 reserve/commit + peek/advance
//   4.5 关闭协商 close / producer_closed / close_from_consumer
//
// 编译运行：
//   xmake run spate_patterns
// 或不用构建系统：
//   g++ -std=c++23 -O2 -Iinclude examples/patterns.cpp -o patterns && ./patterns
#include <spsc/spate.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

struct Quote {
    std::uint64_t ts = 0;
    double px = 0.0;
};

void consume(const Quote&) {}   // 业务处理：示例里什么都不做

// ---- 4.1 单元素 ----
std::uint64_t single_element(spsc::spate<std::uint64_t>& q, std::uint64_t v) {
    if (q.push(v)) q.flush();          // 只在成功时发布；失败时不要再 flush
    std::uint64_t sum = 0;
    std::uint64_t out = 0;
    if (q.prefetch() == 0) return 0;   // 窗口里没有可见数据
    while (q.pop(out)) sum += out;     // 零原子
    q.release();                       // 一次 release store 归还槽位
    return sum;
}

// ---- 4.2 批量写 ----
std::size_t bulk_write(spsc::spate<Quote>& q, const std::vector<Quote>& batch) {
    const std::size_t k = q.write(batch.data(), batch.size());  // 只拷贝，不发布
    if (k != 0) q.flush();
    return k;                                                   // 0 表示环满
}

std::size_t bulk_fill(spsc::spate<Quote>& q, const std::vector<Quote>& batch) {
    return q.fill(batch.data(), batch.size());                  // write + flush
}

// ---- 4.3 批量读 ----
std::size_t bulk_read(spsc::spate<Quote>& q, std::vector<Quote>& dst) {
    if (q.prefetch() == 0) return 0;
    const std::size_t k = q.read(dst.data(), dst.size());       // 不超过已开窗口
    q.release();
    return k;
}

std::size_t bulk_drain(spsc::spate<Quote>& q, std::vector<Quote>& dst) {
    return q.drain(dst.data(), dst.size());                     // prefetch + read + release
}

// ---- 4.4 零拷贝 ----
std::uint64_t zero_copy(spsc::spate<std::uint64_t>& q) {
    std::size_t n = 0;
    if (std::uint64_t* p = q.reserve(4, n); p != nullptr) {
        for (std::size_t i = 0; i < n; ++i) p[i] = i + 1;
        q.commit(n);            // 确认写入 n 个（不发布）
        q.flush();
    }
    std::uint64_t sum = 0;
    std::size_t m = 0;
    if (const std::uint64_t* r = q.peek(m); r != nullptr) {
        for (std::size_t i = 0; i < m; ++i) sum += r[i];
        q.advance(m);           // 推进读游标（不归还）
        q.release();
    }
    return sum;
}

// ---- 4.5 关闭协商 ----
void producer_finish(spsc::spate<Quote>& q) { q.close(); }

bool consumer_should_stop(spsc::spate<Quote>& q) {
    if (q.prefetch() != 0) return false;   // 还有数据：先取完
    return q.producer_closed();            // 取完 + 生产者已结束
}

void consumer_finish(spsc::spate<Quote>& q) { q.close_from_consumer(); }

} // namespace

int main() {
    int failures = 0;

    // 4.1 单元素：连续三次 push + flush + pop
    {
        spsc::spate<std::uint64_t> q(8);
        std::uint64_t total = 0;
        for (std::uint64_t v = 10; v < 13; ++v) total += single_element(q, v);
        std::printf("[4.1] single = %llu (expect 33)\n",
                    static_cast<unsigned long long>(total));
        failures += (total == 33) ? 0 : 1;
    }

    // 4.2 批量写
    {
        spsc::spate<Quote> q(64);
        std::vector<Quote> batch(16);
        for (std::size_t i = 0; i < batch.size(); ++i) batch[i] = Quote{i, 100.0 + double(i)};
        const std::size_t written = bulk_write(q, batch);   // write 不发布
        if (written != 0) q.flush();                        // 手动发布
        std::printf("[4.2] write = %zu (expect 16)\n", written);
        failures += (written == 16) ? 0 : 1;

        // 4.3 批量读：先 prefetch 再 read
        std::vector<Quote> out(16);
        const std::size_t got = bulk_read(q, out);
        for (std::size_t i = 0; i < got; ++i) consume(out[i]);
        std::printf("[4.3] read = %zu, first.ts = %llu (expect 16, 0)\n", got,
                    static_cast<unsigned long long>(got ? out[0].ts : 0));
        failures += (got == 16 && out[0].ts == 0) ? 0 : 1;

        // drain 等价于 prefetch + read + release，一处调用完成
        const std::size_t refilled = bulk_fill(q, batch);
        const std::size_t drained = bulk_drain(q, out);
        std::printf("[4.3] fill+drain = %zu+%zu (expect 16+16)\n", refilled, drained);
        failures += (refilled == 16 && drained == 16) ? 0 : 1;
    }

    // 4.4 零拷贝：写入 4 个后原地读出
    {
        spsc::spate<std::uint64_t> q(8);
        const std::uint64_t sum = zero_copy(q);
        std::printf("[4.4] zero-copy sum = %llu (expect 10)\n",
                    static_cast<unsigned long long>(sum));
        failures += (sum == 10) ? 0 : 1;
    }

    // 4.5 关闭协商
    {
        spsc::spate<Quote> q(8);
        producer_finish(q);
        const bool stop = consumer_should_stop(q);
        consumer_finish(q);
        std::printf("[4.5] should_stop = %d, consumer_closed = %d (expect 1, 1)\n",
                    stop ? 1 : 0, q.consumer_closed() ? 1 : 0);
        failures += (stop && q.consumer_closed()) ? 0 : 1;
    }

    std::printf("%s\n", failures == 0 ? "all patterns ok" : "FAILED");
    return failures == 0 ? 0 : 1;
}
