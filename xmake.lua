-- spate — 吞吐优先的有界 SPSC 环形队列（单头文件、单对象）。
--
-- target 一览：
--   spate             头文件库本体（唯一需要安装/发布的 target）
--   spate_gtest       API 正确性用例（85 个）        —— 可选依赖 gtest
--   spate_gbench      Google Benchmark 对比基准      —— 可选依赖 benchmark
--   spate_dimensions  手动多维度跨库基准（输出 CSV）  —— 无第三方依赖
--
-- 测试与基准都设了 set_default(false)：默认构建不编译它们，只有显式点名才会构建。
--
-- 常用命令：
--   xmake run spate_gtest         # 按需构建并运行用例
--   xmake build spate_gbench spate_dimensions
--   xmake install -o dist         # 只安装头文件到 dist/include
--   xmake f -c --no_exceptions=y  # 关闭异常路径（无法规整的容量直接 abort）

set_project("spate")
set_version("0.1.0")
set_xmakever("2.8.0")
set_description("Throughput-first bounded SPSC ring queue: one object, one header")

add_rules("mode.debug", "mode.release")

-- Keep compile_commands.json up to date for clangd/clice.
add_rules("plugin.compile_commands.autoupdate")

set_languages("cxx23")
set_warnings("all", "extra")

-- 测试与基准依赖一律可选：取不到就跳过对应 target，库本身始终能单独构建。
add_requires("benchmark", {optional = true})
add_requires("gtest", {configs = {main = true}, optional = true})

-- 库自身的编译开关。
option("no_exceptions")
    set_default(false)
    set_showmenu(true)
    set_description("禁用 C++ 异常路径，定义 SPSC_SPATE_NO_EXCEPTIONS")
option_end()

-- 对比基准用到的三个上游库；只 vendored 被 include 的头文件，见 third_party/PATCHES.md。
local function add_third_party_includes()
    add_includedirs(
        "third_party/SPSCQueue-master/include",
        "third_party/readerwriterqueue-master",
        "third_party/LFQueue-master/include")
end

-- 基准/测试的共同设置：这些二进制始终按最快优化构建，测量才有意义。
local function setup_aux_target(name, file)
    target(name)
        set_kind("binary")
        add_files(file)
        add_deps("spate")
        set_optimize("fastest")
        set_default(false)
        if is_plat("linux") then
            add_syslinks("pthread")
        end
        
        if is_plat("linux") or (is_plat("windows") and is_config("toolchain", "mingw")) then
            add_ldflags("-lstdc++exp")
        end
        -- MSVC 会对 alignas 成员的填充报 C4324（这正是我们想要的布局），降到噪声以下。
        if is_config("toolchain", "msvc") then
            add_cxflags("/wd4324")
        end
end

target("spate")
    set_kind("headeronly")
    add_headerfiles("include/(spsc/*.hpp)")
    add_includedirs("include", {public = true})
    if has_config("no_exceptions") then
        add_defines("SPSC_SPATE_NO_EXCEPTIONS", {public = true})
    end

if has_package("gtest") then
    setup_aux_target("spate_gtest", "test/spate_gtest_api.cpp")
    target("spate_gtest")
        add_packages("gtest")
        add_links("gtest_main")
end

if has_package("benchmark") then
    setup_aux_target("spate_gbench", "bench/spate_gbench.cpp")
    target("spate_gbench")
        add_packages("benchmark")
        add_links("benchmark_main")
        add_defines("BENCHMARK_STATIC_DEFINE")
    add_third_party_includes()
    if is_plat("windows") then
        add_syslinks("shlwapi")
    end
end

-- 多维度套件用 Windows 的 GetLogicalProcessorInformationEx 选核/绑核，只能在 Windows 上构建。
if is_plat("windows") then
    setup_aux_target("spate_dimensions", "bench/compare_dimensions.cpp")
    add_third_party_includes()
end

-- 可运行示例：examples/ 下的每个 .cpp 都自带 main，`xmake run spate_<name>` 即可。
for _, name in ipairs({"quickstart", "patterns"}) do
    setup_aux_target("spate_" .. name, "examples/" .. name .. ".cpp")
end
