#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C

cd -- "$(dirname -- "${BASH_SOURCE[0]}")"
checker=${GENMC:-genmc}

# 选项取 GenMC v0.20.0 手册确认的单短横形式；"--" 之后是传给 clang 的编译参数。
check() {
    local label=$1 expected=$2 rc=0 log
    shift 2
    printf '\n=== %s ===\n' "$label"
    log=$(timeout 180s "$checker" -rc11 -mode=verify --v2 -- \
        -std=c++23 -DSPATE_GENMC "$@" sp_auto_batch.cpp 2>&1) || rc=$?
    printf '%s\n' "$log"

    if [[ $expected == pass ]]; then
        # 必须真实完成穷举：无错误报告、无异常退役，且执行数非零。
        if [[ $rc == 0 ]] &&
            grep -Fq 'No errors were detected' <<< "$log" &&
            ! grep -Eq 'Assertion violation:|Error detected:' <<< "$log" &&
            grep -Eq '^Number of complete executions explored: [1-9][0-9]*$' <<< "$log"; then
            return 0
        fi
    else
        # 只认可目标断言：崩溃、编译失败或其它错误都不算检出。
        if [[ $rc != 0 ]] &&
            grep -Eq 'Assertion violation: .*spate_premature_done' <<< "$log"; then
            return 0
        fi
    fi
    printf '%s: unexpected verification result (exit %s)\n' "$label" "$rc" >&2
    return 1
}

for capacity in 2 4; do
    check "normal-cap-$capacity" pass "-DCAP=$capacity"
    check "wrap-cap-$capacity" pass "-DCAP=$capacity" -DSPATE_WRAP_CURSOR
done
check broken-done-cap-2 fail -DCAP=2 -DSPATE_BROKEN_DONE_ORDER
