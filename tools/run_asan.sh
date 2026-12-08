#!/usr/bin/env bash
# ASan + UBSan 构建并跑全量测试（与 TSan 不能同时开）。
cd /work || exit 1
g++-14 -std=c++23 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -pthread \
    -I src src/test/spsc_ring_test.cpp src/test/spsc_ring_runtime_test.cpp \
    -lgtest -lgtest_main -o /work/test_asan 2>/tmp/asan_build.log
echo "build_rc=$?"
grep -c 'error:' /tmp/asan_build.log
ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
    setarch x86_64 -R ./test_asan > /tmp/asan.log 2>&1
echo "run_rc=$?"
tail -8 /tmp/asan.log
echo "--- sanitizer reports ---"
grep -E 'ERROR: (AddressSanitizer|LeakSanitizer)|runtime error:' /tmp/asan.log | head -10
