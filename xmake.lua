add_rules("mode.debug", "mode.release")

set_toolchains("mingw", { sdk = "F:/mingw64" })

set_languages("c11", "cxx26")

add_rules("plugin.compile_commands.autoupdate")

-- 依赖目录：默认 F:/xrepo_install（xrepo 布局 <root>/<kind>/<name>/<version>/<hash>），
-- 找不到时回落到 xmake 自己的用户包目录（~/.xmake/packages）。kind: g = gtest。
local pkg_roots = { "F:/xrepo_install" }
local localappdata = os.getenv("LOCALAPPDATA")
if localappdata then
    table.insert(pkg_roots, path.join(localappdata, ".xmake/packages"))
end

local function find_pkg(kind, name)
    for _, root in ipairs(pkg_roots) do
        for _, ver in ipairs(os.dirs(path.join(root, kind, name, "*"))) do
            for _, hash in ipairs(os.dirs(path.join(ver, "*"))) do
                if os.isdir(path.join(hash, "include")) and os.isdir(path.join(hash, "lib")) then
                    return hash
                end
            end
        end
    end
    return nil
end

local gtest_dir = find_pkg("g", "gtest")
if not gtest_dir then
    raise("找不到 gtest：把包装到 F:/xrepo_install，或设置 LOCALAPPDATA 下的 .xmake/packages")
end

-- GoogleTest 套件：核心语义 / 生命周期 / 容量 / 分配器 / 并发完整性
target("frb_test")
    set_kind("binary")
    add_files("src/test/*.cpp")
    add_includedirs("src")
    add_includedirs(path.join(gtest_dir, "include"))
    add_linkdirs(path.join(gtest_dir, "lib"))
    add_links("gtest", "gtest_main")
    add_defines("GTEST_HAS_PTHREAD=0")
    add_cxflags("-freflection", { force = true })
    add_cxflags("-Wall", "-Wextra", "-Wno-unused-parameter")
    add_ldflags("-pthread", "-lstdc++exp", { force = true })
    add_syslinks("winmm", "shlwapi")
    if is_mode("release") then
        set_optimize("fastest")
        add_cxflags("-march=native")
    end

-- 基准：单条吞吐 / 容量扫描 / 载荷扫描 / 往返时延，对照 rigtorp 与 moodycamel。
-- 自带 main，不依赖 Google Benchmark。
target("frb_bench")
    set_kind("binary")
    add_files("src/bench/*.cpp")
    add_includedirs("src")
    add_includedirs("third_party/SPSCQueue-master/include")
    add_includedirs("third_party/readerwriterqueue-master")
    add_cxflags("-freflection", { force = true })
    add_cxflags("-Wall", "-Wextra", "-Wno-unused-parameter")
    add_ldflags("-pthread", "-lstdc++exp", { force = true })
    add_syslinks("winmm", "shlwapi")
    if is_mode("release") then
        set_optimize("fastest")
        add_cxflags("-march=native")
    end

-- 示例程序：examples/*.cpp 每个文件一个可执行 target（frb_example_01 … frb_example_10）。
for _, file in ipairs(os.files("examples/*.cpp")) do
    local base = path.basename(file)
    local name = base:match("^(%d+)") or base
    target("frb_example_" .. name)
        set_kind("binary")
        add_files(file)
        add_includedirs("src")
        add_cxflags("-freflection", { force = true })
        add_cxflags("-Wall", "-Wextra", "-Wno-unused-parameter")
        add_ldflags("-pthread", "-lstdc++exp", { force = true })
        if is_mode("release") then
            set_optimize("fastest")
            add_cxflags("-march=native")
        end
end
