#!/usr/bin/env bash
# 用 C++20 标准实际编译并运行全量测试（验证"降级可用"不只是能过语法检查）。
cd /work || exit 1
clang++-18 -std=c++20 -O2 -pthread -I src \
    src/test/spsc_ring_test.cpp src/test/spsc_ring_runtime_test.cpp \
    -lgtest -lgtest_main -o /work/test_cxx20 2>/tmp/cxx20_build.log
echo "build_rc=$?"
grep -c 'error:' /tmp/cxx20_build.log || true
./test_cxx20 > /tmp/cxx20_run.log 2>&1
echo "run_rc=$?"
tail -3 /tmp/cxx20_run.log
