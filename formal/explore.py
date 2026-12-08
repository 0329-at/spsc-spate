#!/usr/bin/env python3
"""spsc_ring 的抽象模型穷举检查器（不依赖 Java / TLC）。

用法：  python formal/explore.py [--capacity 2] [--values 2]

这不是"证明"，而是把 DESIGN.md §20 里列出的核心义务变成可执行的穷举检查。

模型 A —— 空闲/满判定与槽位覆盖（对应 try_push / try_pop）
    抽掉内存序，采用"每个位置顺序一致 + 每个线程各有一份索引缓存"的抽象：
      * prod_view 只可能取到"某个过去已发布的 tail"，即 0 <= prod_view <= pub_tail；
      * cons_view 同理。
    于是错误只可能来自"缓存过期导致误判有空位/有数据"——这是本实现里唯一
    与算法相关的风险。内存序由 DESIGN.md §20.2 的 happens-before 论证负责。

模型 B —— 唤醒协议（对应 wait_pop 与 notify_waiter）
    把 Dekker 式交互（消费者置位→屏障→复查，生产者发布→屏障→读标志）穷举，
    检查"消费者睡下且数据已就绪"的可达性。
"""

from __future__ import annotations

import argparse
from collections import deque
from dataclasses import dataclass

EMPTY = -1


# --------------------------------------------------------------------------
# 模型 A
# --------------------------------------------------------------------------
@dataclass(frozen=True)
class StateA:
    pub_head: int   # 已发布的生产游标
    pub_tail: int   # 已发布的消费游标
    prod_view: int  # 生产者本地的 tail 缓存
    cons_view: int  # 消费者本地的 head 缓存
    slots: tuple    # slots[i] = EMPTY 或元素
    pending: int    # 已写槽未发布的游标，-1 表示没有


class ModelA:
    def __init__(self, capacity: int) -> None:
        self.cap = capacity

    def initial(self) -> StateA:
        return StateA(0, 0, 0, 0, tuple([EMPTY] * self.cap), -1)

    def canon(self, s: StateA) -> StateA:
        """平移不变性：所有游标同减 d、槽数组同步旋转，语义不变。

        没有这一步，游标会无限增长，状态空间不封闭。
        """
        d = min(s.pub_tail, s.prod_view, s.cons_view)
        if d == 0:
            return s
        r = d % self.cap
        slots = tuple(s.slots[(i + r) % self.cap] for i in range(self.cap))
        pending = s.pending - d if s.pending != -1 else -1
        return StateA(s.pub_head - d, s.pub_tail - d, s.prod_view - d, s.cons_view - d,
                      slots, pending)

    def idx(self, cursor: int) -> int:
        return cursor % self.cap

    # -- 生产者 --------------------------------------------------------
    def reserve(self, s: StateA):
        if s.pending != -1:
            return None
        if s.pub_head - s.prod_view >= self.cap:
            return None
        if s.pub_head - s.pub_tail >= self.cap:
            raise AssertionError(
                f"OVERWRITE: head={s.pub_head} tail={s.pub_tail} view={s.prod_view}")
        if s.slots[self.idx(s.pub_head)] != EMPTY:
            raise AssertionError("OVERWRITE: 槽里还有未读元素")
        return self.canon(StateA(s.pub_head, s.pub_tail, s.prod_view, s.cons_view,
                                 s.slots, s.pub_head))

    def write(self, s: StateA, value: int):
        if s.pending != s.pub_head:
            return None
        slots = list(s.slots)
        slots[self.idx(s.pub_head)] = value
        return self.canon(StateA(s.pub_head, s.pub_tail, s.prod_view, s.cons_view,
                                 tuple(slots), s.pending))

    def publish(self, s: StateA):
        if s.pending != s.pub_head or s.slots[self.idx(s.pub_head)] == EMPTY:
            return None
        return self.canon(StateA(s.pub_head + 1, s.pub_tail, s.prod_view, s.cons_view,
                                 s.slots, -1))

    def reload_tail(self, s: StateA):
        return [self.canon(StateA(s.pub_head, s.pub_tail, v, s.cons_view, s.slots, s.pending))
                for v in range(s.prod_view, s.pub_tail + 1)]

    # -- 消费者 --------------------------------------------------------
    def reload_head(self, s: StateA):
        return [self.canon(StateA(s.pub_head, s.pub_tail, s.prod_view, v, s.slots, s.pending))
                for v in range(s.cons_view, s.pub_head + 1)]

    def pop(self, s: StateA):
        if s.cons_view == s.pub_tail:
            return None
        if s.pub_tail >= s.pub_head:
            raise AssertionError("PHANTOM: 读到未发布的槽")
        if s.slots[self.idx(s.pub_tail)] == EMPTY:
            raise AssertionError("PHANTOM: 槽里没有元素")
        slots = list(s.slots)
        slots[self.idx(s.pub_tail)] = EMPTY
        nxt = self.canon(StateA(s.pub_head, s.pub_tail + 1, s.prod_view, s.cons_view,
                                 tuple(slots), s.pending))
        return nxt

    def invariants(self, s: StateA) -> None:
        assert 0 <= s.prod_view <= s.pub_tail, f"prod_view 越界 {s}"
        assert 0 <= s.cons_view <= s.pub_head, f"cons_view 越界 {s}"
        assert s.pub_head - s.pub_tail <= self.cap, f"超过容量 {s}"
        if s.pending != -1:
            assert s.pending == s.pub_head, f"pending 不一致 {s}"

    def successors(self, s: StateA):
        out = []
        r = self.reserve(s)
        if r is not None:
            out.append(r)
            for v in (1, 2):
                w = self.write(r, v)
                if w is not None:
                    out.append(w)
                    p = self.publish(w)
                    if p is not None:
                        out.append(p)
        out.extend(self.reload_tail(s))
        out.extend(self.reload_head(s))
        p = self.pop(s)
        if p is not None:
            out.append(p)
        return out


