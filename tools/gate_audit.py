#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gate_audit.py —— UP-03 PC 离线调参的复审：不调用 gate_sim.py 的任何函数，从 160×120 小图起独立重写一遍
                 「三路检测 → 采集侧放行 → 上传队列」，重算 C1–C5，再与 gate_sim 的逐帧结论对账
上游: tools/build/gate_offline/ 下的 grids/ times/ labels/ truth.csv、results/timeline_*.csv 与 tuning_grid_*.csv（对账用）、
      tools/build/seqs/<目录>/ 下的 stream.mjpg 与 frames_index.csv
下游: 只打印到终端，不写任何结果文件
依赖: numpy / Pillow（换解码器复算用；缺 Pillow 时跳过那一项）

与 gate_sim 的三处有意不同（其余口径照预登记 §4）:
    上传队列   按 1 毫秒一步推进，上传线程取到帧后先落盘 T_PREP 再发出（板上 upload_thread.c 的顺序）；
               gate_sim 是事件推进，落盘与上一个请求的尾巴重叠，A 侧请求数会略多
    恢复时间   直接数采集侧「放行的帧」（判据原文写的是放行率）；gate_sim 数的是发出的请求。两个都算，并排给
    采集侧     只写冷却 = 0 的情形（选定配置如此）：放行 = 心跳到点，或距最近一个可见时间戳不足 W 秒

用法（仓库根目录， Git Bash）:
    cloud_detection_server/.venv/Scripts/python.exe tools/gate_audit.py            跑全部
    cloud_detection_server/.venv/Scripts/python.exe tools/gate_audit.py base sens decoder truth room recover select
        base      独立实现重算 C1-C5，并与 gate_sim 的 timeline 逐帧对账
        sens      服务耗时 106 / 140 / 188 ms、取样相位 (2,2)、隔帧处理，各自重算（gate_sim 报告里前两项是空跑）
        decoder   用 Pillow 的 JPEG 解码器重取小图后重算
        truth     真值边界挪动后首检延迟怎么变；模型的阳性段是否都落在事件内
        room      验收段上点阈值 × 命中阈值的可用范围；每个事件第一次命中靠哪一路
        recover   出画后的尾巴逐段看背景差怎么收；按背景更新的时间常数算恢复上界
        select    从第二轮全网格 CSV 重新推一遍挑选结果；噪声底那张表是哪一半数据算的
