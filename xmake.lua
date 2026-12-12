add_rules("mode.debug", "mode.release")

set_toolchains("mingw")
set_languages("cxx23")
set_warnings("all", "extra")

add_requires("benchmark 1.9.5", {optional = true})
add_requires("gtest 1.18.0", {configs = {main = true}, optional = true})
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

-- 回归测试：单一对象吞吐优先队列（yring 风格批量 flush/prefetch）。
-- `xmake build spsc_yring_test && xmake run spsc_yring_test`，失败即非 0 退出。
target("spsc_yring_test")
    set_kind("binary")
    add_deps("spsc")
    add_files("test/yring_test.cpp")
    add_includedirs("include")
    set_optimize("fastest")
    add_cxflags("-Wall", "-Wextra")
    if is_plat("linux") then
        add_syslinks("pthread")
    end

-- 本机 xmake 包缓存里已有预编译的 gtest / benchmark，但从源码重装会失败
-- （缺 Visual Studio）。这里直接引用已安装的产物，避免触发重装。
local function _pkg_dir(root)
    local dirs = os.dirs(root .. "/*")
    if dirs and #dirs > 0 then return dirs[1] end
    return nil
end
local _base = path.join(os.getenv("LOCALAPPDATA") or (os.getenv("USERPROFILE") .. "/AppData/Local"), ".xmake/packages")
local _gtest = _pkg_dir(_base .. "/g/gtest/v1.18.0")
local _bench = _pkg_dir(_base .. "/b/benchmark/v1.9.5")

-- yring 的 Google Benchmark 多角度对比（批量扫描 / 元素大小 / 容量扫描 /
-- 零拷贝 vs 拷贝 / 单元素往返延迟 / 生产消费速率失配 / 稳定性）。
-- 与 spsc_yring_gtest 一样，直接引用 xmake 包缓存里已装好的 benchmark 1.9.5
-- 产物：`add_packages("benchmark")` 会触发从源码重装（缺 Visual Studio）而失败。
-- `xmake build -y spsc_yring_gbench && xmake run spsc_yring_gbench --benchmark_filter=Bulk`
target("spsc_yring_gbench")
    set_kind("binary")
    add_deps("spsc")
    add_files("bench/yring_gbench.cpp")
    add_includedirs(
        "include",
        "third_party/SPSCQueue-master/include",
        "third_party/readerwriterqueue-master",
        "third_party/LFQueue-master/include")
    add_defines("BENCHMARK_STATIC_DEFINE")
    if _bench then
        add_includedirs(_bench .. "/include")
        add_linkdirs(_bench .. "/lib")
        add_links("benchmark_main", "benchmark")
        add_syslinks("shlwapi")
    end
    set_optimize("fastest")

-- gtest 版 API 正确性测试：按公开 API 分组（Capacity / Visibility / Bounds /
-- Wrap / Bulk / ZeroCopy / Lifetime / Close / Observer / Randomized / Threaded），
-- 每组都含正常路径与边界，并独立断言 flush 可见性 / 窗口快照 / release 复用 /
-- 未 flush 不可读 这四类不变量。
-- `xmake build -y spsc_yring_gtest && xmake run spsc_yring_gtest`。
target("spsc_yring_gtest")
    set_kind("binary")
    add_deps("spsc")
    add_files("test/yring_gtest_api.cpp")
    add_includedirs("include")
    if _gtest then
        add_includedirs(_gtest .. "/include")
        add_linkdirs(_gtest .. "/lib")
        add_links("gtest_main", "gtest")
    end
    set_optimize("fastest")
    if is_plat("linux") then
        add_syslinks("pthread")
    end
