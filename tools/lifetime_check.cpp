// 对象生命周期的标准设施自检：std::construct_at / std::start_lifetime_as。
//
// 用途：同一份源码在 -std=c++20 / c++23 / c++26 下编译运行，确认
//   * C++20：没有 P2590，库退回 memcpy + std::launder 的路径；
//   * C++23/26：走 std::start_lifetime_as(_array)，值必须完全一样。
//
// 编译运行：
//   g++ -std=c++26 -O2 -I src tools/lifetime_check.cpp -o lifetime_check && ./lifetime_check

#include <frb/spsc_ring.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::printf("  FAIL: %s\n", what);
        ++failures;
    }
}

struct pod_point {
    int    x;
    double y;
};

static_assert(std::is_trivially_copyable_v<pod_point>, "pod_point 应当 trivially copyable");
#if defined(__cpp_lib_is_implicit_lifetime) && __cpp_lib_is_implicit_lifetime >= 202302L
static_assert(std::is_implicit_lifetime_v<pod_point>, "pod_point 应当是隐式生命周期类型");
static_assert(!std::is_implicit_lifetime_v<std::string>, "std::string 不是隐式生命周期类型");
#endif

struct counted {
    static inline int live = 0;
    int               value{0};
    explicit counted(int v) : value(v) { ++live; }
    counted(const counted& o) : value(o.value) { ++live; }
    counted(counted&& o) noexcept : value(o.value) { ++live; }
    counted& operator=(const counted& o) noexcept {
        value = o.value;
        return *this;
    }
    counted& operator=(counted&& o) noexcept {
        value = o.value;
        return *this;
    }
    ~counted() { --live; }
};

} // namespace

int main() {
    std::printf("标准：%ld，has_start_lifetime_as = %d\n",
                static_cast<long>(__cplusplus), static_cast<int>(frb::detail::has_start_lifetime_as));

    // 1) 隐式生命周期类型 + 平凡拷贝路径（memcpy + start_lifetime_as_array，或旧的 memcpy + launder）
    {
        frb::spsc_ring<pod_point, 4> ring;
        std::vector<pod_point> sent;
        for (int i = 0; i < 6; ++i) {
            sent.push_back(pod_point{i, static_cast<double>(i) * 1.5});
        }

        check(ring.push(std::span<const pod_point>(sent.data(), 4)) == 4u, "push_bulk 前 4 条");
        std::array<pod_point, 2> first{};
        check(ring.pop(std::span<pod_point>(first)) == 2u, "pop_bulk 前 2 条");
        check(first[1].x == 1 && first[1].y == 1.5, "取出的 POD 值正确");

        check(ring.push(std::span<const pod_point>(sent.data() + 4, 2)) == 2u, "push_bulk 跨边界 2 条");
        std::array<pod_point, 4> rest{};
        check(ring.pop(std::span<pod_point>(rest)) == 4u, "pop_bulk 剩余 4 条");
        for (std::size_t i = 0; i < rest.size(); ++i) {
            check(rest[i].x == static_cast<int>(i) + 2, "跨边界后顺序正确");
        }
    }

    // 2) 非隐式生命周期类型：必须真的构造（std::construct_at）
    {
        frb::spsc_ring<std::string, 4> ring;
        check(ring.push(80, 'a'), "try_emplace 长字符串");
        check(ring.push(80, 'b'), "try_emplace 第二条长字符串");

        std::string out;
        check(ring.pop(out) && out == std::string(80, 'a'), "弹出第一条长字符串");
        check(ring.pop(out) && out == std::string(80, 'b'), "弹出第二条长字符串");
    }

    // 3) 零拷贝 + 析构计数：确认对象是"真的被构造/销毁"，而不是只搬了字节
    {
        {
            frb::spsc_ring<counted, 4> ring;
            check(ring.push(11), "try_emplace counted");
            check(ring.push(22), "try_emplace counted 2");
            check(counted::live > 0, "counted 存活计数 > 0");

            std::array<counted, 2> out{counted{-1}, counted{-1}};
            check(ring.pop(std::span<counted>(out)) == 2u, "pop_bulk counted");
            check(out[0].value == 11 && out[1].value == 22, "counted 值正确");
        }
        check(counted::live == 0, "环析构后没有泄漏的 counted 对象");
    }

    if (failures == 0) {
        std::printf("lifecycle check OK\n");
        return 0;
    }
    std::printf("lifecycle check FAILED（%d 项）\n", failures);
    return 1;
}
