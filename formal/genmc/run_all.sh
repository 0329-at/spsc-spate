#!/bin/sh
# run_all.sh -- spate GenMC 验证集：主协议 / 自旋 / 不变量 / 阴性对照（32 个用例）
# 在容器内执行： sh /root/work/spate/run_all.sh
# 每个用例 120s 硬超时，避免个别状态空间爆炸的配置卡住整轮；
# 全部原始输出追加写入 logs/all.log（同时回显到 stdout）。
cd /root/work/spate || exit 1
export PATH=/usr/lib/llvm-20/bin:$PATH
G=/usr/local/bin/genmc
mkdir -p logs
LOG=logs/all.log
: > "$LOG"

run() {
  n=$1; shift
  t0=$(date +%s%N)
  {
    echo "########## $n ##########"
    echo "CMD: genmc --v2 -- $*"
    /usr/bin/timeout 120 $G --v2 -- "$@" 2>&1
    echo "EXIT=$?"
  } | tee -a "$LOG"
  t1=$(date +%s%N)
  echo "WALL_MS=$(( (t1 - t0) / 1000000 ))" | tee -a "$LOG"
  echo | tee -a "$LOG"
}

echo "GenMC version:" | tee -a "$LOG"
$G --version 2>&1 | tee -a "$LOG"
echo | tee -a "$LOG"

# ---- 主协议：CAP × ROUNDS × BATCH ----
run "A01 C2R2B1 driver"  -DCAP=2 -DROUNDS=2 -DBATCH=1 sp_driver.cpp
run "A02 C2R3B1 driver"  -DCAP=2 -DROUNDS=3 -DBATCH=1 sp_driver.cpp
run "A03 C2R4B1 driver"  -DCAP=2 -DROUNDS=4 -DBATCH=1 sp_driver.cpp
run "A04 C4R2B1 driver"  -DCAP=4 -DROUNDS=2 -DBATCH=1 sp_driver.cpp
run "A05 C4R3B1 driver"  -DCAP=4 -DROUNDS=3 -DBATCH=1 sp_driver.cpp
run "A06 C4R4B1 driver"  -DCAP=4 -DROUNDS=4 -DBATCH=1 sp_driver.cpp
run "A07 C2R2B2 driver"  -DCAP=2 -DROUNDS=2 -DBATCH=2 sp_driver.cpp
run "A08 C2R3B2 driver"  -DCAP=2 -DROUNDS=3 -DBATCH=2 sp_driver.cpp
run "A09 C4R2B2 driver"  -DCAP=4 -DROUNDS=2 -DBATCH=2 sp_driver.cpp
run "A10 C4R3B2 driver"  -DCAP=4 -DROUNDS=3 -DBATCH=2 sp_driver.cpp
run "A11 C4R4B2 driver"  -DCAP=4 -DROUNDS=4 -DBATCH=2 sp_driver.cpp
run "A12 C2R4B2 driver"  -DCAP=2 -DROUNDS=4 -DBATCH=2 sp_driver.cpp

# ---- 自旋加强 ----
run "S01 C2R2B1 spin"    -DCAP=2 -DROUNDS=2 -DBATCH=1 sp_spin.cpp
run "S02 C4R2B1 spin"    -DCAP=4 -DROUNDS=2 -DBATCH=1 sp_spin.cpp

# ---- 六条不变量 ----
run "I1a inv1 C2 noflush" -DCAP=2 -DROUNDS=2 sc_inv1_noflush.cpp
run "I1b inv1 C4 noflush" -DCAP=4 -DROUNDS=3 sc_inv1_noflush.cpp
run "I2a inv2 C2 snapshot" -DCAP=2 -DROUNDS=2 sc_inv2_snapshot.cpp
run "I2b inv2 C4 snapshot" -DCAP=4 -DROUNDS=3 sc_inv2_snapshot.cpp
run "I3a inv3 C2 nooverwrite" -DCAP=2 sc_inv3_nooverwrite.cpp
run "I3b inv3 C4 nooverwrite" -DCAP=4 sc_inv3_nooverwrite.cpp
run "I4a inv4 C2 reuse"  -DCAP=2 sc_inv4_reuse.cpp
run "I4b inv4 C4 reuse"  -DCAP=4 sc_inv4_reuse.cpp
run "I5a inv5 C2R2B1 noloss" -DCAP=2 -DROUNDS=2 -DBATCH=1 sc_inv5_noloss.cpp
run "I5b inv5 C4R4B1 noloss" -DCAP=4 -DROUNDS=4 -DBATCH=1 sc_inv5_noloss.cpp
run "I6a inv6 C2R2B1 sync" -DCAP=2 -DROUNDS=2 -DBATCH=1 sc_inv6_sync.cpp
run "I6b inv6 C4R2B1 sync" -DCAP=4 -DROUNDS=2 -DBATCH=1 sc_inv6_sync.cpp

echo "===== NEGATIVE CONTROL (must FAIL) =====" | tee -a "$LOG"
run "B1 relaxed-flush C2R2B1" -DCAP=2 -DROUNDS=2 -DBATCH=1 -DSPATE_BUG_RELAXED_FLUSH sp_driver.cpp
run "B2 no-flush C2R2B1"      -DCAP=2 -DROUNDS=2 -DBATCH=1 -DSPATE_BUG_NOFLUSH sc_inv5_noloss.cpp
run "B3 relaxed-prefetch C2R2B1" -DCAP=2 -DROUNDS=2 -DBATCH=1 -DSPATE_BUG_RELAXED_PREFETCH sp_driver.cpp
run "B4 relaxed-refill C2R4B1"   -DCAP=2 -DROUNDS=4 -DBATCH=1 -DSPATE_BUG_RELAXED_REFILL sp_driver.cpp
run "B5 relaxed-refill C4R4B2"   -DCAP=4 -DROUNDS=4 -DBATCH=2 -DSPATE_BUG_RELAXED_REFILL sp_driver.cpp
run "B6 relaxed-flush C2R4B1"    -DCAP=2 -DROUNDS=4 -DBATCH=1 -DSPATE_BUG_RELAXED_FLUSH sp_driver.cpp

echo "===== DONE =====" | tee -a "$LOG"
