#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
export LC_ALL=C

cd -- "$(dirname -- "${BASH_SOURCE[0]}")"
checker=${GENMC:-genmc}

# 选项取 GenMC v0.20.0 手册确认的单短横形式；"--" 之后是传给 clang 的编译参数。
check() {
    local label=$1 expected=$2 limit_s=$3 rc=0 log
    shift 3
    printf '\n=== %s ===\n' "$label"
    log=$(timeout "${limit_s}s" "$checker" -rc11 -mode=verify --v2 -- \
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
        # 只认可模型自带的断言：崩溃、编译失败或其它错误都不算检出。
        if [[ $rc != 0 ]] && grep -Eq 'Assertion violation: .*spate_[a-z_]+' <<< "$log"; then
            return 0
        fi
    fi
    printf '%s: unexpected verification result (exit %s)\n' "$label" "$rc" >&2
    return 1
}

# 容量 2 与 4：正常与逻辑游标回绕。
for capacity in 2 4; do
    check "normal-cap-$capacity" pass 90 "-DCAP=$capacity"
    check "wrap-cap-$capacity" pass 90 "-DCAP=$capacity" -DSPATE_WRAP_CURSOR
done

# 边界幂等：重复 flush / release / prefetch 不得改变协议。
check "repeat-boundaries-cap-2" pass 90 -DCAP=2 -DSPATE_REPEAT_BOUNDARIES

# 多轮复用：消费者 release 后生产者写回同一批槽位，验证不会覆盖未归还的槽。
check "multi-round-cap-2" pass 150 -DCAP=2 -DPRODUCE_ROUNDS=3

# 更大容量：部分写入更频繁，状态空间也更大，单独给更长的上限。
check "normal-cap-8" pass 240 -DCAP=8 -DROUNDS=4

# 阴性对照一：finished 的两次读取倒序。
check "broken-done-cap-2" fail 90 -DCAP=2 -DSPATE_BROKEN_DONE_ORDER

# 阴性对照二：release 不真正归还槽位，生产者复用时应被检出。
check "broken-reclaim-cap-2" fail 150 -DCAP=2 -DPRODUCE_ROUNDS=3 -DSPATE_BROKEN_NO_RECLAIM
