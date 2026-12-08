// 三种概念的分界：trivial / trivially copyable / implicit lifetime（P2674）。
//
// C++26 P3247R2 弃用了 std::is_trivial（连 is_trivial_v 一起），所以这里**不用**它：
// 想看"是否 trivial"就用三个具体 trait 拼出来（本文件里的 trivial_equiv 列），
// 想判"能不能 memcpy"就看 trivially copyable / trivially copy assignable。
//
// 编译：g++ -std=c++26 -Wall -Wextra tools/trivial_probe.cpp && ./a.exe
#include <cstdio>
#include <string>
#include <type_traits>

struct pod_point {
    int    x;
    double y;
};

// 默认构造平凡、拷贝构造非平凡：不是 trivially copyable，但有平凡的合格构造函数
// → 仍是隐式生命周期类型（start_lifetime_as 可用，memcpy 不可用）。
struct trivial_default_nontrivial_copy {
    int x;
    trivial_default_nontrivial_copy() = default;
    trivial_default_nontrivial_copy(const trivial_default_nontrivial_copy& o) noexcept : x(o.x) {}
};

// P3247R2 自己举的例子：trivially copyable，但**不可赋值**。
// 所以"用 memcpy 替代赋值"必须查 is_trivially_copy_assignable，不能只看 is_trivially_copyable。
struct const_member {
    const int i;
};

// 用户提供的默认构造函数 → 不 trivial；但拷贝/析构都平凡 → trivially copyable。
// 这正是本库接受、并且批量路径仍走 memcpy 的载荷类型。
struct nontrivial_default_ctor {
    int v;
    nontrivial_default_ctor() noexcept : v(0) {}
    explicit nontrivial_default_ctor(int x) noexcept : v(x) {}
};

template <class T>
constexpr bool trivial_equiv = std::is_trivially_default_constructible_v<T> &&
                                std::is_trivially_copyable_v<T> && std::is_trivially_destructible_v<T>;

template <class T>
void report(const char* name) {
    std::printf("%-34s trivial=%d trivial_copy=%d implicit_life=%d trivial_copy_assignable=%d\n", name,
                static_cast<int>(trivial_equiv<T>), static_cast<int>(std::is_trivially_copyable_v<T>),
                static_cast<int>(std::is_implicit_lifetime_v<T>), static_cast<int>(std::is_trivially_copy_assignable_v<T>));
}

int main() {
    report<int>("int");
    report<pod_point>("pod_point");
    report<trivial_default_nontrivial_copy>("trivial_default_nontrivial_copy");
    report<const_member>("const_member");
    report<nontrivial_default_ctor>("nontrivial_default_ctor");
    report<std::string>("std::string");
    return 0;
}
