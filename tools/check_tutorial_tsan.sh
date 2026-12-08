#!/usr/bin/env bash
# 验证教程的教学前提：第 3 步必须被 TSan 抓到数据竞争，第 4 步必须干净。
# 用法（容器内）：bash /work/tools/check_tutorial_tsan.sh
set -u
cd /work || exit 1

export TSAN_OPTIONS="exitcode=0"
fail=0

compile() { g++-14 -std=c++23 -O1 -g -pthread -fsanitize=thread "$1" -o "$2"; }

echo "=================== step03：应当有数据竞争"
if compile tutorial/step03_relaxed.cpp s3; then
    setarch x86_64 -R ./s3 > /tmp/s3.log 2>&1
    races=$(grep -c "WARNING: ThreadSanitizer: data race" /tmp/s3.log || true)
    echo "  竞争报告数: $races"
    if [ "$races" -gt 0 ]; then
        echo "  OK：教学前提成立（第 3 步确实不安全）"
    else
        echo "  FAIL：TSan 没抓到，第 3 步的教学前提不成立"
        fail=1
    fi
else
    echo "  BUILD FAILED"
    fail=1
fi

echo "=================== step04：应当 0 竞争"
if compile tutorial/step04_acquire_release.cpp s4; then
    setarch x86_64 -R ./s4 > /tmp/s4.log 2>&1
    races=$(grep -c "WARNING: ThreadSanitizer: data race" /tmp/s4.log || true)
    echo "  竞争报告数: $races"
    if [ "$races" -eq 0 ]; then
        echo "  OK：第 4 步的修复有效"
    else
        echo "  FAIL：第 4 步仍有竞争"
        fail=1
    fi
else
    echo "  BUILD FAILED"
    fail=1
fi

echo "=================== 结果：$([ "$fail" -eq 0 ] && echo ALL_OK || echo SOME_FAILED)"
exit "$fail"
