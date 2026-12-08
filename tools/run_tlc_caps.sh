#!/usr/bin/env bash
# 对多个容量跑 TLC，确认不变量在"归一化后"的有限空间内成立。
cd /work || exit 1
for cap in 2 3 4; do
  cat > /tmp/cap.cfg <<EOF
SPECIFICATION Spec

CONSTANTS
    Capacity = $cap
    Values = {1, 2}

INVARIANTS
    AllInvariants

VIEW Normalized

CHECK_DEADLOCK FALSE
EOF
  timeout 300 java -XX:+UseParallelGC -jar /opt/tla2tools.jar formal/SpscRing.tla -config /tmp/cap.cfg -workers 4 > "/tmp/tlc_cap$cap.log" 2>&1
  rc=$?
  line=$(grep -m1 'states generated' "/tmp/tlc_cap$cap.log")
  depth=$(grep -m1 'depth of the complete' "/tmp/tlc_cap$cap.log")
  echo "capacity=$cap rc=$rc | $line | $depth"
done
