#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gate_sim.py —— UP-03 端侧三路检测门控的 PC 离线仿真：按板端口径回放数据集，调参、验收、出图
上游: tools/build/gate_offline/ 下 gate_offline_prep.py 生成的逐帧小图（grids/）、逐帧模型标签（labels/）、时间（times/）；
      tools/build/seqs/<目录>/frames_index.csv（质检的运动能量，用来定静止子区间）；
      tools/build/gate_offline/truth.csv（人眼核对过的有人事件: segment,event,f_in,f_out,note）
下游: tools/build/gate_offline/results/ 下的 tuning_grid_*.csv（调参段全网格）、chosen.json（选定的配置）、
      validation_report.md（验收段报告）、charts/*.png、timeline_*.csv（逐帧结论）、sheets/*.png（核对边界用的缩略图）
判据、切分、选择程序: video2lcd/开发实战/UP-03_端侧轻量门控/PC离线调参_预登记.md（本脚本照它执行，口径不在脚本里另定）
依赖: numpy / matplotlib / OpenCV（服务端的 .venv）
只读输入；输出目录已被 .gitignore 忽略

用法（仓库根目录，Git Bash）:
    <python> tools/gate_sim.py peek                       只看调参段: 三路统计量的底噪与峰值
    <python> tools/gate_sim.py sweep [--variants base]    只用调参段: 跑全网格，按挑选规则选配置，写 chosen.json
    <python> tools/gate_sim.py validate                   用 chosen.json 在整段上跑，按验收段出报告与图
    <python> tools/gate_sim.py sheet <段> <起始帧> <结束帧> <间隔> [图注]   出缩略图，给人眼核对入画 / 出画边界
    <python> tools/gate_sim.py edge <段> <参考帧> <起始帧> <结束帧> [阈值] [--crop x0,y0,x1,y1] [--zoom 倍数]
                                                       与一帧没人的画面比并放大，给人眼定入画 / 出画的帧号

仿真链路（与板上一一对应）:
    每帧 160×120 的 6 位 G -> [显示线程] 三路检测 -> 连续 N 帧命中写运动时间戳（+60ms 显示滞后后才对采集线程可见）
    -> [采集线程] 心跳 / 活跃窗 / 冷却 决定要不要建上传副本 -> [上传线程] 容量 2 队列、串行发送 -> 服务端的答案用逐帧模型标签代替
门控关（A 侧）= 现行行为，每帧都建上传副本
"""

import argparse
import csv
import json
import os
import sys
import time
from collections import deque

import cv2
import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OFF_DIR = os.path.join(ROOT, "tools", "build", "gate_offline")
RES = os.path.join(OFF_DIR, "results")
SEQS = os.path.join(ROOT, "tools", "build", "seqs")
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from seqs_check import read_stream  # noqa: E402

if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8")

SEG_DIR = {
    "empty": "20261211-121513_D_empty2",
    "walk": "20261211-121802_D_walk4x",
    "still": "20261211-122544_D_still2x",
    "neg": "20261211-123226_D_neg_light_run",
}
SEG_CN = {"empty": "空场 60 秒", "walk": "走动 40 秒", "still": "静止 40 秒", "neg": "负样本段"}
DATASET = ("empty", "walk", "still")
SPLIT_AT = {"empty": 29.25, "walk": 19.25, "still": 19.27}     # 预登记 §2: 前半调参, 后半验收

# ---- 仿真口径（预登记 §4）----
L_D = 0.060        # 显示滞后: 第 k 帧的门控结论最早被 t_k + 60ms 之后的采集帧使用
T_PREP = 0.005     # 采集到请求开始: 入队 + 落盘
S_REQ = 0.140      # 每个请求耗时（服务端串行）
QCAP = 2           # 上传队列容量, 满队淘汰最旧
HB_DEFAULT = 3.0   # 心跳周期, 预登记固定 3 秒

# ---- 判据口径（预登记 §3、§5）----
STILL_MOTION_MAX = 2.0     # 静止子区间: 质检运动能量（8 位灰度）上限
STILL_MIN_S = 1.0
EMPTY_SKIP_S = 2.0         # 算误触余量时空场开头跳过的时间（启动时曝光收敛）
COVER_WIN_S = 1.0          # C4: 过去 1 秒
COVER_MIN = 0.90           # C4: 占比 >= 90%
REC_WIN_S = 1.0            # C5: 任意 1 秒内 <= 1 帧
REC_MAX_S = 10.0           # C5: 恢复 <= 10 秒
L_FIRST_MAX = 1.5          # C2: 首检延迟 <= 1.5 秒
RED_PASS, RED_TARGET = 0.90, 0.95   # C1

# ---- 搜索网格（预登记 §6）----
GRID = {"Tpx": (2, 3, 4), "k": (4, 5, 6, 7, 8), "Hth": (0.10, 0.15, 0.20, 0.30),
        "K": (10, 20, 50, 100, 200), "N": (1, 2, 3), "W": (1.0, 2.0, 3.0), "CD": (0.0, 3.0)}
NAN = float("nan")

# 参考告警逻辑（只出报告）
ALERT_ON_N, ALERT_ON_WIN, ALERT_OFF_S = 3, 2.0, 5.0


# ============================================================ 数据
class Seg:
    """一段录像: 逐帧小图、时间、模型标签、质检运动能量、有人事件与静止子区间。"""

    def __init__(self, key, phase="p00", t_end=None):
        name = SEG_DIR[key]
        self.key, self.name = key, name
        self.G = np.load(os.path.join(OFF_DIR, "grids", "%s_g6_%s.npy" % (name, phase)))
        self.t = np.load(os.path.join(OFF_DIR, "times", "%s.npy" % name))
        with open(os.path.join(OFF_DIR, "labels", "%s_labels_dense.csv" % name), encoding="utf-8") as f:
            person = [int(r["person"]) for r in csv.DictReader(f)]
        with open(os.path.join(SEQS, name, "frames_index.csv"), encoding="utf-8") as f:
            motion = [float(r["motion_energy"]) for r in csv.DictReader(f)]
        self.person = np.array(person, np.int8)
        self.motion8 = np.array(motion, np.float64)
        if not (len(self.t) == len(person) == len(motion) == len(self.G)):
            sys.exit("%s: 帧数对不上 小图 %d / 标签 %d / 质检 %d" % (name, len(self.G), len(person), len(motion)))
        with open(os.path.join(OFF_DIR, "truth.csv"), encoding="utf-8") as f:
            self.events = sorted(({"id": int(r["event"]), "f_in": int(r["f_in"]), "f_out": int(r["f_out"]),
                                   "note": r.get("note", "")} for r in csv.DictReader(f) if r["segment"] == key),
                                 key=lambda e: e["f_in"])
        if t_end is not None:
            n = int(np.searchsorted(self.t, t_end))
            if any(e["f_in"] < n <= e["f_out"] for e in self.events):
                sys.exit("%s: 切分点切到了事件内部" % name)
            self.events = [e for e in self.events if e["f_out"] < n]      # 整段在后半的事件不参与调参
            self.G, self.t, self.person, self.motion8 = self.G[:n], self.t[:n], self.person[:n], self.motion8[:n]
        for e in self.events:
            e["t_in"], e["t_out"] = float(self.t[e["f_in"]]), float(self.t[e["f_out"]])
            e["statics"] = self._statics(e)

    def _statics(self, e):
        """事件内部相邻帧运动能量低于阈值的连续区间（>= STILL_MIN_S）。"""
        out = []
        i = e["f_in"] + 1
        while i <= e["f_out"]:
            if self.motion8[i] < STILL_MOTION_MAX:
                j = i
                while j + 1 <= e["f_out"] and self.motion8[j + 1] < STILL_MOTION_MAX:
                    j += 1
                if self.t[j] - self.t[i - 1] >= STILL_MIN_S:
                    out.append((i - 1, j))
                i = j + 1
            else:
                i += 1
        return out

    def cut(self, ta, tb):
        """取 [ta, tb) 时间内的帧号范围。"""
        return int(np.searchsorted(self.t, ta)), int(np.searchsorted(self.t, tb))

    def in_event(self, i):
        return any(e["f_in"] <= i <= e["f_out"] for e in self.events)


# ============================================================ 三路检测（整数口径，与板上要写的一致）
def frame_diff_counts(G, Tpx):
    """路①: 本帧与上一帧逐点差 >= Tpx 的点数。只依赖 Tpx，调参时每个 Tpx 算一次。"""
    n = len(G)
    out = np.zeros(n, np.int32)
    prev = G[0].astype(np.int16)
    for i in range(1, n):
        cur = G[i].astype(np.int16)
        out[i] = np.count_nonzero(np.abs(cur - prev) >= Tpx)
        prev = cur
    return out


def hist_dist(G):
    """路③: 本帧与上一帧 64 桶直方图的距离（计数差绝对值之和 / 2 / 点数）。"""
    n = len(G)
    out = np.zeros(n)
    prev = np.bincount(G[0].ravel(), minlength=64)
    for i in range(1, n):
        cur = np.bincount(G[i].ravel(), minlength=64)
        out[i] = np.abs(cur - prev).sum() / (2.0 * G[i].size)
        prev = cur
    return out


def bg_diff_pass(G, fd_cnt, hdist, Tpx, k, Hth, K, variant):
    """路② + 背景更新。返回 (bd_cnt, 光照事件标记, 全画面平均亮度差)。

    背景 bg_q 是 8 位小数的定点数: bg_q += ((cur << 8) - bg_q) >> k；比较时取 (bg_q + 128) >> 8。
    variant: base = 每帧都更新（任务书原方案）；freeze = 命中帧不更新；dual = 命中帧慢 8 倍；
             gain = 先扣掉全画面平均亮度差再比、再更新。
    base 的背景不依赖 K，K 传 None。
    """
    n = len(G)
    bd_cnt = np.zeros(n, np.int32)
    light = np.zeros(n, bool)
    dmean = np.zeros(n, np.int32)
    bg_q = G[0].astype(np.int32) << 8
    for i in range(1, n):
        cur = G[i].astype(np.int32)
        bg8 = (bg_q + 128) >> 8
        src = cur
        if variant == "gain":
            dm = int(round(float(cur.mean()) - float(bg8.mean())))
            dmean[i] = dm
            src = cur - dm
        bd_cnt[i] = np.count_nonzero(np.abs(src - bg8) >= Tpx)
        light[i] = hdist[i] >= Hth
        hit = K is not None and (fd_cnt[i] >= K or bd_cnt[i] >= K)
        if light[i]:
            bg_q = cur << 8
        elif not (variant == "freeze" and hit):
            kk = k + 3 if (variant == "dual" and hit) else k
            bg_q += ((src << 8) - bg_q) >> kk
    return bd_cnt, light, dmean


def seg_signals(seg, cfg, variant=None, K=None, fd=None, hdist=None):
    """一段的三路统计量。fd / hdist 可传入已算好的，省时间。K 没传就用配置里的（变体要靠它判「命中帧」）。"""
    variant = variant or cfg["variant"]
    Tpx, k, Hth = cfg["Tpx"], cfg["k"], cfg["Hth"]
    K = cfg["K"] if K is None else K
    fd = frame_diff_counts(seg.G, Tpx) if fd is None else fd
    hdist = hist_dist(seg.G) if hdist is None else hdist
    bd, light, dmean = bg_diff_pass(seg.G, fd, hdist, Tpx, k, Hth, K if variant != "base" else None, variant)
    return {"fd": fd, "bd": bd, "light": light, "dmean": dmean, "hdist": hdist}


# ============================================================ 门控 → 采集侧 → 上传
def hit_timestamps(t, raw_hit, N):
    """连续 N 帧命中时写下的时间戳（= 帧时间 + 显示滞后）。"""
    idx = np.arange(len(raw_hit))
    miss = np.concatenate(([-1], idx[~raw_hit]))
    streak = idx - miss[np.searchsorted(miss, idx, side="right") - 1]
    return t[(streak >= N) & raw_hit] + L_D


def capture_policy(t, hit_ts, H, W, CD):
    """采集线程: 心跳 / 活跃窗 / 冷却。返回 (是否建上传副本, 原因 0 跳过 1 心跳 2 活跃窗)。"""
    n = len(t)
    passed = np.zeros(n, bool)
    reason = np.zeros(n, np.int8)
    j = 0
    state = 0                      # 0 空闲 1 活跃 2 冷却
    cool_until = -1.0
    next_hb = t[0]
    for m in range(n):
        tm = t[m]
        while j < len(hit_ts) and hit_ts[j] <= tm:
            j += 1
        if tm >= next_hb:
            passed[m] = True
            reason[m] = 1
            next_hb = tm + H
        if j:
            age = tm - hit_ts[j - 1]
            if state == 0 and age < W:
                state = 1
            if state == 1:
                if age < W:
                    passed[m] = True
                    if reason[m] == 0:
                        reason[m] = 2
                else:
                    state, cool_until = (2, tm + CD) if CD > 0 else (0, cool_until)
            elif state == 2 and tm >= cool_until:
                state = 0
    return passed, reason


def upload_sim(t, passed, s_req):
    """上传线程: 容量 2、满队淘汰最旧、串行发送。返回 [(帧号, 发出时刻, 响应时刻)]。"""
    reqs = []
    q = deque()
    busy_until = 0.0
    for m in range(len(t)):
        while q and max(q[0][1] + T_PREP, busy_until) < t[m]:
            f, ta = q.popleft()
            ts = max(ta + T_PREP, busy_until)
            busy_until = ts + s_req
            reqs.append((f, ts, ts + s_req))
        if passed[m]:
            q.append((m, t[m]))
            if len(q) > QCAP:
                q.popleft()
    while q:
        f, ta = q.popleft()
        ts = max(ta + T_PREP, busy_until)
        busy_until = ts + s_req
        reqs.append((f, ts, ts + s_req))
    return reqs


def simulate(seg, sig, cfg, gate_on=True, H=None, K_override=None, s_req=None):
    """跑完一段。K_override=(K1, K2) 时帧差、背景差分开取阈值。门控关 = A 侧。"""
    s_req = S_REQ if s_req is None else s_req
    if gate_on:
        K1, K2 = K_override if K_override else (cfg["K"], cfg["K"])
        raw_hit = (sig["fd"] >= K1) | (sig["bd"] >= K2)
        hit_ts = hit_timestamps(seg.t, raw_hit, cfg["N"])
        passed, reason = capture_policy(seg.t, hit_ts, cfg.get("H", HB_DEFAULT) if H is None else H, cfg["W"], cfg["CD"])
    else:
        hit_ts = np.array([])
        passed = np.ones(len(seg.t), bool)
        reason = np.full(len(seg.t), 3, np.int8)
    return {"passed": passed, "reason": reason, "hit_ts": hit_ts, "reqs": upload_sim(seg.t, passed, s_req)}


# ============================================================ 判据
def covered_len(starts, a, b, win):
    """区间 [a, b] 里被 ∪(s, s + win] 盖住的时长。starts 已排序。"""
    total = 0.0
    cur_a = cur_b = None
    for s in starts:
        if s + win <= a or s >= b:
            continue
        lo, hi = max(s, a), min(s + win, b)
        if cur_b is None or lo > cur_b:
            if cur_b is not None:
                total += cur_b - cur_a
            cur_a, cur_b = lo, hi
        else:
            cur_b = max(cur_b, hi)
    if cur_b is not None:
        total += cur_b - cur_a
    return total


def event_metrics(seg, res_b, res_a, e, t_next=None):
    """一个事件的各项数。t_next 是下一次入画的时刻（没有就传 None）: 尾巴代价只数到那之前，不把下一个事件算进来。"""
    fb = np.array([r[0] for r in res_b["reqs"]], np.int64)
    sb = np.array([r[1] for r in res_b["reqs"]], np.float64)
    sa = np.array([r[1] for r in res_a["reqs"]], np.float64)
    sel = (fb >= e["f_in"]) & (fb <= e["f_out"])
    row = {"event": e["id"], "t_in": e["t_in"], "t_out": e["t_out"], "dur": e["t_out"] - e["t_in"],
           "n_in_event": int(sel.sum()), "n_pos": int(sum(seg.person[f] for f in fb[sel])) if sel.any() else 0,
           "covered": bool(sel.any())}
    row["l_first"] = float(sb[sel][0] - e["t_in"]) if sel.any() else NAN
    cov = []
    for a, b in e["statics"]:
        ta, tb = float(seg.t[a]), float(seg.t[b])
        cov.append(covered_len(sorted(sb[sel].tolist()), ta, tb, COVER_WIN_S) / (tb - ta) if tb > ta else NAN)
    row["n_static"] = len(cov)
    row["c4_min"] = float(min(cov)) if cov else NAN
    # C5: 出画后放行率回到「任意 1 秒内 <= 1 个请求」所需的时间
    t_end = float(seg.t[-1])
    all_sends = np.sort(sb)          # 窗口 (u - 1, u] 会伸进事件尾部, 所以不能先按 t_out 过滤
    rec = NAN
    u = e["t_out"]
    while u <= min(e["t_out"] + REC_MAX_S, t_end) + 1e-9:
        if np.count_nonzero((all_sends > u - REC_WIN_S) & (all_sends <= u)) <= 1:
            rec = u - e["t_out"]
            break
        u += 0.02
    row["t_rec"] = rec
    row["t_rec_known"] = bool(rec == rec or t_end >= e["t_out"] + REC_MAX_S)
    row["tail_available"] = t_end - e["t_out"]             # 出画之后录像还剩多少秒
    tail_hi = e["t_out"] + REC_MAX_S if t_next is None else min(e["t_out"] + REC_MAX_S, t_next)
    tail_hi = min(tail_hi, t_end)                         # 录像在人出画后就结束的, 只能看到录像末尾
    row["tail_s"] = tail_hi - e["t_out"]
    row["tail_b"] = int(((sb > e["t_out"]) & (sb < tail_hi)).sum())
    row["tail_a"] = int(((sa > e["t_out"]) & (sa < tail_hi)).sum())
    return row


def half_metrics(seg, res_b, res_a, ta, tb):
    """一段里 [ta, tb) 的全部判据数。"""
    sb = np.array([r[1] for r in res_b["reqs"]], np.float64)
    sa = np.array([r[1] for r in res_a["reqs"]], np.float64)
    i0, i1 = seg.cut(ta, tb)
    out = {"n_req_b": int(((sb >= ta) & (sb < tb)).sum()), "n_req_a": int(((sa >= ta) & (sa < tb)).sum()),
           "n_pass": int(res_b["passed"][i0:i1].sum()), "n_frames": i1 - i0,
           "n_heartbeat": int((res_b["reason"][i0:i1] == 1).sum()), "n_active": int((res_b["reason"][i0:i1] == 2).sum())}
    out["req_red"] = 1.0 - out["n_req_b"] / out["n_req_a"] if out["n_req_a"] else NAN
    out["copy_red"] = 1.0 - out["n_pass"] / out["n_frames"] if out["n_frames"] else NAN
    out["events"] = []
    for n, e in enumerate(seg.events):
        if e["t_in"] >= ta and e["t_out"] < tb:
            nxt = seg.events[n + 1]["t_in"] if n + 1 < len(seg.events) else None
            out["events"].append(event_metrics(seg, res_b, res_a, e, nxt))
    out["n_pos_outside"] = int(sum(int(seg.person[r[0]]) for r in res_b["reqs"] if ta <= r[1] < tb and not seg.in_event(r[0])))
    return out


def verdict(parts):
    """把三段的数合成 C1-C5 的通过情况。parts: {段: half_metrics 的输出}。"""
    em = parts["empty"]
    ev = parts["walk"]["events"] + parts["still"]["events"]
    c = {"C1": em["req_red"], "C1_copy": em["copy_red"]}
    c["C1_pass"] = bool(em["req_red"] >= RED_PASS)
    c["C1_target"] = bool(em["req_red"] >= RED_TARGET)
    lf = [e["l_first"] for e in ev if e["covered"]]
    c["C2_max"] = max(lf) if lf else NAN
    c["C2_pass"] = bool(ev) and all(e["covered"] and e["l_first"] <= L_FIRST_MAX for e in ev)
    c["C3_miss"] = [e["event"] for e in ev if not e["covered"]]
    c["C3_n_miss"] = len(c["C3_miss"])
    c["C3_pass"] = bool(ev) and not c["C3_miss"]
    c["C4_min"] = min([e["c4_min"] for e in ev if e["n_static"]] + [NAN])
    c["C4_pass"] = all(e["c4_min"] >= COVER_MIN for e in ev if e["n_static"])
    rec = [e["t_rec"] for e in ev if e["t_rec_known"]]
    c["C5_trec_max"] = max(rec) if rec else NAN
    c["C5_pass"] = bool(ev) and all(e["t_rec_known"] and e["t_rec"] <= REC_MAX_S for e in ev)
    c["all_pass"] = bool(c["C1_pass"] and c["C2_pass"] and c["C3_pass"] and c["C4_pass"] and c["C5_pass"])
    return c


def margins(segs, sigs):
    """挑选规则第 2 步的两个原始数（只对调参段）: 各事件命中分数峰值的最小值、空场统计量的最大值。"""
    det = float("inf")
    for key in ("walk", "still"):
        for e in segs[key].events:
            det = min(det, max(int(sigs[key]["fd"][e["f_in"]:e["f_out"] + 1].max()), int(sigs[key]["bd"][e["f_in"]:e["f_out"] + 1].max())))
    i0 = int(np.searchsorted(segs["empty"].t, EMPTY_SKIP_S))
    fmax = max(int(sigs["empty"]["fd"][i0:].max()), int(sigs["empty"]["bd"][i0:].max()))
    return det, fmax


def summary(c, parts):
    ev = parts["walk"]["events"] + parts["still"]["events"]
    c4 = [e["c4_min"] for e in ev if e["n_static"]]

    def num(x, fmt):
        return fmt % x if x == x else "无"
    return "C1 %s, 首检最大 %s, 漏检 %d/%d, C4 最小 %s, 恢复最长 %s → %s" % (
        num(100 * c["C1"], "%.1f%%"), num(c["C2_max"], "%.2fs"), c["C3_n_miss"], len(ev),
        num(100 * min(c4), "%.0f%%") if c4 else "-", num(c["C5_trec_max"], "%.2fs"), "全过" if c["all_pass"] else "不过")


# ============================================================ peek: 只看调参段的统计量
def peek():
    segs = {key: Seg(key, t_end=SPLIT_AT[key]) for key in DATASET}
    print("只看调参段（每段前半）")
    for Tpx in GRID["Tpx"]:
        print("\n== 点阈值 Tpx=%d（6 位最低位）" % Tpx)
        for key in DATASET:
            seg = segs[key]
            fd = frame_diff_counts(seg.G, Tpx)
            i0 = int(np.searchsorted(seg.t, EMPTY_SKIP_S))
            if key == "empty":
                rest = fd[i0:]
                print("  %-5s 帧差: 开头 2 秒最大 %d; 之后 中位 %d, 99 分位 %d, 最大 %d（第 %.2f 秒）; >0 的帧占 %.1f%%" % (
                    key, int(fd[:i0].max()), int(np.median(rest)), int(np.percentile(rest, 99)), int(rest.max()),
                    float(seg.t[i0 + int(rest.argmax())]), 100.0 * np.count_nonzero(rest) / len(rest)))
            else:
                for e in seg.events:
                    x = fd[e["f_in"]:e["f_out"] + 1]
                    st = np.concatenate([fd[a:b + 1] for a, b in e["statics"]]) if e["statics"] else np.array([0])
                    out = [fd[i] for i in range(i0, len(fd)) if not seg.in_event(i)]
                    print("  %-5s E%d: 帧差 事件内 最大 %d, 首个 >=10 的帧在入画后 %.2f 秒; 静止时 中位 %d / 最大 %d; 事件外（第 2 秒后）最大 %d" % (
                        key, e["id"], int(x.max()),
                        float(seg.t[e["f_in"] + int(np.argmax(x >= 10))] - e["t_in"]) if (x >= 10).any() else NAN,
                        int(np.median(st)) if len(st) else 0, int(st.max()), max(out) if out else 0))
    print("\n== 直方图距离（64 桶，相邻帧）")
    for key in DATASET:
        seg = segs[key]
        hd = hist_dist(seg.G)
        i0 = int(np.searchsorted(seg.t, EMPTY_SKIP_S))
        rest = [(hd[i], float(seg.t[i])) for i in range(i0, len(hd)) if not seg.in_event(i)]
        vals = np.array([v for v, _ in rest])
        top = sorted(rest, reverse=True)[:3]
        print("  %-5s 事件外: 中位 %.4f, 99 分位 %.4f, 最大 %s; 事件内最大 %.4f" % (
            key, float(np.median(vals)), float(np.percentile(vals, 99)), ", ".join("%.4f(%.2fs)" % x for x in top),
            max([hd[i] for i in range(len(hd)) if seg.in_event(i)] + [0.0])))
    print("\n== 每帧平均 G（6 位）")
    for key in DATASET:
        seg = segs[key]
        mg = seg.G.reshape(len(seg.t), -1).mean(axis=1)
        i0 = int(np.searchsorted(seg.t, EMPTY_SKIP_S))
        print("  %-5s 第 2 秒后: 范围 %.2f-%.2f, 事件内范围 %.2f-%.2f" % (
            key, mg[i0:].min(), mg[i0:].max(),
            min([mg[i] for i in range(i0, len(mg)) if seg.in_event(i)] + [0.0]),
            max([mg[i] for i in range(i0, len(mg)) if seg.in_event(i)] + [0.0])))


# ============================================================ sweep
def sweep(variants, tpx_list=None, tag=""):
    """全网格 + 挑选规则。tpx_list / tag 只给第二轮用（预登记网格跑不出通过配置时, 按调参段证据追加档位）。"""
    tpx_list = list(GRID["Tpx"]) if tpx_list is None else list(tpx_list)
    os.makedirs(RES, exist_ok=True)
    segs = {key: Seg(key, t_end=SPLIT_AT[key]) for key in DATASET}
    res_a = {key: simulate(segs[key], None, None, gate_on=False) for key in DATASET}
    fd_cache, hd_cache = {}, {}
    for key in DATASET:
        hd_cache[key] = hist_dist(segs[key].G)
        for Tpx in tpx_list:
            fd_cache[(key, Tpx)] = frame_diff_counts(segs[key].G, Tpx)
    keys_cfg = ("variant", "Tpx", "k", "Hth", "K", "N", "W", "CD", "H")

    rows = []
    t0 = time.perf_counter()
    for variant in variants:
        for Tpx in tpx_list:
            for k in GRID["k"]:
                for Hth in GRID["Hth"]:
                    for Ksig in ([None] if variant == "base" else list(GRID["K"])):
                        sigs = {key: seg_signals(segs[key], {"variant": variant, "Tpx": Tpx, "k": k, "Hth": Hth},
                                                 K=Ksig, fd=fd_cache[(key, Tpx)], hdist=hd_cache[key]) for key in DATASET}
                        det_peak, empty_peak = margins(segs, sigs)
                        for K in GRID["K"]:
                            for N in GRID["N"]:
                                for W in GRID["W"]:
                                    for CD in GRID["CD"]:
                                        cfg = {"variant": variant, "Tpx": Tpx, "k": k, "Hth": Hth, "K": K, "N": N, "W": W,
                                               "CD": CD, "H": HB_DEFAULT}
                                        parts = {key: half_metrics(segs[key], simulate(segs[key], sigs[key], cfg), res_a[key],
                                                                   0.0, SPLIT_AT[key]) for key in DATASET}
                                        c = verdict(parts)
                                        row = dict(cfg)
                                        m_ft = K / empty_peak if empty_peak else float("inf")
                                        row.update({"det_peak": det_peak, "empty_peak": empty_peak, "m_det": det_peak / K,
                                                    "m_ft": m_ft, "objective": min(det_peak / K, m_ft)})
                                        row.update({p: v for p, v in c.items() if p != "C3_miss"})
                                        row["empty_n_req_b"] = parts["empty"]["n_req_b"]
                                        c4s = [e["c4_min"] for key in ("walk", "still") for e in parts[key]["events"] if e["n_static"]]
                                        row["c4_mean"] = float(np.mean(c4s)) if c4s else NAN
                                        row["gap_req_b"] = sum(parts[key]["n_req_b"] - sum(e["n_in_event"] for e in parts[key]["events"])
                                                               for key in ("walk", "still"))
                                        rows.append(row)
    print("配置 %d 条, 用时 %.0f 秒" % (len(rows), time.perf_counter() - t0))

    cols = list(rows[0].keys())
    path = os.path.join(RES, "tuning_grid_%s%s.csv" % ("_".join(variants), tag))
    with open(path, "w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, cols)
        w.writeheader()
        w.writerows(rows)
    print("全网格: %s" % path)

    ok = [r for r in rows if r["all_pass"]]
    print("调参段上 C1-C5 全过的配置: %d / %d" % (len(ok), len(rows)))
    for name in ("C1", "C2", "C3", "C4", "C5"):
        print("  %s 单项不过的配置: %d" % (name, sum(1 for r in rows if not r[name + "_pass"])))
    if not ok:
        return rows
    # 挑选规则第 2、3 步: 余量大者优先; 并列依次比 C4 占比、间隙请求数, 再比更保守的参数（K 小、W 长）
    ok.sort(key=lambda r: (-round(r["objective"], 4), -(r["c4_mean"] if r["c4_mean"] == r["c4_mean"] else -1.0),
                           r["gap_req_b"], r["K"], -r["W"], r["N"], r["Tpx"], r["k"], r["Hth"], r["CD"]))
    best = ok[0]
    chosen = {k: best[k] for k in keys_cfg}
    chosen["round"] = tag or "r1"
    print("选中: %s" % json.dumps(chosen, ensure_ascii=False))
    print("objective=%.2f (det_peak=%d empty_peak=%d); C1=%.3f C2max=%.2f C4min=%.2f C5max=%.2f" % (
        best["objective"], best["det_peak"], best["empty_peak"], best["C1"], best["C2_max"], best["C4_min"], best["C5_trec_max"]))
    with open(os.path.join(RES, "chosen.json"), "w", encoding="utf-8") as f:
        json.dump(chosen, f, ensure_ascii=False, indent=1)
    with open(os.path.join(RES, "tuning_top20_%s%s.csv" % ("_".join(variants), tag)), "w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, cols)
        w.writeheader()
        w.writerows(ok[:20])
    return rows


# ============================================================ validate
_SIG_CACHE = {}


def full_segs(cfg, phase="p00", variant=None):
    """整段的 (Seg, 三路统计量)，按信号参数缓存: 敏感度分析里只改时间参数时不必重算。"""
    variant = variant or cfg["variant"]
    ck = (cfg["Tpx"], cfg["k"], cfg["Hth"], variant, phase)
    if ck not in _SIG_CACHE:
        out = {}
        for key in DATASET + ("neg",):
            seg = Seg(key, phase)
            out[key] = (seg, seg_signals(seg, cfg, variant=variant, fd=frame_diff_counts(seg.G, cfg["Tpx"]),
                                         hdist=hist_dist(seg.G)))
        _SIG_CACHE[ck] = out
    return _SIG_CACHE[ck]


def run_full(cfg, phase="p00", H=None, s_req=None, K_override=None, variant=None):
    """整段回放。返回 {段: (seg, sig, res_b, res_a)}。"""
    out = {}
    for key, (seg, sig) in full_segs(cfg, phase, variant).items():
        out[key] = (seg, sig, simulate(seg, sig, cfg, H=H, s_req=s_req, K_override=K_override),
                    simulate(seg, sig, cfg, gate_on=False, s_req=s_req))
    return out


def val_parts(full):
    return {key: half_metrics(full[key][0], full[key][2], full[key][3], SPLIT_AT[key], float(full[key][0].t[-1]) + 1.0)
            for key in DATASET}


def alert_timeline(seg, res):
    """参考告警逻辑: 任意 2 秒内 >= 3 次阳性 -> 开始; 连续 5 秒没有阳性 -> 结束。返回 [(起, 止或 None)]。"""
    pos = sorted(r[2] for r in res["reqs"] if seg.person[r[0]])
    spans, win = [], deque()
    state, on_t, last_pos = 0, None, None
    for p, kind in sorted([(p, 1) for p in pos] + [(p + ALERT_OFF_S, 0) for p in pos], key=lambda x: (x[0], -x[1])):
        if kind == 1:
            win.append(p)
            while win and win[0] < p - ALERT_ON_WIN:
                win.popleft()
            if state == 0 and len(win) >= ALERT_ON_N:
                state, on_t = 1, p
            last_pos = p
        elif state == 1 and p - last_pos >= ALERT_OFF_S - 1e-9:
            spans.append((on_t, p))
            state = 0
    if state == 1:
        spans.append((on_t, None))
    return spans


def fmt_spans(spans):
    return ", ".join("%.2f-%s" % (a, "末尾" if b is None else "%.2f" % b) for a, b in spans) if spans else "无"


def alert_in_event(spans, e):
    """参考告警是否在这个事件期间（入画到出画后 2 秒）开始过。"""
    return any(a <= e["t_out"] + 2.0 and (b is None or b >= e["t_in"]) for a, b in spans)


def c5_text(parts):
    ev = [e for key in DATASET for e in parts[key]["events"]]
    known = [e for e in ev if e["t_rec_known"]]
    unknown = [e for e in ev if not e["t_rec_known"]]
    txt = "可判定的 %d 个事件最长 %.2f s" % (len(known), max(e["t_rec"] for e in known)) if known else "没有可判定的事件"
    if unknown:
        txt += "；另 %d 个无法判定（%s）" % (len(unknown), "、".join(
            "%s E%d 出画后录像只剩 %.1f 秒" % ({"walk": "走动", "still": "静止"}.get(k, k), e["event"], e["tail_available"])
            for k in DATASET for e in parts[k]["events"] if not e["t_rec_known"]))
    return txt


def write_report(full, cfg, extra):
    parts = val_parts(full)
    c = verdict(parts)
    ok_txt = lambda ok: "通过" if ok else "不通过"   # noqa: E731
    n_ev = len(parts["walk"]["events"]) + len(parts["still"]["events"])
    lines = ["# PC 离线调参 · 验收段报告", "",
             "选定配置（只在调参段上选出，见 `results/chosen.json`）: `%s`" % json.dumps(cfg, ensure_ascii=False), "",
             "| 判据 | 验收段结果 | 通过线 | 判定 |", "|---|---|---|---|",
             "| C1 空场降幅（请求） | %.1f%%（B %d 次 / A %d 次；上传副本降幅 %.1f%%，其中心跳 %d 次、活跃窗 %d 次） | ≥90%% 通过，≥95%% 达标 | %s |" % (
                 100 * c["C1"], parts["empty"]["n_req_b"], parts["empty"]["n_req_a"], 100 * c["C1_copy"],
                 parts["empty"]["n_heartbeat"], parts["empty"]["n_active"],
                 "达标" if c["C1_target"] else ("通过" if c["C1_pass"] else "不通过")),
             "| C2 首检延迟 | 最大 %.2f s | 每个 ≤1.5 s | %s |" % (c["C2_max"], ok_txt(c["C2_pass"])),
             "| C3 事件覆盖 | %d 个事件，漏 %d 个 | 漏检 = 0 | %s |" % (n_ev, c["C3_n_miss"], ok_txt(c["C3_pass"])),
             "| C4 静止保持 | 最小占比 %.0f%% | 每个 ≥90%% | %s |" % (100 * c["C4_min"], ok_txt(c["C4_pass"])),
             "| C5 恢复 | %s | 每个 ≤10 s | %s |" % (c5_text(parts), ok_txt(c["C5_pass"])),
             "",
             "**结论：%s**" % ("离线通过，可进入上板三步验证" if c["all_pass"] else "离线不通过"), "",
             "## 逐事件（验收段）", "",
             "| 段 | 事件 | 入画–出画 (s) | 时长 (s) | 首检延迟 (s) | 事件内请求数 | 其中模型判有人 | 静止区间数 | C4 最小占比 | 恢复时间 (s) | 出画后尾巴: 能看多久, 请求 B/A |",
             "|---|---|---|---|---|---|---|---|---|---|---|"]
    for key in DATASET:
        for e in parts[key]["events"]:
            lines.append("| %s | E%d | %.2f–%.2f | %.2f | %s | %d | %d | %d | %s | %s | %.1f 秒, %d/%d |" % (
                key, e["event"], e["t_in"], e["t_out"], e["dur"], "%.2f" % e["l_first"] if e["covered"] else "未覆盖",
                e["n_in_event"], e["n_pos"], e["n_static"], "%.0f%%" % (100 * e["c4_min"]) if e["n_static"] else "-",
                "%.2f" % e["t_rec"] if e["t_rec_known"] else "无法判定", e["tail_s"], e["tail_b"], e["tail_a"]))
    lines += ["", "## 报告项（不判通过）", ""] + extra + [""]
    path = os.path.join(RES, "validation_report.md")
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    print("\n".join(lines))
    return c


def validate():
    cfg = json.load(open(os.path.join(RES, "chosen.json"), encoding="utf-8"))
    full = run_full(cfg)
    extra = []
    parts = val_parts(full)
    # C5 的另一半: 出画 10 秒后、到下次入画、长度 >= 1 秒的间隙
    gaps = []
    for key in DATASET:
        seg, sig, rb, ra = full[key]
        sb = np.array([r[1] for r in rb["reqs"]], np.float64)
        sa = np.array([r[1] for r in ra["reqs"]], np.float64)
        for n, e in enumerate(seg.events):
            nxt = seg.events[n + 1]["t_in"] if n + 1 < len(seg.events) else float(seg.t[-1])
            lo = max(e["t_out"] + REC_MAX_S, SPLIT_AT[key])
            if nxt - lo >= 1.0:
                gaps.append("%s E%d 之后 %.1f–%.1f 秒: B %d / A %d 次" % (
                    key, e["id"], lo, nxt, int(((sb >= lo) & (sb < nxt)).sum()), int(((sa >= lo) & (sa < nxt)).sum())))
    extra.append("- C5 的间隙比例（出画 10 秒后、长度 ≥ 1 秒的间隙）: %s" % (
        "；".join(gaps) if gaps else "本数据集里事件间隔都短于 10 秒，没有这样的间隙，这一半条无法单独检验"))
    extra.append("- 事件之间的间隙（验收段里上一次出画到下一次入画）里的请求: " + "；".join(
        "%s %.2f–%.2f 秒 B %d / A %d" % (key, rows[n]["t_out"], rows[n + 1]["t_in"], rows[n]["tail_b"], rows[n]["tail_a"])
        for key in DATASET for rows in (parts[key]["events"],) for n in range(len(rows) - 1)))
    # 三路各自的贡献（其余参数不变）
    contrib = []
    for lab, ov in (("只用帧差", (cfg["K"], 10 ** 9)), ("只用背景差", (10 ** 9, cfg["K"]))):
        parts2 = {key: half_metrics(full[key][0], simulate(full[key][0], full[key][1], cfg, K_override=ov), full[key][3],
                                   SPLIT_AT[key], float(full[key][0].t[-1]) + 1.0) for key in DATASET}
        contrib.append("%s → %s" % (lab, summary(verdict(parts2), parts2)))
    extra.append("- 三路各自的贡献（验收段，其余参数不变）: " + "；".join(contrib))
    extra.append("- 事件之外、模型仍判有人的 B 请求: %s" % ", ".join("%s %d" % (key, parts[key]["n_pos_outside"]) for key in DATASET))
    # 静止的人靠什么撑着: 静止子区间里背景差点数相对 K 还剩多少
    hold = []
    for key in ("still", "walk"):
        seg, sig, rb, ra = full[key]
        for e in seg.events:
            for a, b in e["statics"]:
                hit = (sig["fd"][a:b + 1] >= cfg["K"]) | (sig["bd"][a:b + 1] >= cfg["K"])
                hold.append("%s E%d %.2f–%.2f 秒（%.2f 秒）: 背景差点数 起 %d / 最低 %d / 末 %d（K=%d），区间内逐帧命中的占 %.0f%%" % (
                    key, e["id"], seg.t[a], seg.t[b], seg.t[b] - seg.t[a], int(sig["bd"][a]), int(sig["bd"][a:b + 1].min()),
                    int(sig["bd"][b]), cfg["K"], 100.0 * hit.mean()))
    extra.append("- 静止子区间里背景差还剩多少（整段，调参段与验收段都列）: " + "；".join(hold))
    extra.append("- 直方图路判为光照事件的次数: %s" % ", ".join(
        "%s %d 次" % (key, int(full[key][1]["light"].sum())) for key in DATASET))

    def sens(label, sub):
        # 请求耗时与取样相位不是配置里的键，要当 run_full 的参数传（2026-12-11 复审更正: 此前被并进 cfg 后没人读，那两行等于空跑）
        p2 = val_parts(run_full(dict(cfg, **{k: v for k, v in sub.items() if k not in ("s_req", "phase")}),
                                s_req=sub.get("s_req"), phase=sub.get("phase", "p00")))
        extra.append("  - %s: %s" % (label, summary(verdict(p2), p2)))

    extra.append("- **敏感度（验收段，只出报告；网格里没有上一档 / 下一档的就不做）**:")
    for lab, sub in (("点阈值 Tpx 改 8", {"Tpx": 8}), ("背景更新位移 k 改 5", {"k": 5}), ("背景更新位移 k 改 7", {"k": 7}),
                     ("命中阈值 K 改 100", {"K": 100}), ("防抖 N 改 2", {"N": 2}), ("活跃窗 W 改 2 秒", {"W": 2.0}),
                     ("活跃窗 W 改 3 秒", {"W": 3.0}), ("直方图阈值 Hth 改 0.10", {"Hth": 0.10}),
                     ("直方图阈值 Hth 改 0.20", {"Hth": 0.20}), ("心跳改 5 秒", {"H": 5.0}), ("心跳改 10 秒", {"H": 10.0}),
                     ("请求耗时改 106ms", {"s_req": 0.106}), ("请求耗时改 188ms", {"s_req": 0.188}), ("取样相位改 (2,2)", {"phase": "p22"})):
        sens(lab, sub)
    # 负样本段（只报告）
    seg, sig, rb, ra = full["neg"]
    idx = np.where(sig["light"])[0]
    sp_a, sp_b = alert_timeline(seg, ra), alert_timeline(seg, rb)
    ev_txt = []
    for e in seg.events:
        ra_ev = [r for r in ra["reqs"] if e["f_in"] <= r[0] <= e["f_out"]]
        rb_ev = [r for r in rb["reqs"] if e["f_in"] <= r[0] <= e["f_out"]]
        ev_txt.append("E%d（%.2f 秒）A 侧 %d 次请求 / 阳性 %d / %s；B 侧 %d / %d / %s" % (
            e["id"], e["t_out"] - e["t_in"], len(ra_ev), sum(int(seg.person[r[0]]) for r in ra_ev),
            "有告警" if alert_in_event(sp_a, e) else "无告警", len(rb_ev), sum(int(seg.person[r[0]]) for r in rb_ev),
            "有告警" if alert_in_event(sp_b, e) else "无告警"))
    extra.append("- 负样本段 `D_neg_light_run`（只报告）: 全段 B 请求 %d / A %d；光照事件 %d 次%s" % (
        len(rb["reqs"]), len(ra["reqs"]), len(idx),
        ("，发生在 " + "、".join("%.2f 秒（距离 %.3f）" % (seg.t[i], sig["hdist"][i]) for i in idx)) if len(idx) else ""))
    extra.append("- 负样本段逐事件（事件边界只做了粗标）: " + "；".join(ev_txt))
    extra.append("- 负样本段 33 秒之后（人已出画，32.86 秒降了光照）: B 请求 %d / A %d" % (
        sum(1 for r in rb["reqs"] if r[1] > 33.0), sum(1 for r in ra["reqs"] if r[1] > 33.0)))
    extra.append("- 参考告警时间线（任意 2 秒内 ≥3 次阳性开始，5 秒无阳性结束）: " + "；".join(
        "%s A 侧 %s / B 侧 %s" % (key, fmt_spans(alert_timeline(full[key][0], full[key][3])), fmt_spans(alert_timeline(full[key][0], full[key][2])))
        for key in DATASET))
    write_report(full, cfg, extra)

    charts = os.path.join(RES, "charts")
    os.makedirs(charts, exist_ok=True)
    for key in DATASET + ("neg",):
        out = os.path.join(charts, "%s.png" % key)
        plot_segment(full, key, cfg, out, "%s（%s）　Tpx=%d k=%d Hth=%.2f K=%d N=%d W=%.0fs CD=%.0fs H=%.0fs" % (
            SEG_CN[key], SEG_DIR[key], cfg["Tpx"], cfg["k"], cfg["Hth"], cfg["K"], cfg["N"], cfg["W"], cfg["CD"], cfg["H"]))
        print("图: %s" % out)
    for key in DATASET + ("neg",):
        seg, sig, rb, ra = full[key]
        path = os.path.join(RES, "timeline_%s.csv" % key)
        with open(path, "w", newline="", encoding="utf-8") as f:
            w = csv.writer(f)
            w.writerow(["frame", "t_rel_s", "fd_cnt", "bd_cnt", "hdist", "light", "pass", "reason", "person_model", "in_event"])
            for i in range(len(seg.t)):
                w.writerow([i, "%.3f" % seg.t[i], int(sig["fd"][i]), int(sig["bd"][i]), "%.4f" % sig["hdist"][i], int(sig["light"][i]),
                            int(rb["passed"][i]), int(rb["reason"][i]), int(seg.person[i]), int(seg.in_event(i))])
        print("时间线: %s" % path)


def plot_segment(full, key, cfg, out_png, title):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    plt.rcParams["font.sans-serif"] = ["Microsoft YaHei", "SimHei"]
    plt.rcParams["axes.unicode_minus"] = False
    seg, sig, rb, ra = full[key]
    t = seg.t
    fig, ax = plt.subplots(3, 1, figsize=(14, 9.5), sharex=True, gridspec_kw={"height_ratios": [3, 1.3, 2.2]})
    for e in seg.events:
        for a in ax:
            a.axvspan(e["t_in"], e["t_out"], color="#ffe08a", alpha=0.35, lw=0)
        for a, b in e["statics"]:
            for x in ax:
                x.axvspan(float(t[a]), float(t[b]), color="#ff9d3c", alpha=0.5, lw=0)
    a0, a1, a2 = ax
    a0.plot(t, sig["fd"], lw=0.8, color="#1f77b4", label="帧差：变化点数")
    a0.plot(t, sig["bd"], lw=0.8, color="#d62728", label="背景差：变化点数")
    a0.axhline(cfg["K"], color="k", ls="--", lw=1, label="命中阈值 K=%d" % cfg["K"])
    a0.set_yscale("log")
    a0.set_ylim(0.7, 3e4)
    a0.set_ylabel("点数（对数）")
    a0.legend(loc="upper left", ncol=3, fontsize=9)
    a0.set_title(title, fontsize=12)
    a1.plot(t, sig["hdist"], lw=0.8, color="#2ca02c", label="直方图距离（相邻帧）")
    a1.axhline(cfg["Hth"], color="k", ls="--", lw=1, label="光照事件阈值 Hth=%.2f" % cfg["Hth"])
    a1.set_ylabel("直方图距离")
    a1.legend(loc="upper left", ncol=2, fontsize=9)
    edges = np.arange(0.0, float(t[-1]) + 1.0, 1.0)
    for res, lab, col in ((ra, "A 侧（门控关）每秒请求数", "#999999"), (rb, "B 侧（门控开）每秒请求数", "#1f77b4")):
        cnt = np.zeros(len(edges))
        for r in res["reqs"]:
            cnt[min(int(r[1]), len(cnt) - 1)] += 1
        a2.step(edges + 0.5, cnt, where="mid", color=col, lw=1.6, label=lab)
    in_ev = [r[1] for r in rb["reqs"] if seg.in_event(r[0])]
    out_ev = [r[1] for r in rb["reqs"] if not seg.in_event(r[0])]
    a2.plot(in_ev, np.full(len(in_ev), -1.6), "|", color="#d62728", ms=11, mew=1.8, label="B 请求：含人帧")
    a2.plot(out_ev, np.full(len(out_ev), -3.2), "|", color="#444444", ms=11, mew=1.8, label="B 请求：无人帧")
    a2.set_ylim(-4.5, 13)
    a2.set_yticks([-3.2, -1.6, 0, 2, 4, 6, 8, 10, 12])
    a2.set_yticklabels(["无人", "含人", "0", "2", "4", "6", "8", "10", "12"])
    a2.set_ylabel("每秒请求数")
    a2.set_xlabel("时间（秒）　黄色 = 有人在画内　橙色 = 静止子区间")
    a2.legend(loc="upper left", ncol=4, fontsize=9)
    a2.set_xlim(0, float(t[-1]))
    fig.tight_layout()
    fig.savefig(out_png, dpi=130)
    plt.close(fig)


def sheet(key, f0, f1, step, caption):
    """缩略图总表。cv2.imwrite 写不了带中文的路径，所以先编码再按字节写。"""
    os.makedirs(os.path.join(RES, "sheets"), exist_ok=True)
    data, frames, _ = read_stream(os.path.join(SEQS, SEG_DIR[key], "stream.mjpg"))
    seg = Seg(key)
    picks = [(i, "f=%d t=%.2f %s" % (i, seg.t[i], "P" if seg.person[i] else "-"))
             for i in range(f0, min(f1, len(frames) - 1) + 1, step)]
    thumb, cols = (320, 240), 6
    rows = (len(picks) + cols - 1) // cols
    canvas = np.zeros((rows * (thumb[1] + 22), cols * thumb[0], 3), np.uint8)
    for n, (idx, caption_text) in enumerate(picks):
        off, length = frames[idx]
        img = cv2.imdecode(np.frombuffer(data[off:off + length], np.uint8), cv2.IMREAD_COLOR)
        r, c = divmod(n, cols)
        y, x = r * (thumb[1] + 22), c * thumb[0]
        canvas[y:y + thumb[1], x:x + thumb[0]] = cv2.resize(img, thumb)
        cv2.putText(canvas, caption_text, (x + 4, y + thumb[1] + 17), cv2.FONT_HERSHEY_SIMPLEX, 0.45, (255, 255, 255), 1, cv2.LINE_AA)
    out = os.path.join(RES, "sheets", "%s_%d_%d_%d%s.png" % (key, f0, f1, step, "_" + caption if caption else ""))
    ok, buf = cv2.imencode(".png", canvas)
    if ok:
        buf.tofile(out)
    print(out if ok else "缩略图写失败: %s" % out)


def edge(key, f_ref, f0, f1, thr, crop=None, zoom=2.0):
    """标真值用: 把 f0..f1 每一帧和一帧确认没人的参考帧 f_ref 比，数差超过 thr（8 位灰度）的像素；
    给了 crop（x0,y0,x1,y1）就把这块区域按 zoom 倍放大拼成一条，给人眼定入画 / 出画的帧号。
    注意: 摄像头自动曝光会随画面内容变，整幅亮度一变，差值大的像素就遍布全画面，像素数本身不能当「有人」，
    只用来定位大概时刻，最后以人眼看的放大图为准。"""
    os.makedirs(os.path.join(RES, "sheets"), exist_ok=True)
    data, frames, _ = read_stream(os.path.join(SEQS, SEG_DIR[key], "stream.mjpg"))
    seg = Seg(key)
    dec = lambda i: cv2.imdecode(np.frombuffer(data[frames[i][0]:frames[i][0] + frames[i][1]], np.uint8), cv2.IMREAD_COLOR)  # noqa: E731
    ref = cv2.cvtColor(dec(f_ref), cv2.COLOR_BGR2GRAY).astype(np.int16)
    if crop:
        x0, y0, x1, y1 = crop
        ref = ref[y0:y1, x0:x1]
    counts, tiles = [], []
    for i in range(f0, f1 + 1):
        img = dec(i)
        gray = cv2.cvtColor(img, cv2.COLOR_BGR2GRAY).astype(np.int16)
        if crop:
            x0, y0, x1, y1 = crop
            gray = gray[y0:y1, x0:x1]
            img = img[y0:y1, x0:x1]
        counts.append(int((np.abs(gray - ref) > thr).sum()))
        tiles.append(cv2.resize(img, None, fx=zoom, fy=zoom, interpolation=cv2.INTER_NEAREST))
    print("帧: 与参考帧 f=%d 差 > %d 的像素数%s" % (f_ref, thr, "（限定区域）" if crop else ""))
    print("  ".join("f%d:%d" % (f0 + n, c) for n, c in enumerate(counts)))
    if not crop:
        return
    h, w = tiles[0].shape[:2]
    cols = min(len(tiles), max(1, 2800 // w))
    rows = (len(tiles) + cols - 1) // cols
    canvas = np.zeros((rows * (h + 24), cols * w, 3), np.uint8)
    for n, tile in enumerate(tiles):
        r, c = divmod(n, cols)
        y, x = r * (h + 24) + 24, c * w
        canvas[y:y + h, x:x + w] = tile
        cv2.putText(canvas, "f%d t=%.2f %s" % (f0 + n, seg.t[f0 + n], "P" if seg.person[f0 + n] else "-"), (x + 3, y - 6),
                    cv2.FONT_HERSHEY_SIMPLEX, 0.5, (255, 255, 255), 1, cv2.LINE_AA)
    out = os.path.join(RES, "sheets", "edge_%s_%d_%d_%d_%d.png" % (key, f0, f1, crop[0], crop[1]))
    ok, buf = cv2.imencode(".png", canvas)
    if ok:
        buf.tofile(out)
    print(out if ok else "写失败")


def main():
    ap = argparse.ArgumentParser(description="UP-03 端侧门控的 PC 离线仿真")
    sub = ap.add_subparsers(dest="cmd", required=True)
    s1 = sub.add_parser("sweep")
    s1.add_argument("--variants", nargs="+", default=["base"])
    s1.add_argument("--tpx", nargs="+", type=int, default=None)
    s1.add_argument("--tag", default="")
    sub.add_parser("peek")
    sub.add_parser("validate")
    s3 = sub.add_parser("sheet")
    s3.add_argument("key")
    s3.add_argument("f0", type=int)
    s3.add_argument("f1", type=int)
    s3.add_argument("step", type=int)
    s3.add_argument("caption", nargs="?", default="")
    s4 = sub.add_parser("edge")
    s4.add_argument("key")
    s4.add_argument("f_ref", type=int)
    s4.add_argument("f0", type=int)
    s4.add_argument("f1", type=int)
    s4.add_argument("thr", type=int, nargs="?", default=40)
    s4.add_argument("--crop", type=lambda v: tuple(int(x) for x in v.split(",")), default=None)
    s4.add_argument("--zoom", type=float, default=2.0)
    args = ap.parse_args()
    if args.cmd == "sweep":
        sweep(args.variants, args.tpx, args.tag)
    elif args.cmd == "peek":
        peek()
    elif args.cmd == "validate":
        validate()
    elif args.cmd == "edge":
        edge(args.key, args.f_ref, args.f0, args.f1, args.thr, args.crop, args.zoom)
    else:
        sheet(args.key, args.f0, args.f1, args.step, args.caption)


if __name__ == "__main__":
    main()
