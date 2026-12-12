// spsc::spate 回归测试：单一对象、吞吐优先、批量 flush/prefetch 协议。
#include "spsc/spate.hpp"

#include <cstdio>
#include <cstdint>
#include <deque>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include <atomic>

static int g_fail = 0;
static int g_checks = 0;

#define CHECK(c)                                                              \
    do {                                                                      \
        ++g_checks;                                                           \
        if (!(c)) { std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++g_fail; } \
    } while (0)

// 1. 容量规整：任意请求向上取到最小的 2 的幂（且 >= 2）
static void test_capacity() {
    std::printf("[1] 容量规整\n");
    struct Case { std::size_t req, want; };
    for (const Case c : {Case{0, 2}, Case{1, 2}, Case{2, 2}, Case{3, 4},
                         Case{5, 8}, Case{100, 128}, Case{1000, 1024},
                         Case{4096, 4096}, Case{4097, 8192}}) {
        spsc::spate<int> q(c.req);
        CHECK(q.capacity() == c.want);
        CHECK(spsc::spate_valid_capacity(q.capacity()));
    }
    static_assert(spsc::spate_round_up(0) == 2);
    static_assert(spsc::spate_round_up(3) == 4);
    static_assert(spsc::spate_round_up(4097) == 8192);
}

// 2. flush 前不可见 / flush 后可见
static void test_visibility() {
    std::printf("[2] flush 可见性\n");
    spsc::spate<int> q(8);
    CHECK(q.push(1));
    CHECK(q.push(2));
    CHECK(q.prefetch() == 0);        // 未 flush，消费者看不到
    CHECK(q.pending() == 2);
    q.flush();
    CHECK(q.prefetch() == 2);
    int v = 0;
    CHECK(q.pop(v) && v == 1);
    CHECK(q.pop(v) && v == 2);
    CHECK(!q.pop(v));
    CHECK(q.prefetch() == 0);        // 窗口按快照生效，需要重新 prefetch
    q.release();
}

// 3. 满 / 空 边界
static void test_bounds() {
    std::printf("[3] 满/空边界\n");
    spsc::spate<int> q(4);
    for (int i = 0; i < 4; ++i) CHECK(q.push(i));
    CHECK(!q.push(99));              // 满
    q.flush();
    CHECK(q.prefetch() == 4);
    int v;
    for (int i = 0; i < 4; ++i) CHECK(q.pop(v) && v == i);
    CHECK(!q.pop(v));
    q.release();
    CHECK(q.push(7));                // release 后可以再写
    q.flush();
    CHECK(q.prefetch() == 1);
}

// 4. 回绕：跨圈 10 万次，序号严格递增
static void test_wrap() {
    std::printf("[4] 回绕\n");
    spsc::spate<std::uint64_t> q(8);
    std::uint64_t next = 0;
    for (int round = 0; round < 100000; ++round) {
        CHECK(q.push(next));
        q.flush();
        CHECK(q.prefetch() >= 1);
        std::uint64_t v = 0;
        CHECK(q.pop(v));
        CHECK(v == next);
        q.release();
        ++next;
    }
}

// 5. 批量 write / read
static void test_bulk() {
    std::printf("[5] 批量 write/read\n");
    spsc::spate<std::uint64_t> q(16);
    std::vector<std::uint64_t> src(16), dst(16);
    for (std::size_t i = 0; i < 16; ++i) src[i] = i * 3;
    CHECK(q.write(src.data(), 16) == 16);
    CHECK(q.write(src.data(), 1) == 0);      // 满
    q.flush();
    CHECK(q.prefetch() == 16);
    CHECK(q.read(dst.data(), 16) == 16);
    for (std::size_t i = 0; i < 16; ++i) CHECK(dst[i] == i * 3);
    q.release();
    // 超过容量的请求被截断
    CHECK(q.write(src.data(), 100) == 16);
}

// 6. 非平凡类型的构造/析构配对
struct Tracked {
    static inline int live = 0;
    std::string s;
    Tracked(const char* p = "") : s(p) { ++live; }
    Tracked(const Tracked& o) : s(o.s) { ++live; }
    Tracked(Tracked&& o) noexcept : s(std::move(o.s)) { ++live; }
    Tracked& operator=(const Tracked&) = default;
    Tracked& operator=(Tracked&&) noexcept = default;
    ~Tracked() { --live; }
};

static void test_lifetime() {
    std::printf("[6] 非平凡类型生命周期\n");
    Tracked::live = 0;
    {
        spsc::spate<Tracked> q(8);
        for (int i = 0; i < 5; ++i) CHECK(q.push(Tracked("x")));
        q.flush();
        CHECK(q.prefetch() == 5);
        Tracked out;
        CHECK(q.pop(out));
        q.release();
        // 还剩 4 个未消费 -> 析构时必须销毁
    }
    CHECK(Tracked::live == 0);
}

// 7. close 语义
static void test_close() {
    std::printf("[7] close 语义\n");
    spsc::spate<int> q(8);
    CHECK(q.push(1));
    CHECK(!q.producer_closed());
    q.close();
    CHECK(q.producer_closed());
    CHECK(q.prefetch() == 1);        // close 内含 flush
    int v;
    CHECK(q.pop(v) && v == 1);
    q.release();
    q.close_from_consumer();
    CHECK(q.consumer_closed());
}

