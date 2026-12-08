#!/usr/bin/env bash
# 在容器内部执行：编译并跑基准。入口是 tools/run_bench_linux.ps1（从 Windows 侧调用）。
#   bash /work/tools/bench_linux_build.sh [filter] [min_time]
set -u
cd /work || exit 1
FILTER="${1:-}"
MIN_TIME="${2:-0.25s}"

g++-14 -std=c++23 -O3 -march=native -DNDEBUG \
    -I src \
    -I third_party/SPSCQueue-master/include \
    -I third_party/readerwriterqueue-master \
    -I third_party/readerwriterqueue-master/benchmarks/ext/folly \
    -I third_party/LFQueue-master/include \
    src/bench/spsc_ring_bench.cpp src/bench/scenarios_bench.cpp \
    -lbenchmark -lbenchmark_main -lpthread -o bench_linux
rc=$?
if [ $rc -ne 0 ]; then
    echo "build failed (rc=$rc)" >&2
    exit $rc
fi

if [ -n "$FILTER" ]; then
    ./bench_linux --benchmark_filter="$FILTER" --benchmark_min_time="$MIN_TIME"
else
    ./bench_linux --benchmark_min_time="$MIN_TIME"
fi
