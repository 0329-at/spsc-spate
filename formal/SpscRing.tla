---------------------------- MODULE SpscRing ----------------------------
\* spsc_ring 的抽象模型：与 formal/explore.py 的模型 A 平行。
\*
\* 抽象约定（与 formal/README.md §4 的局限一致）：
\*   * 每个位置顺序一致（不建模 store buffer / 乱序），
\*     只把"交叉线程读到的索引可能滞后"显式建模成 ReloadTail / ReloadHead 的取值区间；
\*   * 生产者先占槽（pending，对应真实代码里 reserve() 的 placement new）、再写内容、
\*     最后发布 H；消费者只读 [T, H) 区间。
\*   * 槽位取值：0 = 空、-1 = 已占但未发布、k>0 = 已写好的值。
\*
\* 这个规格的用途：让 TLC 检查
\*   (1) 只用 H - PH < Capacity 做判满，是否仍能保证 H - T <= Capacity（不覆盖未读）；
\*   (2) 槽位占用状态是否恰好等于 [T, H) ∪ {pending}（没有幻读、没有漏删）。
\* 内存序由 formal/README.md §3 的 Dekker 论证负责，不在本规格范围内。
\* 状态空间用 VIEW Normalized 归一化（四个游标同减最小值 + 槽数组旋转），否则游标无界。
\* -----------------------------------------------------------------------
EXTENDS Naturals, Integers, FiniteSets, TLC

CONSTANTS Capacity, Values

ASSUME Capacity \in Nat /\ Capacity >= 1
ASSUME Values # {}

VARIABLES H, T, PH, CH, slots, pending

vars == <<H, T, PH, CH, slots, pending>>

Idx(i) == i % Capacity

init ==
    /\ H = 0
    /\ T = 0
    /\ PH = 0
    /\ CH = 0
    /\ slots = [i \in 0 .. Capacity - 1 |-> 0]
    /\ pending = -1

\* 生产者：判满只看本地缓存 PH —— 这正是实现里的做法；占槽立即生效（reserve 里 placement new）
Reserve ==
    /\ pending = -1
    /\ H - PH < Capacity
    /\ slots[Idx(H)] = 0
    /\ pending' = H
    /\ slots' = [slots EXCEPT ![Idx(H)] = -1]
    /\ UNCHANGED <<H, T, PH, CH>>

Write(v) ==
    /\ v \in Values
    /\ pending = H
    /\ slots[Idx(H)] = -1
    /\ slots' = [slots EXCEPT ![Idx(H)] = v]
    /\ UNCHANGED <<H, T, PH, CH, pending>>

Publish ==
    /\ pending = H
    /\ slots[Idx(H)] # 0          \* 不能发布空槽
    /\ slots[Idx(H)] # -1         \* 也不能发布"占了但没写"的槽
    /\ H' = H + 1
    /\ pending' = -1
    /\ UNCHANGED <<T, PH, CH, slots>>

\* 生产者读 tail_（acquire）：拿到 [PH, T] 之间的某个值
ReloadTail ==
    /\ PH' \in PH .. T
    /\ UNCHANGED <<H, T, CH, slots, pending>>

\* 消费者读 head_（acquire）：拿到 [CH, H] 之间的某个值
ReloadHead ==
    /\ CH' \in CH .. H
    /\ UNCHANGED <<H, T, PH, slots, pending>>

Pop ==
    /\ CH > T
    /\ T < H
    /\ slots[Idx(T)] # 0
    /\ slots' = [slots EXCEPT ![Idx(T)] = 0]
    /\ T' = T + 1
    /\ UNCHANGED <<H, PH, CH, pending>>

Next ==
    \/ Reserve
    \/ \E v \in Values : Write(v)
    \/ Publish
    \/ ReloadTail
    \/ ReloadHead
    \/ Pop

Spec == init /\ [][Next]_vars

\* -----------------------------------------------------------------------
\* 不变量
TypeOK ==
    /\ H \in Nat
    /\ T \in Nat
    /\ PH \in Nat
    /\ CH \in Nat
    /\ pending \in {-1} \cup Nat

ViewsBound ==
    /\ PH <= T      \* I2：生产者缓存只低估已消费量
    /\ CH <= H      \* I3：消费者缓存只低估已生产量

Bounded ==
    H - T <= Capacity        \* I1：不覆盖未读元素

PendingOK ==
    pending = -1 \/ pending = H

SlotOccupied(i) == slots[i] # 0

SlotsExact ==
    \A i \in 0 .. Capacity - 1 :
        SlotOccupied(i) <=>
            ( \E k \in 0 .. H : T <= k /\ k < H /\ k % Capacity = i )
            \/ ( pending # -1 /\ pending % Capacity = i )

\* 已发布的槽里必须是真值，不能是"空"或"占位"
PublishedAreReal ==
    \A k \in 0 .. H : T <= k /\ k < H => slots[k % Capacity] \notin {0, -1}

AllInvariants ==
    /\ TypeOK
    /\ ViewsBound
    /\ Bounded
    /\ PendingOK
    /\ SlotsExact
    /\ PublishedAreReal

\* -----------------------------------------------------------------------
\* 状态空间规范化：四个游标同减最小值、槽数组同步旋转（与 explore.py 的 canon() 一致）。
MinOfFour(a, b, c, d) ==
    LET m1 == IF a < b THEN a ELSE b
        m2 == IF c < d THEN c ELSE d
    IN IF m1 < m2 THEN m1 ELSE m2

Rotate(s, k) ==
    [i \in 0 .. Capacity - 1 |-> s[(i + k) % Capacity]]

Normalized ==
    LET m == MinOfFour(H, T, PH, CH)
    IN << H - m, T - m, PH - m, CH - m,
          IF pending = -1 THEN -1 ELSE pending - m,
          Rotate(slots, m) >>

====
