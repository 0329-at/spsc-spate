#!/usr/bin/env bash
# 用 Clang 18 做第二编译器验证：c++23 编译、TSan、以及 C++20/C++23 降级编译检查。
set -u
cd /work || exit 1

echo "===== 1) clang++-18 c++23 + TSan 构建"
clang++-18 -std=c++23 -O1 -g -fsanitize=thread -fno-omit-frame-pointer -pthread \
    -I src src/test/spsc_ring_test.cpp src/test/spsc_ring_runtime_test.cpp \
    -lgtest -lgtest_main -o /work/test_clang_tsan 2>/tmp/clang_build.log
echo "build_rc=$?"
grep -c 'error:' /tmp/clang_build.log || true
grep -m3 'warning:' /tmp/clang_build.log || true

echo "===== 2) clang TSan 运行"
if [ -x /work/test_clang_tsan ]; then
  TSAN_OPTIONS=halt_on_error=1 setarch x86_64 -R ./test_clang_tsan > /tmp/clang_tsan.log 2>&1
  echo "run_rc=$?"
  tail -3 /tmp/clang_tsan.log
  grep -c 'WARNING: ThreadSanitizer' /tmp/clang_tsan.log || true
fi

echo "===== 3) 语言标准降级（只编译不运行）"
for std in c++20 c++23; do
  clang++-18 -std=$std -O1 -pthread -I src -fsyntax-only \
      src/test/spsc_ring_test.cpp src/test/spsc_ring_runtime_test.cpp > "/tmp/$std.log" 2>&1
  echo "-- $std rc=$?"
  grep -m2 'error:' "/tmp/$std.log" || true
done
