#!/usr/bin/env bash
# 逐个检查不变量（带 VIEW 规范化，状态空间有限），定位是哪一条先被违反。
cd /work || exit 1
for inv in TypeOK ViewsBound Bounded PendingOK SlotsExact; do
  cat > /tmp/one.cfg <<EOF
SPECIFICATION Spec

CONSTANTS
    Capacity = 2
    Values = {1, 2}

INVARIANTS
    $inv

VIEW Normalized

CHECK_DEADLOCK FALSE
EOF
  timeout 120 java -XX:+UseParallelGC -jar /opt/tla2tools.jar formal/SpscRing.tla -config /tmp/one.cfg > "/tmp/inv_$inv.log" 2>&1
  rc=$?
  err=$(grep -m1 '^Error' "/tmp/inv_$inv.log")
  echo "$inv => rc=$rc ${err}"
done