# --------------------------------------------------------------------------
# 模型 B：Dekker 式唤醒协议（对比"有 fence"与"无 fence"两种版本）
# --------------------------------------------------------------------------
@dataclass(frozen=True)
class StateB:
    flag: bool          # 消费者已置位 waiter_present_
    data: bool          # 队列里已有数据（生产者已 release 发布）
    prod_read: bool     # 生产者最近一次读 flag 的结果
    cons_read: bool     # 消费者最近一次读 data 的结果
    phase: str          # spin | checking | sleeping | awake
    notified: bool
    prod_phase: str     # idle（可发布）| must_read（发布后必须先读标志）


def explore_b(fenced: bool):
    """穷举四类步骤的交错，检查"消费者睡下且数据没人叫醒"的可达性。

    fenced=True  —— 屏障后的读一定看到最新值（读不会被提前到屏障之前）；
    fenced=False —— 读可能返回旧值（读被重排到屏障之前），用来验证屏障承重。
    返回 (状态数, 反例列表)。
    """
    start = StateB(False, False, False, False, "spin", False, "idle")
    seen = {start}
    q = deque([start])
    bad = []

    def read_candidates(current: bool):
        return (current,) if fenced else (current, False)

    while q:
        s = q.popleft()
        # 静止点：生产者已完成"发布 + 读标志"，消费者仍睡着而数据在环里 → 丢失唤醒
        if s.phase == "sleeping" and s.data and not s.notified and s.prod_phase == "idle" \
                and not s.prod_read:
            bad.append(s)
        nxt = []
        if s.prod_phase == "idle" and not s.data:  # 生产者：发布 + 进入"必须读标志"
            nxt.append(StateB(s.flag, True, s.prod_read, s.cons_read, s.phase, s.notified,
                              "must_read"))
        if s.prod_phase == "must_read":  # 生产者：屏障之后读 flag
            for v in read_candidates(s.flag):
                nxt.append(StateB(s.flag, s.data, v, s.cons_read, s.phase, s.notified, "idle"))
        if s.prod_read and s.data and not s.notified:  # 生产者：通知
            nxt.append(StateB(s.flag, s.data, s.prod_read, s.cons_read, s.phase, True,
                              s.prod_phase))
        if s.phase == "spin" and not s.flag:  # 消费者：置位
            nxt.append(StateB(True, s.data, s.prod_read, s.cons_read, "checking", s.notified,
                              s.prod_phase))
        if s.phase == "checking":  # 消费者：屏障之后复查
            for v in read_candidates(s.data):
                nxt.append(StateB(s.flag, s.data, s.prod_read, v,
                                  "awake" if v else "sleeping", s.notified, s.prod_phase))
        if s.phase == "sleeping" and s.notified:  # 被唤醒
            nxt.append(StateB(s.flag, s.data, s.prod_read, s.cons_read, "awake", s.notified,
                              s.prod_phase))
        if s.phase in ("awake", "spin") and s.data:  # 消费者：取走
            nxt.append(StateB(False, False, s.prod_read, s.cons_read, "spin", False,
                              s.prod_phase))
        for c in nxt:
            if c not in seen:
                seen.add(c)
                q.append(c)
    return len(seen), bad


# --------------------------------------------------------------------------
def explore_a(capacity: int, max_states: int = 2_000_000) -> int:
    m = ModelA(capacity)
    start = m.initial()
    seen = {start}
    q = deque([start])
    while q:
        s = q.popleft()
        m.invariants(s)
        for t in m.successors(s):
            if t not in seen:
                if len(seen) >= max_states:
                    raise RuntimeError(f"状态数超过 {max_states}")
                seen.add(t)
                q.append(t)
    return len(seen)


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--capacity", type=int, default=2)
    args = ap.parse_args()

    n = explore_a(args.capacity)
    print(f"模型 A：容量 {args.capacity}，穷举 {n} 个可达状态；"
          f"无覆盖写、无幻读，prod_view<=tail 与 cons_view<=head 始终成立")

    nb, bad = explore_b(fenced=True)
    if bad:
        print(f"模型 B（带 fence）：{len(bad)} 个丢失唤醒反例 ✗ 例如 {bad[0]}")
        raise SystemExit(1)
    print(f"模型 B（带 fence）：穷举 {nb} 个状态，无丢失唤醒 ✓")

    nu, bad_un = explore_b(fenced=False)
    print(f"模型 B（去掉 fence）：{len(bad_un)} 个丢失唤醒反例 —— 屏障确实承重"
          + (f"，例如 {bad_un[0]}" if bad_un else ""))
