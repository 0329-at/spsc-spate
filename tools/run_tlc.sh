#!/usr/bin/env bash
# 跑 TLC（带 VIEW 规范化的版本），把关键行抓出来。
cd /work || exit 1
timeout 300 java -XX:+UseParallelGC -jar /opt/tla2tools.jar formal/SpscRing.tla -config formal/SpscRing.cfg -workers 4 > /tmp/tlc.log 2>&1
echo "rc=$?"
grep -E 'Error|violat|generated|distinct|Finished|depth of' /tmp/tlc.log | tail -10
echo '--- head ---'
sed -n '10,22p' /tmp/tlc.log
