#!/usr/bin/env bash
# 全量 TSan 跑一遍，然后按 suite 分别重跑以便定位。
cd /work || exit 1
export TSAN_OPTIONS="halt_on_error=1 exitcode=66"
echo "===== full suite"
start=$(date +%s)
timeout 900 setarch x86_64 -R ./test_tsan > /tmp/tsan_all.log 2>&1
rc=$?
echo "rc=$rc elapsed=$(( $(date +%s) - start ))s"
tail -12 /tmp/tsan_all.log
echo "===== per suite"
for s in "SpscRing.*" "SpscRingLifecycle.*" "SpscRingBulk.*" "TypedRing/*.*" "SpscRingConcurrency.*" "SpscRingWait.*" "SpscRingCapacity.*" "SpscRingDyn.*" "SpscRingApi.*"; do
  t0=$(date +%s)
  timeout 600 setarch x86_64 -R ./test_tsan --gtest_filter="$s" > /tmp/tsan_one.log 2>&1
  rc=$?
  line=$(grep -E "^\[  PASSED|^\[  FAILED" /tmp/tsan_one.log | head -1)
  warn=$(grep -c "WARNING: ThreadSanitizer" /tmp/tsan_one.log)
  echo "$s => rc=$rc t=$(( $(date +%s) - t0 ))s tsan_warnings=$warn $line"
  if [ "$rc" -ne 0 ]; then tail -20 /tmp/tsan_one.log; fi
done
