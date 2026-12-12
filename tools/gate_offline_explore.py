#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gate_offline_explore.py —— PC 离线调参的探索项：不属于预登记流程，只出报告，不参与选配置
上游: 与 tools/gate_sim.py 相同的缓存（tools/build/gate_offline/）与选定的配置（results/chosen.json）
下游: results/charts/noise_floor.png（点采样噪声底随点阈值的变化）、results/explore.md（终端同样打印）
两项探索:
    1. 点采样的噪声底随点阈值怎么变（只用调参段）——解释预登记网格为什么全不过
    2. 背景更新规则: 任务书原方案（每帧更新）对三种变体。先在调参段上比；
       「验收段补充观察」是看过验收结果之后追加的，不改变预登记结论，只是给选方案时多一份参考
用法（仓库根目录，Git Bash）:
    <python> tools/gate_offline_explore.py
"""

import json
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gate_sim as g  # noqa: E402

if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8")

TPXS = (2, 3, 4, 5, 6, 8, 10)
VARIANTS = (("base", "每帧更新（原方案）"), ("freeze", "命中帧不更新"), ("dual", "命中帧慢 8 倍"), ("gain", "先扣全画面平均差"))
LINES = []


def say(text=""):
    print(text)
    LINES.append(text)


def noise_floor():
    """点采样（每 4 格取 1 点、6 位 G）下，空场噪声底 / 走动峰值 / 静止的人 各是多少点，随点阈值怎么变。"""
    segs = {key: g.Seg(key, t_end=g.SPLIT_AT[key]) for key in g.DATASET}
    e1 = segs["still"].events[0]
    st = e1["statics"][0]
    ref = segs["still"].G[e1["f_in"] - 10].astype(np.int16)
    rows = []
    say("## 探索 1：点采样的噪声底（只用调参段）")
    say("")
    say("| 点阈值 Tpx | 空场相邻帧差点数 中位 / 最大 | 人走动时峰值 | 人站着不动时最大 | 人站着不动、与入画前画面比 中位 / 最小 |")
    say("|---|---|---|---|---|")
    for Tpx in TPXS:
        fd = {key: g.frame_diff_counts(segs[key].G, Tpx) for key in g.DATASET}
        i0 = int(np.searchsorted(segs["empty"].t, g.EMPTY_SKIP_S))
        emp = fd["empty"][i0:]
        walk_peak = max(int(fd["walk"][e["f_in"]:e["f_out"] + 1].max()) for e in segs["walk"].events)
        still_fd = int(fd["still"][st[0]:st[1] + 1].max())
        see = [int((np.abs(segs["still"].G[i].astype(np.int16) - ref) >= Tpx).sum()) for i in range(st[0], st[1] + 1)]
        rows.append((Tpx, int(np.median(emp)), int(emp.max()), walk_peak, still_fd, int(np.median(see)), int(min(see))))
        say("| %d | %d / %d | %d | %d | %d / %d |" % rows[-1])
    say("")

    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    plt.rcParams["font.sans-serif"] = ["Microsoft YaHei", "SimHei"]
    plt.rcParams["axes.unicode_minus"] = False
    x = np.arange(len(TPXS))
    fig, ax = plt.subplots(figsize=(11, 6))
    ax.axvspan(-0.5, 1.5, color="#ff9d3c", alpha=0.18, lw=0)
    ax.plot(x, [r[2] for r in rows], "o-", color="#1f77b4", label="空场：相邻帧差点数 最大值")
    ax.plot(x, [r[1] for r in rows], ":", color="#1f77b4", label="空场：相邻帧差点数 中位数")
    ax.plot(x, [r[3] for r in rows], "s-", color="#d62728", label="人走动时：相邻帧差点数 峰值")
    ax.plot(x, [r[4] for r in rows], "^-", color="#7f7f7f", label="人站着不动时：相邻帧差点数 最大值（与空场重合）")
    ax.plot(x, [r[5] for r in rows], "d-", color="#2ca02c", label="人站着不动时：与入画前画面的差点数 中位数")
    ax.axhline(200, color="k", ls="--", lw=1, label="预登记网格里最大的命中阈值 K=200")
    ax.set_yscale("log")
    ax.set_ylim(2, 1.2e5)
    ax.set_xticks(x)
    ax.set_xticklabels([str(v) for v in TPXS])
    ax.set_xlabel("点阈值（6 位 G 的最低位；1 位 = 8 位灰度的 4 级）")
    ax.set_ylabel("点数（19200 点里，对数）")
    ax.set_title("调参段：点采样的噪声底与人的信号，随点阈值的变化", fontsize=12)
    ax.annotate("橙色 = 预登记的档位（2 / 3 / 4）：\n空场噪声底高于网格里所有 K", xy=(1.5, 230), xytext=(2.6, 9000),
                arrowprops=dict(arrowstyle="->", color="#c06000"), fontsize=10, color="#c06000")
    ax.legend(loc="lower left", fontsize=9)
    ax.grid(True, which="major", alpha=0.3)
    fig.tight_layout()
    out = os.path.join(g.RES, "charts", "noise_floor.png")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    fig.savefig(out, dpi=130)
    say("图: `results/charts/noise_floor.png`")
    say("")


def run_variant(cfg, variant, tuning):
    """一组配置跑一遍。tuning=True 只用调参段（各段从开头到切分点），否则整段回放、只取验收段的数。"""
    c = dict(cfg, variant=variant)
    res = {}
    for key in g.DATASET + (("neg",) if not tuning else ()):
        seg = g.Seg(key, t_end=g.SPLIT_AT[key]) if tuning else g.Seg(key)
        sig = g.seg_signals(seg, c)
        rb = g.simulate(seg, sig, c)
        ra = g.simulate(seg, sig, c, gate_on=False)
        ta, tb = (0.0, g.SPLIT_AT[key]) if tuning else (g.SPLIT_AT.get(key, 0.0), float(seg.t[-1]) + 1.0)
        res[key] = (seg, sig, rb, ra, g.half_metrics(seg, rb, ra, ta, tb) if key in g.DATASET else None)
    return res


def fall_text(seg, sig, e, K):
    """人出画后，背景差点数第一次落到 K 以下用了多久。"""
    below = np.where(sig["bd"][e["f_out"]:] < K)[0]
    return "%.2f 秒" % (seg.t[e["f_out"] + below[0]] - e["t_out"]) if len(below) else "到录像结束都没回落"


def variant_table(cfg):
    say("## 探索 2：背景更新规则（不属于预登记流程）")
    say("")
    say("其余参数取选定配置: Tpx=%d K=%d k=%d Hth=%.2f N=%d W=%.0fs CD=%.0fs H=%.0fs" % (
        cfg["Tpx"], cfg["K"], cfg["k"], cfg["Hth"], cfg["N"], cfg["W"], cfg["CD"], cfg["H"]))
    say("")
    say("### 调参段上并排比")
    say("")
    say("| 规则 | 空场请求 B/A | 首检最大 | 静止保持 C4 | 恢复最大 | 五条全过 | 静止区间内背景差点数 起/最低/末（K=%d） | 区间内逐帧命中 | 人出画后背景差回落到 K 以下 |" % cfg["K"])
    say("|---|---|---|---|---|---|---|---|---|")
    for variant, name in VARIANTS:
        res = run_variant(cfg, variant, True)
        parts = {key: res[key][4] for key in g.DATASET}
        v = g.verdict(parts)
        seg, sig = res["still"][0], res["still"][1]
        st_txt, hit_txt, fall_txt = "-", "-", "-"
        for e in seg.events:
            for a, b in e["statics"]:
                st_txt = "%d/%d/%d" % (sig["bd"][a], sig["bd"][a:b + 1].min(), sig["bd"][b])
                hit_txt = "%.0f%%" % (100.0 * ((sig["fd"][a:b + 1] >= cfg["K"]) | (sig["bd"][a:b + 1] >= cfg["K"])).mean())
            fall_txt = fall_text(seg, sig, e, cfg["K"])
        say("| %s | %d/%d | %.2f s | %.0f%% | %s | %s | %s | %s | %s |" % (
            name, parts["empty"]["n_req_b"], parts["empty"]["n_req_a"], v["C2_max"], 100 * v["C4_min"],
            ("%.2f s" % v["C5_trec_max"]) if v["C5_trec_max"] == v["C5_trec_max"] else "无法判定",
            "全过" if v["all_pass"] else "不过", st_txt, hit_txt, fall_txt))
    say("")

    say("### 验收段补充观察（看过验收结果之后追加，不改变预登记结论）")
    say("")
    say("| 规则 | 空场请求 B/A（降幅） | 首检最大 | 漏检 | 静止保持 C4 | 恢复（可判定事件最大） | 五条全过 | 静止区间内背景差点数 最低 / 末（验收段的两个区间） | 两次事件间隙里的请求 B（A 侧 22 / 21） |")
    say("|---|---|---|---|---|---|---|---|---|")
    full = {variant: run_variant(cfg, variant, False) for variant, _ in VARIANTS}
    for variant, name in VARIANTS:
        res = full[variant]
        parts = {key: res[key][4] for key in g.DATASET}
        v = g.verdict(parts)
        seg, sig = res["still"][0], res["still"][1]
        st_txt = ", ".join("%d / %d" % (sig["bd"][a:b + 1].min(), sig["bd"][b]) for e in seg.events for a, b in e["statics"] if e["t_in"] >= g.SPLIT_AT["still"])
        gaps = " / ".join(str(e["tail_b"]) for e in parts["walk"]["events"][:2])
        say("| %s | %d/%d（%.1f%%） | %.2f s | %d/4 | %.0f%% | %s | %s | %s | %s |" % (
            name, parts["empty"]["n_req_b"], parts["empty"]["n_req_a"], 100 * v["C1"], v["C2_max"], v["C3_n_miss"], 100 * v["C4_min"],
            ("%.2f s" % v["C5_trec_max"]) if v["C5_trec_max"] == v["C5_trec_max"] else "无", "全过" if v["all_pass"] else "不过", st_txt, gaps))
    say("")
    say("负样本段（人 32.32 秒出画，32.86 秒降光照，帧率同时从 25 掉到 15 档）:")
    say("")
    say("| 规则 | 全段请求 B/A | 光照事件次数 | 33 秒之后的请求 B/A | 降光照后放行率回到「任意 1 秒 ≤ 1 次」用时 |")
    say("|---|---|---|---|---|")
    for variant, name in VARIANTS:
        res = full[variant]
        seg, sig, rb, ra, _ = res["neg"]
        sb = np.array([r[1] for r in rb["reqs"]], np.float64)
        sa = np.array([r[1] for r in ra["reqs"]], np.float64)
        idx = np.where(sig["light"] & (seg.t > 30.0))[0]
        t0 = float(seg.t[idx[0]]) if len(idx) else float("nan")
        rec = float("nan")
        u = t0
        while u <= float(seg.t[-1]) + 1e-9:
            if np.count_nonzero((sb > u - 1.0) & (sb <= u)) <= 1:
                rec = u - t0
                break
            u += 0.02
        say("| %s | %d/%d | %d | %d/%d | %s |" % (
            name, len(sb), len(sa), int(sig["light"].sum()), int((sb > 33.0).sum()), int((sa > 33.0).sum()),
            ("%.2f 秒" % rec) if rec == rec else "到录像结束都没回落"))
    say("")


def main():
    noise_floor()
    cfg = json.load(open(os.path.join(g.RES, "chosen.json"), encoding="utf-8"))
    variant_table(cfg)
    with open(os.path.join(g.RES, "explore.md"), "w", encoding="utf-8") as f:
        f.write("\n".join(LINES) + "\n")


if __name__ == "__main__":
    main()
