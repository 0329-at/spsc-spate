add_rules("mode.debug", "mode.release")

set_toolchains("mingw")
set_languages("cxx23")
set_warnings("all", "extra")

-- gtest / benchmark 走 xmake 的标准包管理：优先使用系统级安装
-- （MinGW 的 <prefix>/x86_64-w64-mingw32/{include,lib}，或 MSVC/vcpkg），
-- 找不到时才从源码构建。
add_requires("benchmark")
add_requires("gtest", {configs = {main = true}})
add_requires("mimalloc 3.5.3", {optional = true})

target("spsc")
    set_kind("headeronly")
    add_headerfiles("include/(**.hpp)")
    add_includedirs("include", { public = true })


target("spsc_compare")
    set_kind("binary")
    add_deps("spsc")
    add_files("bench/compare_bench.cpp")
    add_packages("mimalloc")
    add_includedirs(
        "third_party/SPSCQueue-master/include",
        "third_party/readerwriterqueue-master",
        "third_party/LFQueue-master/include")
    set_optimize("fastest")

target("spsc_matrix")
    set_kind("binary")
    add_deps("spsc")
    add_files("bench/compare_matrix.cpp")
    add_packages("mimalloc")
    add_includedirs(
        "third_party/SPSCQueue-master/include",
        "third_party/readerwriterqueue-master",
        "third_party/LFQueue-master/include")
    set_optimize("fastest")

-- 额外维度的对比基准（元素大小 / 批量扫描 / 宽容量扫描 / 速率失配 / 延迟分位数 /
-- 亲和性 / 稳定性）。与上面两个 target 相互独立，二进制名 spsc_dimensions。
target("spsc_dimensions")
    set_kind("binary")
    add_deps("spsc")
    add_files("bench/compare_dimensions.cpp")
    add_packages("mimalloc")
    add_includedirs(
        "third_party/SPSCQueue-master/include",
        "third_party/readerwriterqueue-master",
        "third_party/LFQueue-master/include")
    set_optimize("fastest")

-- 回归测试：单一对象吞吐优先队列（spate 风格批量 flush/prefetch）。
-- `xmake build spsc_spate_test && xmake run spsc_spate_test`，失败即非 0 退出。
target("spsc_spate_test")
    set_kind("binary")
    add_deps("spsc")
    add_files("test/spate_test.cpp")
    add_includedirs("include")
    set_optimize("fastest")
    add_cxflags("-Wall", "-Wextra")
    if is_plat("linux") then
        add_syslinks("pthread")
    end

-- spate 的 Google Benchmark 多角度对比（批量扫描 / 元素大小 / 容量扫描 /
-- 零拷贝 vs 拷贝 / 单元素往返延迟 / 生产消费速率失配 / 稳定性）。
-- `xmake build -y spsc_spate_gbench && xmake run spsc_spate_gbench --benchmark_filter=Bulk`
target("spsc_spate_gbench")
    set_kind("binary")
    add_deps("spsc")
    add_files("bench/spate_gbench.cpp")
    add_packages("benchmark")
    add_links("benchmark_main")
    add_includedirs(
        "include",
        "third_party/SPSCQueue-master/include",
        "third_party/readerwriterqueue-master",
        "third_party/LFQueue-master/include")
    add_defines("BENCHMARK_STATIC_DEFINE")
    if is_plat("windows") then
        add_syslinks("shlwapi")
    end
    set_optimize("fastest")

-- gtest 版 API 正确性测试：按公开 API 分组（Capacity / Visibility / Bounds /
-- Wrap / Bulk / ZeroCopy / Lifetime / Close / Observer / Randomized / Threaded），
-- 每组都含正常路径与边界，并独立断言 flush 可见性 / 窗口快照 / release 复用 /
-- 未 flush 不可读 这四类不变量。
-- `xmake build -y spsc_spate_gtest && xmake run spsc_spate_gtest`。
target("spsc_spate_gtest")
    set_kind("binary")
    add_deps("spsc")
    add_files("test/spate_gtest_api.cpp")
    add_packages("gtest")
    add_links("gtest_main")
    add_includedirs("include")
    set_optimize("fastest")
    if is_plat("linux") then
        add_syslinks("pthread")
    end