"""

import csv
import io
import json
import math
import os
import sys
from collections import deque

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OFF_DIR = os.path.join(ROOT, "tools", "build", "gate_offline")
RES = os.path.join(OFF_DIR, "results")
SEQS = os.path.join(ROOT, "tools", "build", "seqs")

if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8")

SEG_DIR = {"empty": "20261211-121513_D_empty2", "walk": "20261211-121802_D_walk4x",
           "still": "20261211-122544_D_still2x", "neg": "20261211-123226_D_neg_light_run"}
SEG_CN = {"empty": "空场", "walk": "走动", "still": "静止"}
DATASET = ("empty", "walk", "still")
SPLIT_AT = {"empty": 29.25, "walk": 19.25, "still": 19.27}       # 预登记 §2

# 预登记 §4、§5 的口径
L_D, T_PREP, S_REQ, QCAP = 0.060, 0.005, 0.140, 2
COVER_WIN_S, COVER_MIN = 1.0, 0.90
REC_WIN_S, REC_MAX_S = 1.0, 10.0
L_FIRST_MAX = 1.5
RED_PASS, RED_TARGET = 0.90, 0.95
STILL_MOTION_MAX, STILL_MIN_S = 2.0, 1.0
EMPTY_SKIP_S = 2.0
NAN = float("nan")

with open(os.path.join(RES, "chosen.json"), encoding="utf-8") as _f:
    CHOSEN = json.load(_f)
if CHOSEN["CD"] != 0.0:
    sys.exit("本脚本的采集侧只写了冷却 = 0 的情形，选定配置却是 CD=%s" % CHOSEN["CD"])


def fs(x):
    return "无法判定" if x != x else "%.2f s" % x


def fp(x):
    return "-" if x != x else "%.0f%%" % (100.0 * x)


def count_in(arr, a, b):
    """已排序的 arr 里落在 (a, b] 的个数。"""
    return int(np.searchsorted(arr, b, side="right") - np.searchsorted(arr, a, side="right"))


# ============================================================ 数据
def static_runs(t, motion, e):
    """事件内部的静止子区间（预登记 §3）: 相邻帧运动能量 < 2.0 的连续段，且从段前一帧到段末 >= 1.0 秒。返回 [(起始帧, 结束帧)]。"""
    m = motion[e["f_in"] + 1:e["f_out"] + 1] < STILL_MOTION_MAX
    d = np.diff(np.concatenate(([0], m.astype(np.int8), [0])))
    out = []
    for s, z in zip(np.where(d == 1)[0], np.where(d == -1)[0] - 1):
        i, j = e["f_in"] + 1 + int(s), e["f_in"] + 1 + int(z)
        if t[j] - t[i - 1] >= STILL_MIN_S:
            out.append((i - 1, j))
    return out


class Seg(object):
    """一段录像: 逐帧小图、时间、模型标签、质检运动能量、有人事件（真值）。"""

    def __init__(self, key, phase="p00", G=None):
        name = SEG_DIR[key]
        self.key, self.name = key, name
        self.t = np.load(os.path.join(OFF_DIR, "times", "%s.npy" % name))
        if G is None:
            G = np.load(os.path.join(OFF_DIR, "grids", "%s_g6_%s.npy" % (name, phase)))
        self.G = G
        with open(os.path.join(OFF_DIR, "labels", "%s_labels_dense.csv" % name), encoding="utf-8") as f:
            self.person = np.array([int(r["person"]) for r in csv.DictReader(f)], np.int8)
        with open(os.path.join(SEQS, name, "frames_index.csv"), encoding="utf-8") as f:
            self.motion = np.array([float(r["motion_energy"]) for r in csv.DictReader(f)], np.float64)
        if not (len(self.t) == len(self.G) == len(self.person) == len(self.motion)):
            sys.exit("%s: 帧数对不上 时间 %d / 小图 %d / 标签 %d / 质检 %d" % (
                name, len(self.t), len(self.G), len(self.person), len(self.motion)))
        with open(os.path.join(OFF_DIR, "truth.csv"), encoding="utf-8") as f:
            evs = sorted(((int(r["event"]), int(r["f_in"]), int(r["f_out"])) for r in csv.DictReader(f)
                          if r["segment"] == key), key=lambda x: x[1])
        self.events = []
        for eid, f_in, f_out in evs:
            e = {"id": eid, "f_in": f_in, "f_out": f_out}
            self.fix_event(e)
            self.events.append(e)

    def fix_event(self, e):
        e["t_in"], e["t_out"] = float(self.t[e["f_in"]]), float(self.t[e["f_out"]])
        e["statics"] = static_runs(self.t, self.motion, e)


def load(phase="p00", G=None):
    return {key: Seg(key, phase, G[key] if G else None) for key in DATASET}


def thin(segs, step):
    """隔 step 帧取 1 帧（模拟显示线程跟不上、门控看到的帧变稀）。"""
    out = {}
    for key in DATASET:
        s = Seg.__new__(Seg)
        s.key, s.name = key, segs[key].name
        s.t, s.G, s.person, s.motion = (getattr(segs[key], a)[::step] for a in ("t", "G", "person", "motion"))
        s.events = []
        for e0 in segs[key].events:
            e = {"id": e0["id"], "f_in": e0["f_in"] // step, "f_out": e0["f_out"] // step}
            s.fix_event(e)
            s.events.append(e)
        out[key] = s
    return out


# ============================================================ 三路检测（独立写法）
def fd_counts(G, tpx):
    """路①: 与上一帧逐点差 >= tpx 的点数，整段向量化。"""
    g = G.astype(np.int16)
    out = np.zeros(len(G), np.int64)
    out[1:] = (np.abs(g[1:] - g[:-1]) >= tpx).sum(axis=(1, 2))
    return out


def detect(seg, tpx=None, k_ema=None, hth=None):
    """三路检测，照预登记 §4 的整数口径。背景是 8 位小数的定点数: acc += ((cur << 8) - acc) >> k。
    返回 fd / bd / hd（直方图距离）/ light（光照事件）/ hit / stamps（写下的运动时间戳 = 帧时间 + 显示滞后）。"""
    tpx = CHOSEN["Tpx"] if tpx is None else tpx
    k_ema = CHOSEN["k"] if k_ema is None else k_ema
    hth = CHOSEN["Hth"] if hth is None else hth
    G, t = seg.G, seg.t
    fd = fd_counts(G, tpx)
    hist = np.stack([np.bincount(x.ravel(), minlength=64) for x in G]).astype(np.int64)
    hd = np.zeros(len(G))
    hd[1:] = np.abs(hist[1:] - hist[:-1]).sum(axis=1) / (2.0 * G[0].size)
    bd = np.zeros(len(G), np.int64)
    light = np.zeros(len(G), bool)
    acc = G[0].astype(np.int32) << 8
    for i in range(1, len(G)):
        cur = G[i].astype(np.int32)
        bg8 = (acc + 128) >> 8
        bd[i] = int((np.abs(cur - bg8) >= tpx).sum())
        light[i] = hd[i] >= hth
        if light[i]:
            acc = cur << 8
        else:
            acc += ((cur << 8) - acc) >> k_ema
    sig = {"fd": fd, "bd": bd, "hd": hd, "light": light}
    return finish_sig(seg, sig, CHOSEN["K"], CHOSEN["N"])


def finish_sig(seg, sig, k_hit, n_deb):
    """组合判定: 帧差或背景差 >= 命中阈值算命中; 连续 n_deb 帧命中才写时间戳。"""
    hit = (sig["fd"] >= k_hit) | (sig["bd"] >= k_hit)
    stamps, run = [], 0
    for i in range(len(seg.t)):
        run = run + 1 if hit[i] else 0
        if run >= n_deb:
            stamps.append(float(seg.t[i]) + L_D)
    out = dict(sig)
    out["hit"], out["stamps"] = hit, np.array(stamps, np.float64)
    return out


# ============================================================ 采集侧 → 上传
def capture(t, stamps, win=None, hb=None):
    """采集线程: 心跳到点放行；或距最近一个可见的运动时间戳不足 win 秒放行（冷却 = 0）。返回 (是否放行, 1 心跳 / 2 活跃窗 / 0 跳过)。"""
    win = CHOSEN["W"] if win is None else win
    hb = CHOSEN["H"] if hb is None else hb
    passed = np.zeros(len(t), bool)
    why = np.zeros(len(t), np.int8)
    next_hb = float(t[0])
    for m in range(len(t)):
        tm = float(t[m])
        j = int(np.searchsorted(stamps, tm, side="right"))          # 到这一帧为止可见的时间戳个数
        if tm >= next_hb:
            passed[m], why[m] = True, 1
            next_hb = tm + hb
        elif j and tm - stamps[j - 1] < win:
            passed[m], why[m] = True, 2
    return passed, why


def uploader(t, passed, s_req=S_REQ, dt=0.001):
    """上传线程 + 容量 2 的队列，按 1 毫秒一步推进。返回 (发出的帧号, 发出时刻)。"""
    sends_f, sends_t = [], []
    q = deque()
    free_at = -1.0
    i, step, n = 0, 0, len(t)
    while i < n or q:
        now = step * dt
        if q and now >= free_at:                       # 空闲: 取队头, 落盘后发出
            sends_f.append(q.popleft()[0])
            sends_t.append(now + T_PREP)
            free_at = now + T_PREP + s_req
        while i < n and t[i] <= now:                   # 到这一刻为止到达的帧
            if passed[i]:
                q.append((i, t[i]))
                if len(q) > QCAP:
                    q.popleft()
            i += 1
        step += 1
    return np.array(sends_f, np.int64), np.array(sends_t, np.float64)


def reupload(segs, r, s_req=S_REQ):
    for key in DATASET:
        t = segs[key].t
        r[key]["fb"], r[key]["tb"] = uploader(t, r[key]["passed"], s_req)
        r[key]["fa"], r[key]["ta"] = uploader(t, np.ones(len(t), bool), s_req)
    return r


def run(segs, sigs=None, s_req=S_REQ):
    r = {}
    for key in DATASET:
        sig = sigs[key] if sigs is not None else detect(segs[key])
        r[key] = {"sig": sig}
        r[key]["passed"], r[key]["why"] = capture(segs[key].t, sig["stamps"])
    return reupload(segs, r, s_req)


# ============================================================ 判据
def eval_event(seg, x, e, shift=0.0):
    """一个有人事件的各项数。shift > 0: 假定人其实比真值早 shift 秒入画（查真值标晚了会怎样）。"""
    t_in = e["t_in"] - shift
    f_in = int(np.searchsorted(seg.t, t_in))
    sel = (x["fb"] >= f_in) & (x["fb"] <= e["f_out"])
    sends = np.sort(x["tb"][sel])
    row = {"n_req": int(sel.sum()), "n_pos": int(sum(int(seg.person[f]) for f in x["fb"][sel])),
           "covered": bool(sel.any())}
    row["l_first"] = float(sends[0] - t_in) if sel.any() else NAN
    row["first_is_hb"] = bool(x["why"][x["fb"][sel][0]] == 1) if sel.any() else False
    c4 = []
    for a, b in e["statics"]:
        ta, tb = float(seg.t[a]), float(seg.t[b])
        u = np.arange(ta, tb, 0.001)
        has = ((u[:, None] - COVER_WIN_S < sends[None, :]) & (sends[None, :] <= u[:, None])).any(axis=1)
        c4.append(float(has.mean()))
    row["c4_min"] = min(c4) if c4 else NAN
    # C5: 放行的帧数 / 发出的请求数 回到「任意 1 秒内 <= 1」所用的时间
    t_end = float(seg.t[-1])
    pt = seg.t[x["passed"]]
    rec = {}
    for name, arr in (("pass", pt), ("req", x["tb"])):
        rec[name] = NAN
        u = e["t_out"]
        while u <= min(e["t_out"] + REC_MAX_S, t_end) + 1e-9:
            if count_in(arr, u - REC_WIN_S, u) <= 1:
                rec[name] = u - e["t_out"]
                break
            u += 0.01
    row["rec_pass"], row["rec_req"] = rec["pass"], rec["req"]
    row["known"] = bool(rec["pass"] == rec["pass"] or t_end >= e["t_out"] + REC_MAX_S)
    row["tail"] = t_end - e["t_out"]
    return row


def eval_ranges(segs, r, ranges):
    """ranges: {段: (起, 止)}，事件按入画时刻落在这个区间里来选。"""
    c = {"events": []}
    key = "empty"
    seg, x = segs[key], r[key]
    a, b = ranges[key]
    i0, i1 = int(np.searchsorted(seg.t, a)), int(np.searchsorted(seg.t, b))
    nb, na = count_in(x["tb"], a, b), count_in(x["ta"], a, b)
    c["empty"] = {"b": nb, "a": na, "red": 1.0 - nb / na, "hb": int((x["why"][i0:i1] == 1).sum()),
                  "act": int((x["why"][i0:i1] == 2).sum()), "frames": i1 - i0, "npass": int(x["passed"][i0:i1].sum())}
    for key in ("walk", "still"):
        seg, x = segs[key], r[key]
        a, b = ranges[key]
        for e in seg.events:
            if a <= e["t_in"] < b:
                row = eval_event(seg, x, e)
                row.update(seg=key, id=e["id"], t_in=e["t_in"], t_out=e["t_out"], n_static=len(e["statics"]))
                c["events"].append(row)
    return c


def val_ranges(segs):
    return {key: (SPLIT_AT[key], float(segs[key].t[-1]) + 1.0) for key in DATASET}


def tune_ranges(segs):
    return {key: (0.0, SPLIT_AT[key]) for key in DATASET}


def whole_ranges(segs):
    return {key: (0.0, float(segs[key].t[-1]) + 1.0) for key in DATASET}


def verdict(c):
    em, ev = c["empty"], c["events"]
    v = {"C1": em["red"], "C1_pass": em["red"] >= RED_PASS, "C1_target": em["red"] >= RED_TARGET}
    lf = [e["l_first"] for e in ev if e["covered"]]
    v["C2_max"] = max(lf) if lf else NAN
    v["C2_pass"] = bool(ev) and all(e["covered"] and e["l_first"] <= L_FIRST_MAX for e in ev)
    v["C3_miss"] = sum(1 for e in ev if not e["covered"])
    c4 = [e["c4_min"] for e in ev if e["n_static"]]
    v["C4_min"] = min(c4) if c4 else NAN
    v["C4_pass"] = all(y >= COVER_MIN for y in c4)
    kn = [e["rec_pass"] for e in ev if e["known"]]
    v["C5_max"] = max(kn) if kn else NAN
    v["C5_unknown"] = len(ev) - len(kn)
    v["C5_pass"] = bool(ev) and all(e["known"] and e["rec_pass"] <= REC_MAX_S for e in ev)
    v["c1_4"] = bool(v["C1_pass"] and v["C2_pass"] and not v["C3_miss"] and v["C4_pass"])
    v["all"] = v["c1_4"] and v["C5_pass"]
    return v


def show(label, c, v=None):
    v = v or verdict(c)
    em = c["empty"]
    ev = c["events"]
    c4 = [e["c4_min"] for e in ev if e["n_static"]]
    print("%s: C1 %.2f%%（请求 B %d / A %d；放行 %d / %d 帧 = 副本降 %.1f%%，其中心跳 %d、活跃窗 %d） | C2 最大 %s | C3 漏 %d / %d | C4 最小 %s | "
          "C5 放行率口径 可判定最大 %s（无法判定 %d）、请求率口径 %s → C1–C4 %s，五条 %s" % (
              label, 100.0 * em["red"], em["b"], em["a"], em["npass"], em["frames"], 100.0 * (1.0 - em["npass"] / em["frames"]),
              em["hb"], em["act"], fs(v["C2_max"]), v["C3_miss"], len(ev), fp(min(c4)) if c4 else "-", fs(v["C5_max"]), v["C5_unknown"],
              fs(max([e["rec_req"] for e in ev if e["known"]] + [NAN])), "过" if v["c1_4"] else "不过", "全过" if v["all"] else "不全过"))


def show_events(c):
    for e in c["events"]:
        print("  %s E%d  入画 %.2f–%.2f 秒（%.2f 秒） 首检 %s（首个请求是%s） 事件内请求 %d、模型判有人 %d 静止区间 %d 个、C4 %s | "
              "恢复 放行率 %s / 请求率 %s（出画后录像还剩 %.1f 秒）" % (
                  SEG_CN[e["seg"]], e["id"], e["t_in"], e["t_out"], e["t_out"] - e["t_in"], fs(e["l_first"]),
                  "心跳" if e["first_is_hb"] else "门控放行", e["n_req"], e["n_pos"], e["n_static"], fp(e["c4_min"]),
                  fs(e["rec_pass"]), fs(e["rec_req"]), e["tail"]))


# ============================================================ base
def item_base(segs):
    print("\n=== base：独立实现重算 C1–C5，并与 gate_sim 的逐帧结论对账 ===")
    r = run(segs)
    print("与 gate_sim 的 timeline_*.csv 逐帧比（选定配置，整段）:")
    for key in DATASET:
        path = os.path.join(RES, "timeline_%s.csv" % key)
        if not os.path.exists(path):
            print("  %s: 没有 timeline 文件，跳过" % key)
            continue
        with open(path, encoding="utf-8") as f:
            rows = list(csv.DictReader(f))
        def col(name, typ):
            return np.array([row[name] for row in rows], typ)

        g = {"fd_cnt": col("fd_cnt", np.int64), "bd_cnt": col("bd_cnt", np.int64), "hdist": col("hdist", np.float64),
             "light": col("light", np.int8), "pass": col("pass", np.int8), "reason": col("reason", np.int8)}
        x = r[key]["sig"]
        d_fd = int(np.abs(x["fd"] - g["fd_cnt"].astype(np.int64)).max()) if len(rows) == len(x["fd"]) else -1
        d_bd = int(np.abs(x["bd"] - g["bd_cnt"].astype(np.int64)).max()) if len(rows) == len(x["bd"]) else -1
        d_hd = float(np.abs(x["hd"] - g["hdist"].astype(np.float64)).max()) if len(rows) == len(x["hd"]) else -1.0
        same_light = int((x["light"] == (g["light"] > 0)).sum())
        same_pass = int((r[key]["passed"] == (g["pass"] > 0)).sum())
        same_reason = int((r[key]["why"] == g["reason"].astype(np.int8)).sum())
        n = len(rows)
        print("  %s: %d 帧 帧差最大差 %d 点、背景差最大差 %d 点、直方图距离最大差 %.5f；光照标记一致 %d、放行一致 %d、放行原因一致 %d" % (
            SEG_CN[key], n, d_fd, d_bd, d_hd, same_light, same_pass, same_reason))
    print("\n独立实现的结果（上传线程先落盘再发）:")
    show("调参段", eval_ranges(segs, r, tune_ranges(segs)))
    show("验收段", eval_ranges(segs, r, val_ranges(segs)))
    show("整  段", eval_ranges(segs, r, whole_ranges(segs)))
    print("验收段逐事件:")
    show_events(eval_ranges(segs, r, val_ranges(segs)))
    return r


# ============================================================ sens
def item_sens(segs):
    print("\n=== sens：服务耗时、取样相位、隔帧处理（gate_sim 报告里「请求耗时」「取样相位」两行是空跑，这里真跑）===")
    sigs = {key: detect(segs[key]) for key in DATASET}
    base = run(segs, sigs)
    for s, lab in ((0.106, "请求耗时 106 ms（R04 实测中位）"), (0.140, "请求耗时 140 ms（预登记取值）"),
                   (0.188, "请求耗时 188 ms（BL-01 实测推理中位）"),
                   (1.0 / 4.52 - T_PREP, "按 BL-01 实测 4.52 次/秒折算（每请求 %.0f ms）" % (1000.0 * (1.0 / 4.52 - T_PREP)))):
        r = reupload(segs, {k: dict(base[k]) for k in DATASET}, s)
        show(lab, eval_ranges(segs, r, val_ranges(segs)))
    segs22 = load("p22")
    r22 = run(segs22)
    show("取样相位 (2,2)（小图重新取点）", eval_ranges(segs22, r22, val_ranges(segs22)))
    show_events(eval_ranges(segs22, r22, val_ranges(segs22)))
    segs2 = thin(segs, 2)
    r2 = run(segs2)
    show("隔帧处理（门控每 2 帧才看到 1 帧，约 12.5 fps）", eval_ranges(segs2, r2, val_ranges(segs2)))
    show_events(eval_ranges(segs2, r2, val_ranges(segs2)))


# ============================================================ decoder
def read_mjpg(path):
    """独立于 seqs_check.read_stream 的切帧: 每帧 8 字节头（四字符码 rdhV + 4 字节大端长度）。"""
    with open(path, "rb") as f:
        data = f.read()
    frames, p, n = [], 0, len(data)
    while p + 8 <= n and data[p:p + 4] == b"rdhV":
        ln = int.from_bytes(data[p + 4:p + 8], "big")
        if p + 8 + ln > n:
            break
        frames.append((p + 8, ln))
        p += 8 + ln
    return data, frames


def item_decoder(segs):
    print("\n=== decoder：换 Pillow 的 JPEG 解码器重取小图（缓存里的用的是 OpenCV 的），再算一遍 ===")
    try:
        from PIL import Image
    except ImportError:
        print("没装 Pillow，跳过")
        return
    import PIL
    G2 = {}
    for key in DATASET:
        data, frames = read_mjpg(os.path.join(SEQS, SEG_DIR[key], "stream.mjpg"))
        n = min(len(segs[key].t), len(frames))
        G = np.zeros((n, 120, 160), np.uint8)
        bad, exif = 0, ""
        for i in range(n):
            off, ln = frames[i]
            im = Image.open(io.BytesIO(data[off:off + ln]))
            if i == 0:
                ori = im.getexif().get(274)
                exif = "；首帧 EXIF 方向标记 = %s" % ori if ori is not None else "；首帧没有 EXIF 方向标记"
            rgb = np.asarray(im.convert("RGB"))
            if rgb.shape != (480, 640, 3):
                bad += 1
                G[i] = segs[key].G[i]
                continue
            G[i] = rgb[0:480:4, 0:640:4, 1] >> 2
        d = np.abs(G.astype(np.int16) - segs[key].G[:n].astype(np.int16))
        per = d.reshape(n, -1).sum(axis=1)
        print("  %s: %d 帧，解不出 %d 帧%s；两个解码器的小图 不同的点占 %.4f%%，单帧最多 %d 个点不同，最大差 %d 级；有差别的帧 %d / %d" % (
            SEG_CN[key], n, bad, exif, 100.0 * float((d > 0).sum()) / d.size, int(per.max()), int(d.max()), int((per > 0).sum()), n))
        G2[key] = G
    print("Pillow 版本 %s" % PIL.__version__)
    segs_p = load(G=G2)
    r0 = run(segs)
    rp = run(segs_p)
    for key in DATASET:
        for name in ("fd", "bd"):
            dd = np.abs(r0[key]["sig"][name] - rp[key]["sig"][name])
            print("  %s %s 两个解码器逐帧最大差 %d 点" % (SEG_CN[key], "帧差" if name == "fd" else "背景差", int(dd.max())))
        print("  %s 命中逐帧不一致 %d 帧" % (SEG_CN[key], int((r0[key]["sig"]["hit"] != rp[key]["sig"]["hit"]).sum())))
    show("OpenCV 解码", eval_ranges(segs, r0, val_ranges(segs)))
    show("Pillow 解码", eval_ranges(segs_p, rp, val_ranges(segs_p)))
    show_events(eval_ranges(segs_p, rp, val_ranges(segs_p)))


# ============================================================ truth
def item_truth(segs, r):
    print("\n=== truth：真值边界挪动后会怎样；模型的阳性段与事件对不对得上 ===")
    print("假定人比真值更早入画（真值标晚了），首检延迟变成:")
    for shift in (0.25, 0.5, 1.0):
        worst, who = -1.0, ""
        for key in ("walk", "still"):
            for e in segs[key].events:
                row = eval_event(segs[key], r[key], e, shift)
                if row["covered"] and row["l_first"] > worst:
                    worst, who = row["l_first"], "%s E%d" % (SEG_CN[key], e["id"])
        print("  早 %.2f 秒: 最大首检 %.2f 秒（%s）→ %s" % (shift, worst, who, "仍 ≤ 1.5 秒" if worst <= L_FIRST_MAX else "超过 1.5 秒"))
    print("模型的阳性段（连续 >= 3 帧判有人）与真值事件对照:")
    for key in ("walk", "still"):
        seg = segs[key]
        on = seg.person > 0
        d = np.diff(np.concatenate(([0], on.astype(np.int8), [0])))
        runs = [(int(s), int(z)) for s, z in zip(np.where(d == 1)[0], np.where(d == -1)[0] - 1) if z - s + 1 >= 3]
        orphan = [(a, b) for a, b in runs if not any(e["f_in"] <= a <= e["f_out"] or e["f_in"] <= b <= e["f_out"] for e in seg.events)]
        print("  %s: 阳性段 %d 个，落在事件外的 %d 个%s" % (SEG_CN[key], len(runs), len(orphan),
                                                        "" if not orphan else "（" + "、".join("%.2f–%.2f 秒" % (seg.t[a], seg.t[b]) for a, b in orphan) + "）"))
        for e in seg.events:
            inside = seg.person[e["f_in"]:e["f_out"] + 1] > 0
            first_pos = int(np.argmax(inside)) if inside.any() else -1
            d2 = np.diff(np.concatenate(([0], (~inside).astype(np.int8), [0])))
            longest = max([int(z - s + 1) for s, z in zip(np.where(d2 == 1)[0], np.where(d2 == -1)[0] - 1)] + [0])
            print("    E%d %.2f–%.2f 秒: 事件内模型判有人占 %.0f%%，入画后 %.2f 秒才第一次判有人，事件内最长连续判无人 %.2f 秒" % (
                e["id"], e["t_in"], e["t_out"], 100.0 * inside.mean(),
                float(seg.t[e["f_in"] + first_pos] - e["t_in"]) if first_pos >= 0 else NAN, longest / ((len(seg.t) - 1) / float(seg.t[-1]))))


# ============================================================ room
def item_room(segs):
    print("\n=== room：验收段上点阈值 × 命中阈值的可用范围（其余参数不变）===")
    K0 = CHOSEN["K"]
    print("  点阈值 | 命中阈值 | C1 | 空场活跃窗放行帧 | C2 最大 | C3 漏 | C4 最小 | C5 可判定最大 | C1–C4")
    for tpx in (6, 8, 10, 12, 14):
        raw = {key: {n: v for n, v in detect(segs[key], tpx=tpx).items() if n in ("fd", "bd", "hd", "light")} for key in DATASET}
        for k_hit in (50, 100, 200, 400, 800):
            sigs = {key: finish_sig(segs[key], raw[key], k_hit, CHOSEN["N"]) for key in DATASET}
            c = eval_ranges(segs, run(segs, sigs), val_ranges(segs))
            v = verdict(c)
            print("  %d | %d | %.1f%% | %d | %s | %d | %s | %s | %s" % (
                tpx, k_hit, 100.0 * v["C1"], c["empty"]["act"], fs(v["C2_max"]), v["C3_miss"], fp(v["C4_min"]), fs(v["C5_max"]),
                "过" if v["c1_4"] else "不过"))
    print("\n每个事件第一次命中靠哪一路（整段回放，选定配置）:")
    r = run(segs)
    for key in ("walk", "still"):
        seg, x = segs[key], r[key]
        sig = x["sig"]
        i0 = int(np.searchsorted(seg.t, EMPTY_SKIP_S))
        print("  %s: 第 2 秒之后、事件之外 帧差最大 %d、背景差最大 %d（整段）" % (
            SEG_CN[key], int(max(sig["fd"][i0:].max(), 0)), int(max(sig["bd"][i0:].max(), 0))))
        for e in seg.events:
            lo = max(0, e["f_in"] - 5)
            idx = np.where(sig["hit"][lo:e["f_out"] + 1])[0]
            if not len(idx):
                print("    E%d: 没有命中" % e["id"])
                continue
            first = lo + int(idx[0])
            row = [y for y in eval_ranges(segs, r, whole_ranges(segs))["events"] if y["seg"] == key and y["id"] == e["id"]][0]
            weak = min(int(np.maximum(sig["fd"], sig["bd"])[a:b + 1].min()) for a, b in e["statics"]) if e["statics"] else -1
            print("    E%d: 入画后第 %d 帧首次命中（%.2f 秒后），那一帧 帧差 %d / 背景差 %d → 靠%s；事件内帧差峰值 %d、背景差峰值 %d；%s；出画后背景差第一次 < %d 用了 %s" % (
                e["id"], first - e["f_in"], float(seg.t[first] - e["t_in"]), int(sig["fd"][first]), int(sig["bd"][first]),
                "帧差" if sig["fd"][first] >= K0 else "背景差", int(sig["fd"][e["f_in"]:e["f_out"] + 1].max()),
                int(sig["bd"][e["f_in"]:e["f_out"] + 1].max()),
                "静止区间里最弱的一帧还剩 %d 点" % weak if weak >= 0 else "没有静止区间", K0,
                "无法判定" if not len(np.where(sig["bd"][e["f_out"]:] < K0)[0]) else
                "%.2f 秒" % float(seg.t[e["f_out"] + int(np.where(sig["bd"][e["f_out"]:] < K0)[0][0])] - e["t_out"])))
    return r


# ============================================================ recover
def item_recover(segs, r):
    print("\n=== recover：出画后的尾巴 ===")
    k_hit = CHOSEN["K"]
    for key in ("walk", "still"):
        seg, x = segs[key], r[key]
        fps = (len(seg.t) - 1) / float(seg.t[-1])
        tau = 2 ** CHOSEN["k"] / fps
        print("%s: %.2f fps，背景更新时间常数 2^%d / 帧率 = %.2f 秒；人走后背景里的残留差异最长 %.2f 秒降到点阈值 %d 以下（按最大差 63 级算），"
              "再加活跃窗 %.0f 秒与显示滞后 → 放行最迟约 %.1f 秒结束。前提: 画面回到入画前的样子、没有光照事件、自动曝光不跳变" % (
                  SEG_CN[key], fps, CHOSEN["k"], tau, tau * math.log(63.0 / CHOSEN["Tpx"]), CHOSEN["Tpx"], CHOSEN["W"],
                  tau * math.log(63.0 / CHOSEN["Tpx"]) + CHOSEN["W"] + L_D))
        for e in seg.events:
            t_end = float(seg.t[-1])
            sig = x["sig"]
            print("  E%d 出画 %.2f 秒，录像还剩 %.1f 秒" % (e["id"], e["t_out"], t_end - e["t_out"]))
            u = 0.0
            while u <= t_end - e["t_out"] + 1e-9 and u <= 6.0:
                i = min(int(np.searchsorted(seg.t, e["t_out"] + u)), len(seg.t) - 1)
                j = max(0, i - 12)
                n_pass = int(x["passed"][j:i + 1].sum())
                print("    +%.2f 秒: 帧差 %5d  背景差 %5d  命中 %s  这 0.5 秒放行 %2d 帧  全画面平均 G %.2f" % (
                    u, int(sig["fd"][i]), int(sig["bd"][i]), "是" if sig["hit"][i] else "否", n_pass, float(seg.G[i].mean())))
                u += 0.25
            idx = np.arange(e["f_out"] + 1, len(seg.t))
            if len(idx) >= 12:
                tt = seg.t[idx] - e["t_out"]
                yy = sig["bd"][idx].astype(np.float64)
                use = yy > 0
                if use.sum() >= 6:
                    a_, b_ = np.polyfit(tt[use], np.log(yy[use]), 1)
                    fit_tau = -1.0 / a_ if a_ < 0 else NAN
                    cross = (math.log(k_hit) - b_) / a_ if a_ < 0 and math.exp(b_) > k_hit else 0.0
                    print("    录像末尾这段背景差按指数拟合: 时间常数 %s，外推降到 %d 点要 %.2f 秒（外推，不是实测）" % (
                        "%.2f 秒" % fit_tau if fit_tau == fit_tau else "没有在下降", k_hit, cross + (CHOSEN["W"] if cross > 0 else 0.0)))


# ============================================================ select
def item_select(segs):
    print("\n=== select：从第二轮全网格 CSV 重新推一遍挑选结果；噪声底那张表是哪一半数据算的 ===")
    with open(os.path.join(RES, "tuning_grid_base.csv"), encoding="utf-8") as f:
        r1 = list(csv.DictReader(f))
    with open(os.path.join(RES, "tuning_grid_base_r2.csv"), encoding="utf-8") as f:
        rows = list(csv.DictReader(f))
    print("第一轮 %d 条，全过 %d 条；第二轮 %d 条，全过 %d 条" % (
        len(r1), sum(1 for x in r1 if x["all_pass"] == "True"), len(rows), sum(1 for x in rows if x["all_pass"] == "True")))
    print("第二轮的档位: 点阈值 %s；背景位移 %s；直方图阈值 %s；命中阈值 %s；防抖 %s；活跃窗 %s；冷却 %s" % tuple(
        sorted({float(x[c]) for x in rows}, key=float) for c in ("Tpx", "k", "Hth", "K", "N", "W", "CD")))
    ok = [x for x in rows if x["all_pass"] == "True"]
    for lab, col in (("点阈值", "Tpx"), ("背景位移", "k"), ("活跃窗", "W")):
        print("  全过的按%s: %s" % (lab, "、".join("%s: %d" % (v, sum(1 for x in ok if float(x[col]) == v)) for v in sorted({float(x[col]) for x in rows}))))

    def key(x):
        c4 = float(x["c4_mean"]) if x["c4_mean"] not in ("", "nan") else -1.0
        return (-round(float(x["objective"]), 4), -c4, float(x["gap_req_b"]), int(x["K"]), -float(x["W"]), int(x["N"]),
                int(x["Tpx"]), int(x["k"]), float(x["Hth"]), float(x["CD"]))

    ok.sort(key=key)
    bad = [x for x in ok if abs(float(x["objective"]) - min(int(x["det_peak"]) / int(x["K"]), int(x["K"]) / int(x["empty_peak"]))) > 1e-6]
    print("重排后前 5 名:")
    for x in ok[:5]:
        print("  %s" % {c: x[c] for c in ("Tpx", "k", "Hth", "K", "N", "W", "CD", "objective", "det_peak", "empty_peak", "C1", "C2_max", "C4_min")})
    top = ok[0]
    same = all(float(top[c]) == float(CHOSEN[c]) for c in ("Tpx", "k", "Hth", "K", "N", "W", "CD"))
    print("重排第一名与 chosen.json %s；objective 列与两个余量重算不一致的 %d 条；并列第一名的有 %d 条" % (
        "一致" if same else "不一致", len(bad), sum(1 for x in ok if abs(float(x["objective"]) - float(top["objective"])) < 1e-6)))
    print("噪声底（空场相邻帧差点数 中位 / 最大），点阈值 2–10:")
    print("  点阈值 | 调参段 | 验收段 | 整段")
    for tpx in (2, 3, 4, 5, 6, 8, 10):
        parts = []
        for ranges in (tune_ranges(segs), val_ranges(segs), whole_ranges(segs)):
            a, b = ranges["empty"]
            fd = fd_counts(segs["empty"].G, tpx)
            lo = max(int(np.searchsorted(segs["empty"].t, a)), int(np.searchsorted(segs["empty"].t, EMPTY_SKIP_S)))
            hi = int(np.searchsorted(segs["empty"].t, b))
            parts.append("%d / %d" % (int(np.median(fd[lo:hi])), int(fd[lo:hi].max())))
        print("  %d | %s | %s | %s" % (tpx, parts[0], parts[1], parts[2]))


ITEMS = ("base", "sens", "decoder", "truth", "room", "recover", "select")


def main():
    want = [a for a in sys.argv[1:] if a in ITEMS] or list(ITEMS)
    segs = load()
    r = None
    for name in ITEMS:
        if name not in want:
            continue
        if name in ("truth", "recover") and r is None:
            r = run(segs)
        {"base": lambda: item_base(segs), "sens": lambda: item_sens(segs), "decoder": lambda: item_decoder(segs),
         "truth": lambda: item_truth(segs, r), "room": lambda: item_room(segs), "recover": lambda: item_recover(segs, r),
         "select": lambda: item_select(segs)}[name]()


if __name__ == "__main__":
    main()