// 8. 单线程差分（对照 std::deque）
static void test_model(unsigned seed) {
    std::printf("[8] 随机化差分\n");
    constexpr std::size_t CAP = 8;
    spsc::spate<int> q(CAP);
    std::deque<int> ref;
    std::mt19937 rng(seed);
    int next = 0;
    for (int it = 0; it < 30000; ++it) {
        int op = (int)(rng() % 10);
        if (op < 4) {                       // push
            bool ok = q.push(next);
            bool expect = ref.size() < CAP;
            if (ok != expect) { CHECK(false); break; }
            if (ok) { ref.push_back(next); ++next; }
        } else if (op == 4) {               // write 一批
            std::size_t n = 1 + rng() % (CAP + 3);
            std::vector<int> s(n);
            for (std::size_t i = 0; i < n; ++i) s[i] = next + (int)i;
            std::size_t k = q.write(s.data(), n);
            std::size_t eff = n < CAP ? n : CAP;
            std::size_t want = std::min(eff, CAP - ref.size());
            if (k != want) { CHECK(false); break; }
            for (std::size_t i = 0; i < k; ++i) ref.push_back(s[i]);
            next += (int)k;
        } else if (op < 8) {                // flush + prefetch + pop 若干
            q.flush();
            std::size_t avail = q.prefetch();
            std::size_t take = std::min<std::size_t>(avail, rng() % 4);
            for (std::size_t i = 0; i < take; ++i) {
                int v = -1;
                if (!q.pop(v)) { CHECK(false); break; }
                if (ref.empty() || v != ref.front()) { CHECK(false); break; }
                ref.pop_front();
            }
            q.release();
        } else {                            // 只 release
            q.release();
        }
        if (g_fail) break;
    }
    // 收尾：把剩余全部取出
    q.flush();
    while (q.prefetch() > 0) {
        int v;
        while (q.pop(v)) {
            if (ref.empty() || v != ref.front()) { CHECK(false); return; }
            ref.pop_front();
        }
        q.release();
    }
    CHECK(ref.empty());
}

// 8b. 零拷贝批量（reserve/commit + peek/advance），含跨回绕截断
static void test_zero_copy() {
    std::printf("[8b] 零拷贝批量\n");
    spsc::spate<int> q(8);

    // 空环：reserve 应给出整段 8 个
    std::size_t n = 0;
    int* p = q.reserve(8, n);
    CHECK(p != nullptr && n == 8);
    for (std::size_t i = 0; i < n; ++i) p[i] = (int)i;
    q.commit(n);
    q.flush();

    // 消费端：peek 应看到同样 8 个，顺序一致
    std::size_t m = 0;
    const int* r = q.peek(m);
    CHECK(r != nullptr && m == 8);
    for (std::size_t i = 0; i < m; ++i) CHECK(r[i] == (int)i);
    q.advance(m);
    q.release();

    // 制造回绕：cap=8，当前 pcursor=ccursor=8（都落在缓冲区起点）
    // 先写 6 个再读 6 个，使 pcursor=14 -> idx=6
    int* p2 = q.reserve(6, n);
    CHECK(p2 != nullptr && n == 6);
    for (std::size_t i = 0; i < n; ++i) p2[i] = 100 + (int)i;
    q.commit(n);
    q.flush();
    std::size_t m2 = 0;
    const int* r2 = q.peek(m2);
    CHECK(r2 != nullptr && m2 == 6);
    for (std::size_t i = 0; i < m2; ++i) CHECK(r2[i] == 100 + (int)i);
    q.advance(m2);
    q.release();

    // 再次写：pcursor=14 -> 缓冲区 idx=6，连续空间只有 2 个
    std::size_t n3 = 0;
    int* p3 = q.reserve(8, n3);
    CHECK(p3 != nullptr && n3 == 2);      // 被缓冲区末尾截断
    p3[0] = 200; p3[1] = 201;
    q.commit(n3);
    q.flush();
    std::size_t m3 = 0;
    const int* r3 = q.peek(m3);
    CHECK(r3 != nullptr && m3 == 2);
    CHECK(r3[0] == 200 && r3[1] == 201);
    q.advance(m3);
    q.release();

    // 跨过末尾后应从缓冲区起点给出连续段
    std::size_t n4 = 0;
    int* p4 = q.reserve(8, n4);
    CHECK(p4 != nullptr && n4 == 8);      // pcursor=16 已对齐到缓冲区起点，整段可用
    (void)p4;
}

// 9. 双线程大流量
template <std::size_t B>
static void test_threaded(std::uint64_t total) {
    std::printf("[9] 双线程 batch=%zu\n", B);
    spsc::spate<std::uint64_t> q(1024);
    std::atomic<long long> bad{0};
    std::thread cons([&] {
        std::uint64_t expect = 0;
        std::vector<std::uint64_t> buf(B);
        for (;;) {
            if (q.prefetch() == 0) {
                if (q.producer_closed() && expect >= total) break;
                std::this_thread::yield();
                continue;
            }
            std::size_t k = q.read(buf.data(), B);
            for (std::size_t i = 0; i < k; ++i) {
                if (buf[i] != expect) bad.fetch_add(1);
                ++expect;
            }
            q.release();
        }
    });
    std::uint64_t v = 0;
    std::vector<std::uint64_t> buf(B);
    while (v < total) {
        std::size_t n = (std::size_t)std::min<std::uint64_t>(B, total - v);
        for (std::size_t i = 0; i < n; ++i) buf[i] = v + i;
        std::size_t k = q.write(buf.data(), n);
        q.flush();
        v += k;
        if (!k) std::this_thread::yield();
    }
    q.close();
    cons.join();
    CHECK(bad.load() == 0);
}

int main() {
    test_capacity();
    test_visibility();
    test_bounds();
    test_wrap();
    test_bulk();
    test_lifetime();
    test_close();
    test_zero_copy();
    test_model(1);
    test_model(2);
    test_threaded<1>(500000);
    test_threaded<8>(500000);
    test_threaded<64>(2000000);
    test_threaded<1024>(2000000);

    std::printf("\n%d checks, %d failures\n", g_checks, g_fail);
    return g_fail != 0;
}