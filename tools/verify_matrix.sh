#!/usr/bin/env bash
# 一条命令跑完四套验证：GCC 14 TSan、ASan+UBSan+LSan、Clang 18 TSan、Clang 18 C++20。
# 用法（容器内）：bash /work/tools/verify_matrix.sh
set -u
cd /work || exit 1
export TSAN_OPTIONS="halt_on_error=1 exitcode=66"
fail=0
src="src/test/spsc_ring_test.cpp src/test/spsc_ring_runtime_test.cpp"

report() { # $1=tag $2=logfile $3=warn_pattern
    grep -E "^\[  PASSED|^\[  FAILED|^\[==========\] .* ran" "$2" | tail -3
    if [ -n "${3:-}" ]; then
        echo "    $1 sanitizer warnings: $(grep -c "$3" "$2" || true)"
    fi
}

echo "=================== 1) GCC 14 TSan"
if g++-14 -std=c++23 -O1 -g -pthread -fsanitize=thread -DGTEST_HAS_PTHREAD=0 -Isrc $src -lgtest -lgtest_main -o test_tsan; then
    timeout 900 setarch x86_64 -R ./test_tsan > /tmp/t.log 2>&1; rc=$?
    report "tsan" /tmp/t.log "WARNING: ThreadSanitizer"
    echo "    rc=$rc"; [ "$rc" -ne 0 ] && fail=1
else
    echo "    BUILD FAILED"; fail=1
fi

echo "=================== 2) GCC 14 ASan+UBSan+LSan"
if g++-14 -std=c++23 -O1 -g -pthread -fsanitize=address,undefined -fno-sanitize-recover=undefined -DGTEST_HAS_PTHREAD=0 -Isrc $src -lgtest -lgtest_main -o test_asan; then
    ASAN_OPTIONS=detect_leaks=1 timeout 900 ./test_asan > /tmp/a.log 2>&1; rc=$?
    report "asan" /tmp/a.log "ERROR: \(Address\|Leak\)Sanitizer\|runtime error"
    echo "    rc=$rc"; [ "$rc" -ne 0 ] && fail=1
else
    echo "    BUILD FAILED"; fail=1
fi

echo "=================== 3) Clang 18 TSan"
if clang++-18 -std=c++23 -O1 -g -pthread -fsanitize=thread -DGTEST_HAS_PTHREAD=0 -Isrc $src -lgtest -lgtest_main -o test_tsan_clang; then
    timeout 900 setarch x86_64 -R ./test_tsan_clang > /tmp/c.log 2>&1; rc=$?
    report "clang-tsan" /tmp/c.log "WARNING: ThreadSanitizer"
    echo "    rc=$rc"; [ "$rc" -ne 0 ] && fail=1
else
    echo "    BUILD FAILED"; fail=1
fi

echo "=================== 4) Clang 18 C++20（降级编译）"
if clang++-18 -std=c++20 -O1 -g -pthread -DGTEST_HAS_PTHREAD=0 -Isrc $src -lgtest -lgtest_main -o test_cxx20; then
    timeout 900 ./test_cxx20 > /tmp/c20.log 2>&1; rc=$?
    report "c++20" /tmp/c20.log ""
    echo "    rc=$rc"; [ "$rc" -ne 0 ] && fail=1
else
    echo "    BUILD FAILED"; fail=1
fi

echo "=================== 结果：$([ "$fail" -eq 0 ] && echo ALL_OK || echo SOME_FAILED)"
exit "$fail"
