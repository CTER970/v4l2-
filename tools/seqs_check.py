#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
seqs_check.py —— `bash tools/deploy.sh record <秒> <轮名>` 录回的数据集质检
上游: tools/build/seqs/<时间>_<轮名>/ 下的 stream.mjpg（每帧 8 字节大端头: 四字符码 Vhdr + 帧长度, 落盘字节是 "rdhV" + 4 字节长度）、
      record.log（板上 v4l2-ctl --verbose 的逐帧行: 序号 / bytesused / 驱动时间戳）、cues.txt（报时记录）、manifest.txt
下游: qc_report.md 与两张缩略图给人看（画面、剧本只能人眼确认）；
      frames_index.csv / labels_person.csv 给 PC 离线调参当帧索引和「有没有人」粗标签
依赖: OpenCV / numpy（用服务端的 .venv 跑）；--person 另需 ultralytics，与服务端同一个模型、同一个置信度阈值
只读输入；输出只写进同一个目录（录像里有人，这个目录不能进公开仓库）

用法（仓库根目录，Git Bash）:
    cloud_detection_server/.venv/Scripts/python.exe tools/seqs_check.py tools/build/seqs/<目录> [--person] [--step 5] [--expect-empty]

    --person         每 --step 帧取 1 帧跑检测，写 labels_person.csv；不加就只查帧与亮度
    --step N         --person 的抽样间隔，默认 5（25fps 下约每秒 5 帧）
    --expect-empty   声明这一段应该全程没人：用运动能量查（不靠模型），超标记警告并请人看缩略图

五项检查与过线口径（① 的硬指标不过即不通过；② ③ 必须人看图确认；④ ⑤ 给参考判定）:
    ① 帧数与解码    帧头数 = 逐帧日志行数、每帧长度 = 日志 bytesused、全部可解码且分辨率一致且为 640×480、
                    平均帧率 >= MIN_FPS；第 10 秒之后帧间隔 > GAP_MS 的断档数（>0 记警告）
    ② 画面          分辨率、清晰度参考值（拉普拉斯方差中位数，只作参考）；虚焦、机位是否同真机由人看 contact_overview.jpg
    ③ 事件          不看剧本：按运动能量从画面里切出「有人在动」的区间（events.csv），每个事件配起始 / 中间 / 结束三帧
                    （contact_events.jpg），由人确认后当标签。开头空场不足 10 秒、末尾动作被截断、事件之间
                    没有 5 秒以上空场，这三条只记警告
    ④ 没人段        --expect-empty 用运动能量查（稳态最大值 <= MOTION_EMPTY_MAX）；--person 的抽样标签只代表服务端会怎么答，
                    不是「有没有人」的真值（实测: 当前倒装机位下模型把镜头前的人判成 cat）
    ⑤ 亮度          开头 10 秒内收敛（从收敛时刻到第 10 秒，每帧平均亮度都在基准 ±LUMA_TOL 以内）且收敛时刻 <= SETTLE_MAX_S；
                    第 10 秒之后相邻帧平均亮度跳变 > LUMA_JUMP 记警告（开关灯、遮挡镜头）
"""

import argparse
import csv
import os
import re
import struct
import sys

import cv2
import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SERVER_DIR = os.path.join(ROOT, "cloud_detection_server")

MAGIC = b"rdhV"          # 四字符码 Vhdr 按大端写出（v4l2-ctl 的 write_u32 就是 htonl）
EXPECT_W, EXPECT_H = 640, 480
LEAD_S = 10.0          # 剧本规定每段开头 10 秒空场, 留给自动曝光稳定; ① ⑤ 的「稳态」都从第 10 秒算起
MIN_FPS = 20.0         # 口径 25fps; 首帧延迟与启动期算在里面, 20 是下限
GAP_MS = 200.0         # 稳态里帧间隔超过它算一次断档 (25fps 的标称间隔是 40ms)
LUMA_TOL = 0.03        # 收敛判定: 相对基准亮度的容差
SETTLE_MAX_S = 8.0     # 收敛时刻的上限 (留至少 2 秒稳定空场给第 10 秒的第一个动作)
LUMA_JUMP = 8.0        # 稳态里相邻帧平均亮度跳变的上限 (0–255 灰度级)
MOTION_EMPTY_MAX = 1.5 # 声明「全程没人」的段: 稳态运动能量 (相邻帧 160×120 灰度平均绝对差) 的上限 (临时值, 首次实测后再决定是否调整)
EVT_MIN = 2.5          # 事件切分: 平滑后的运动能量超过它算「有人在动」; 实际阈值取 max(EVT_MIN, 3 x 稳态底噪中位) (临时值)
EVT_MERGE_S = 0.8      # 两个事件间隔小于它就并成一个
EVT_MIN_S = 0.3        # 短于它的事件丢掉
EVT_LONG_S = 3.0       # 持续超过它的事件记为「停留或持续」, 否则记为「短暂经过」
EVT_BRIDGE_MAX_S = 10.0  # 两个运动事件之间模型一直判有人 (人站着不动就没有运动), 合起来不超过它就并成一个事件

RE_DQ = re.compile(r"^cap dqbuf:\s*(\d+)\s+seq:\s*(\d+)\s+bytesused:\s*(\d+)\s+ts:\s*([0-9.]+)")
RE_CUE = re.compile(r"^(\d+(?:\.\d+)?)\s+(\d+)\s+(.*)$")

if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8")


def read_stream(path):
    """按 8 字节帧头切出每一帧。返回 (整文件字节, [(数据起始偏移, 长度)], 截断的尾帧或 None)。"""
    with open(path, "rb") as f:
        data = f.read()
    frames = []
    off = 0
    n = len(data)
    tail = None
    while off + 8 <= n:
        if data[off:off + 4] != MAGIC:
            sys.exit("第 %d 字节处不是帧头 Vhdr：板上的 v4l2-ctl 录制格式与预期不符" % off)
        length = struct.unpack_from(">I", data, off + 4)[0]
        end = off + 8 + length
        if end > n:
            tail = (len(frames), length, n - off - 8)   # 录满被 timeout 结束时最后一帧可能没写完, 属正常
            break
        frames.append((off + 8, length))
        off = end
    return data, frames, tail


def read_log(path):
    rows = []
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = RE_DQ.match(line)
            if m:
                rows.append({"buf": int(m.group(1)), "seq": int(m.group(2)), "used": int(m.group(3)), "ts": float(m.group(4))})
    return rows


def read_cues(path):
    cues = []
    if os.path.exists(path):
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                m = RE_CUE.match(line.strip())
                if m:
                    cues.append({"up": float(m.group(1)), "mark": int(m.group(2)), "text": m.group(3)})
    return cues


def decode(data, off, length):
    return cv2.imdecode(np.frombuffer(data[off:off + length], np.uint8), cv2.IMREAD_COLOR)


def frame_at(times, t):
    """取时间最接近 t 的帧序号。"""
    return int(np.argmin(np.abs(times - t)))


def contact_sheet(data, frames, picks, out_path, cols=4, thumb=(320, 240)):
    """picks: [(帧序号, 图注)]。图注只用 ASCII: OpenCV 的 putText 画不了中文。"""
    if not picks:
        return False
    rows = (len(picks) + cols - 1) // cols
    sheet = np.zeros((rows * (thumb[1] + 22), cols * thumb[0], 3), np.uint8)
    for k, (idx, caption) in enumerate(picks):
        off, length = frames[idx]
        img = decode(data, off, length)
        if img is None:
            continue
        img = cv2.resize(img, thumb)
        r, c = divmod(k, cols)
        y, x = r * (thumb[1] + 22), c * thumb[0]
        sheet[y:y + thumb[1], x:x + thumb[0]] = img
        cv2.putText(sheet, "f=%d %s" % (idx, caption), (x + 4, y + thumb[1] + 17),
                    cv2.FONT_HERSHEY_SIMPLEX, 0.45, (255, 255, 255), 1, cv2.LINE_AA)
    return cv2.imwrite(out_path, sheet)


def find_events(motion, t_rel):
    """按运动能量从画面里切出「有人在动」的区间。返回 (稳态底噪中位, 阈值, [(起始帧, 结束帧)])。"""
    dt = float(np.median(np.diff(t_rel))) if len(t_rel) > 1 else 0.04
    half = max(1, int(round(0.1 / dt)))          # 滑动最大值的半宽, 约 0.1 秒: 单帧尖峰不算, 连续几帧高才算
    smooth = np.array([motion[max(0, i - half):i + half + 1].max() for i in range(len(motion))])
    steady = motion[t_rel >= LEAD_S]
    base = float(np.median(steady)) if len(steady) else 0.0
    thr = max(EVT_MIN, 3.0 * base)
    on = smooth > thr
    spans = []
    i = 0
    while i < len(on):
        if on[i]:
            j = i
            while j + 1 < len(on) and on[j + 1]:
                j += 1
            spans.append([i, j])
            i = j + 1
        else:
            i += 1
    merged = []
    for s in spans:
        if merged and t_rel[s[0]] - t_rel[merged[-1][1]] < EVT_MERGE_S:
            merged[-1][1] = s[1]
        else:
            merged.append(s)
    return base, thr, [tuple(s) for s in merged if t_rel[s[1]] - t_rel[s[0]] >= EVT_MIN_S]


def main():
    ap = argparse.ArgumentParser(description="record 录回数据的质检")
    ap.add_argument("dir")
    ap.add_argument("--person", action="store_true")
    ap.add_argument("--step", type=int, default=5)
    ap.add_argument("--expect-empty", action="store_true")
    args = ap.parse_args()
    d = args.dir

    stream = os.path.join(d, "stream.mjpg")
    log = os.path.join(d, "record.log")
    cues_path = os.path.join(d, "cues.txt")
    for p in (stream, log):
        if not os.path.exists(p):
            sys.exit("缺文件: %s" % p)

    data, frames, tail = read_stream(stream)
    rows = read_log(log)
    cues = read_cues(cues_path)
    n = len(frames)
    if n == 0 or not rows:
        sys.exit("录像里没有完整的帧，或逐帧日志是空的")

    lines = []
    fails = 0
    warns = 0

    def item(tag, ok, text):
        nonlocal fails, warns
        if ok == "pass":
            mark = "[通过]"
        elif ok == "warn":
            mark = "[警告]"
            warns += 1
        else:
            mark = "[不通过]"
            fails += 1
        lines.append("%s %s %s" % (mark, tag, text))

    # ---------- ① 帧数与解码 ----------
    # 录满被 timeout 结束时, v4l2-ctl 的用户态缓冲里可能还压着最后一帧的一部分: 日志比录像多 1 行属正常
    item("① 帧数", "pass" if 0 <= len(rows) - n <= 1 else "fail",
         "录像 %d 帧%s, 逐帧日志 %d 行" % (n, "（最后一帧没写完, 已丢弃）" if tail else "", len(rows)))
    bad_len = [i for i in range(min(n, len(rows))) if frames[i][1] != rows[i]["used"]]
    item("① 帧长", "pass" if not bad_len else "fail",
         "每帧长度与日志 bytesused 一致" if not bad_len else "有 %d 帧对不上, 第一处是第 %d 帧" % (len(bad_len), bad_len[0]))

    ts = np.array([r["ts"] for r in rows[:n]])
    t_rel = ts - ts[0]
    dur = float(t_rel[-1]) if n > 1 else 0.0
    fps = (n - 1) / dur if dur > 0 else 0.0
    item("① 帧率", "pass" if fps >= MIN_FPS else "fail",
         "平均 %.2f fps, 首帧之后 %.2f 秒; 日志序号 %d–%d" % (fps, dur, rows[0]["seq"], rows[n - 1]["seq"]))

    bad_dec = 0
    bad_res = 0
    luma = np.zeros(n)
    motion = np.zeros(n)   # 与前一帧的平均绝对差 (160×120 灰度): 空场静止时应接近 0, 有人入画会明显抬高
    res_set = set()
    prev_small = None
    for i, (off, length) in enumerate(frames):
        img = decode(data, off, length)
        if img is None:
            bad_dec += 1
            prev_small = None
            continue
        h, w = img.shape[:2]
        res_set.add((w, h))
        if (w, h) != (EXPECT_W, EXPECT_H):
            bad_res += 1
        small = cv2.cvtColor(cv2.resize(img, (160, 120), interpolation=cv2.INTER_AREA), cv2.COLOR_BGR2GRAY).astype(np.float32)
        luma[i] = small.mean()
        if prev_small is not None:
            motion[i] = float(np.abs(small - prev_small).mean())
        prev_small = small
    item("① 解码", "pass" if bad_dec == 0 else "fail", "%d 帧全部可解码" % n if not bad_dec else "%d 帧解不出" % bad_dec)
    item("① 分辨率", "pass" if not bad_res else "fail",
         "全部 %d×%d" % (EXPECT_W, EXPECT_H) if not bad_res else "有 %d 帧不是 %d×%d, 实际出现: %s" % (bad_res, EXPECT_W, EXPECT_H, sorted(res_set)))

    if n > 2:
        dt = np.diff(t_rel) * 1000.0
        steady = t_rel[1:] >= LEAD_S
        if not steady.any():
            lines.append("[警告] ① 断档 录像只有 %.2f 秒, 不到第 %.0f 秒, 没有稳态段可查（正式数据集每段至少 40 秒）" % (dur, LEAD_S))
            warns += 1
        else:
            med = float(np.median(dt[steady]))
            gaps = np.where(steady & (dt > GAP_MS))[0]
            worst = sorted(gaps, key=lambda k: -dt[k])[:5]
            item("① 断档", "pass" if len(gaps) == 0 else "warn",
                 "第 %d 秒之后帧间隔中位 %.1f ms, 最大 %.1f ms, 超过 %.0f ms 的断档 %d 次" % (LEAD_S, med, float(dt[steady].max()), GAP_MS, len(gaps))
                 + ("" if not worst else "; 最大几处在 " + ", ".join("%.2f s（%.0f ms）" % (t_rel[k + 1], dt[k]) for k in worst)))
        early = np.where(t_rel[1:] < LEAD_S)[0]
        lines.append("        启动期（前 %.0f 秒）: 帧间隔最大 %.1f ms, 前 3 个间隔 %s ms" % (
            LEAD_S, float(dt[early].max()) if len(early) else 0.0, ", ".join("%.0f" % x for x in dt[:3])))

    steady_any = n > 2 and bool((t_rel[1:] >= LEAD_S).any())
    if steady_any:
        steady_t = t_rel[1:][t_rel[1:] >= LEAD_S]
        ms = motion[1:][t_rel[1:] >= LEAD_S]
        k = int(np.argmax(ms))
        lines.append("        运动能量（相邻帧 160×120 灰度平均绝对差）: 第 %.0f 秒之后中位 %.2f, 最大 %.2f（第 %.2f 秒）" % (
            LEAD_S, float(np.median(ms)), float(ms[k]), steady_t[k]))

    # ---------- ② 画面 ----------
    var_lap = []
    for i in range(0, n, 25):
        off, length = frames[i]
        img = decode(data, off, length)
        if img is not None:
            var_lap.append(float(cv2.Laplacian(cv2.cvtColor(img, cv2.COLOR_BGR2GRAY), cv2.CV_64F).var()))
    lines.append("[待确认] ② 画面: 清晰度参考值（拉普拉斯方差）中位 %.1f, 最小 %.1f, 最大 %.1f; 虚焦与机位请看 contact_overview.jpg" % (
        float(np.median(var_lap)), min(var_lap), max(var_lap)))
    picks = []
    for k in range(24):
        t = dur * k / 24.0
        picks.append((frame_at(t_rel, t), "t=%.1fs" % t_rel[frame_at(t_rel, t)]))
    overview = os.path.join(d, "contact_overview.jpg")
    if contact_sheet(data, frames, picks, overview, cols=6):
        lines.append("        缩略图: %s" % overview)

    # ---------- 模型抽样标签（给事件表和 ④ 用）----------
    person_hit = {}
    model_note = ""
    if args.person:
        sys.path.insert(0, SERVER_DIR)
        from app.config import Settings
        from app.detector import YoloDetector
        s = Settings.from_env()
        det = YoloDetector(os.path.join(SERVER_DIR, s.model_path) if not os.path.isabs(s.model_path) else s.model_path, s.confidence_threshold)
        det.load()
        if not det.loaded:
            sys.exit("模型加载失败: %s" % det.load_error)
        labels = []
        infer_ms = []
        with open(os.path.join(d, "labels_person.csv"), "w", newline="", encoding="utf-8") as f:
            w = csv.writer(f)
            w.writerow(["frame", "t_rel_s", "person", "person_conf", "n_detections"])
            for i in range(0, n, args.step):
                off, length = frames[i]
                res = det.detect(decode(data, off, length))
                infer_ms.append(res.inference_ms)
                conf = [x.confidence for x in res.detections if x.class_name == "person"]
                labels.append((i, 1 if conf else 0))
                person_hit[i] = labels[-1][1]
                w.writerow([i, "%.3f" % t_rel[i], labels[-1][1], "%.3f" % max(conf) if conf else "", len(res.detections)])
        pos = sum(h for _, h in labels)
        model_note = "④ 标签: 模型 %s, 置信度阈值 %.2f; 抽样 %d 帧（每 %d 帧取 1 帧）, 有人 %d 帧（%.1f%%）, 单帧推理中位 %.0f ms" % (
            det.model_name, s.confidence_threshold, len(labels), args.step, pos, 100.0 * pos / len(labels) if labels else 0.0, float(np.median(infer_ms)))

    # ---------- ③ 事件：按实际画面切分，不看剧本 ----------
    # 2026-12-11 取消固定时间表：动作的顺序与时机随人，标签事后从画面里切出来、再由人对着抽帧确认
    events = []
    empty = []
    base = thr = 0.0
    if n > 2:
        base, thr, spans = find_events(motion, t_rel)
        # 人站着不动时没有运动, 一次「停留」会被切成进场、出场两个事件:
        # 两个事件之间模型一直判有人, 且合起来不超过 EVT_BRIDGE_MAX_S, 就并成一个
        joined = []
        for a, b in spans:
            if joined and person_hit:
                gap = [person_hit[i] for i in range(joined[-1][1] + 1, a) if i in person_hit]
                if gap and t_rel[b] - t_rel[joined[-1][1]] <= EVT_BRIDGE_MAX_S and sum(gap) * 2 >= len(gap):
                    joined[-1][1] = b
                    continue
            joined.append([a, b])
        for a, b in joined:
            lab = [person_hit[i] for i in range(a, b + 1) if i in person_hit]
            length = float(t_rel[b] - t_rel[a])
            events.append({"a": float(t_rel[a]), "b": float(t_rel[b]), "dur": length, "peak": float(motion[a:b + 1].max()),
                           "person": (100.0 * sum(lab) / len(lab)) if lab else None,
                           "kind": "短暂经过" if length < EVT_LONG_S else "停留或持续"})
        cur = LEAD_S
        for ev in events:
            if ev["a"] - cur >= 1.0:
                empty.append((cur, ev["a"]))
            cur = max(cur, ev["b"])
        if dur - cur >= 1.0:
            empty.append((cur, dur))
        with open(os.path.join(d, "events.csv"), "w", newline="", encoding="utf-8") as f:
            w = csv.writer(f)
            w.writerow(["event", "start_s", "end_s", "duration_s", "peak_motion", "person_pct_of_sampled", "kind"])
            for k, ev in enumerate(events):
                w.writerow([k + 1, "%.2f" % ev["a"], "%.2f" % ev["b"], "%.2f" % ev["dur"], "%.2f" % ev["peak"],
                            "" if ev["person"] is None else "%.0f" % ev["person"], ev["kind"]])
        lines.append("[待确认] ③ 事件: 按运动能量从画面里切出 %d 个（阈值 %.2f = max(%.1f, 3 × 底噪 %.2f)）; 确认后事件表就是这段的标签" % (
            len(events), thr, EVT_MIN, base))
        for k, ev in enumerate(events):
            lines.append("        E%d  %5.1f–%5.1f 秒  %4.1f 秒  峰值 %5.1f  %s  %s" % (
                k + 1, ev["a"], ev["b"], ev["dur"], ev["peak"],
                ("服务端判有人 %2.0f%%" % ev["person"]) if ev["person"] is not None else "未跑模型", ev["kind"]))
        lines.append("        空场区间（第 %.0f 秒之后、事件之外）: %s" % (LEAD_S, ", ".join(
            "%.1f–%.1f 秒（运动最大 %.1f）" % (a, b, float(motion[(t_rel >= a) & (t_rel <= b)].max())) for a, b in empty) or "没有"))
        picks = []
        for k, ev in enumerate(events):
            for tag, t in (("start", ev["a"]), ("mid", (ev["a"] + ev["b"]) / 2.0), ("end", ev["b"])):
                idx = frame_at(t_rel, t)
                picks.append((idx, "E%d %s t=%.1fs" % (k + 1, tag, t_rel[idx])))
        sheet = os.path.join(d, "contact_events.jpg")
        if contact_sheet(data, frames, picks, sheet, cols=3):
            lines.append("        缩略图: %s（每个事件的起始 / 中间 / 结束各一帧）" % sheet)
        # 三条纪律对应的提醒（只警告，不判不通过）
        if events and events[0]["a"] < LEAD_S:
            warns += 1
            lines.append("[警告] ③ 第 %.1f 秒就有人入画, 开头空场不足 %.0f 秒" % (events[0]["a"], LEAD_S))
        if events and dur - events[-1]["b"] < 2.0:
            warns += 1
            lines.append("[警告] ③ 最后一个事件离录完只剩 %.1f 秒, 动作可能被截断" % (dur - events[-1]["b"]))
        if events and not args.expect_empty and not [x for x in empty if x[1] - x[0] >= 5.0]:
            warns += 1
            lines.append("[警告] ③ 事件之间没有 5 秒以上的空场, 这段的空场样本不够")

    # 报时记录只作参考（标签以事件表为准）
    if cues:
        lag = cues[0]["up"] - float(ts[0])
        cue_t = [c["up"] - float(ts[0]) for c in cues]
        lines.append("③ 报时记录: %d 条（只作参考）; 报时时钟比第一帧晚 %.2f 秒" % (len(cues), lag))
        if not 0.0 <= lag <= 2.0:
            warns += 1
            lines[-1] = lines[-1].replace("③ 报时记录", "[警告] ③ 报时记录")
        picks = []
        for k, c in enumerate(cues):
            idx = frame_at(t_rel, cue_t[k])
            picks.append((idx, "t=%.1fs cue%d" % (t_rel[idx], c["mark"])))
        sheet = os.path.join(d, "contact_cues.jpg")
        if contact_sheet(data, frames, picks, sheet):
            lines.append("        " + " | ".join("%ds %s" % (c["mark"], c["text"]) for c in cues))
            lines.append("        缩略图: %s" % sheet)

    # ---------- ④ 没人段 ----------
    # 用事件表查（不依赖模型）; 模型标签只代表「服务端会怎么答」, 供事件表对照
    if args.expect_empty:
        if n > 2:
            item("④ 没人段", "pass" if not events else "warn",
                 "声明了全程没人: 没有切出事件, 稳态运动能量最大 %.2f（底噪 %.2f）" % (float(motion[1:][t_rel[1:] >= LEAD_S].max()), base)
                 if not events else "声明了全程没人, 却切出 %d 个事件, 见事件表" % len(events))
        else:
            item("④ 没人段", "warn", "录像不到第 %.0f 秒, 没有稳态段可查" % LEAD_S)
    if args.person:
        lines.append(model_note)
        lines.append("[待确认] ④ 模型标签代表服务端会怎么答; 与事件表对不上的地方, 以抽帧缩略图为准")
    # ---------- ⑤ 亮度 ----------
    # 只看开头空场（到第一个事件之前）: 人一入画亮度就会变, 那不算曝光没收敛
    t_limit = min(LEAD_S, events[0]["a"]) if events else LEAD_S
    lead = np.where((t_rel >= t_limit - 2.0) & (t_rel <= t_limit))[0]
    if n > 2 and t_limit < 4.0:
        item("⑤ 收敛", "warn", "第 %.1f 秒就有人入画, 开头空场不到 4 秒, 曝光收敛没法单独判" % t_limit)
    elif n > 2 and len(lead) > 5:
        ref = float(np.median(luma[lead]))
        inside = np.abs(luma - ref) <= max(LUMA_TOL * ref, 1.0)
        before = np.where(t_rel <= t_limit)[0]
        # 收敛时刻 = 开头空场里第一个「从这帧起一直留在带内」的帧
        run_ok = inside[before]
        first = next((k for k, ok in enumerate(run_ok) if run_ok[k:].all()), None)
        settle = float(t_rel[before[first]]) if first is not None else float("nan")
        ok5 = (not np.isnan(settle)) and settle <= SETTLE_MAX_S
        item("⑤ 收敛", "pass" if ok5 else "fail",
             "开头 %.1f 秒的基准亮度 %.1f, 第 %.2f 秒起进入 ±%.0f%% 并保持到第 %.1f 秒（收敛上限 %.0f 秒）" % (
                 t_limit, ref, settle, LUMA_TOL * 100, t_limit, SETTLE_MAX_S) if not np.isnan(settle)
             else "开头 %.1f 秒内亮度没有稳定进 ±%.0f%%（基准 %.1f）" % (t_limit, LUMA_TOL * 100, ref))
        steady_idx = np.where(t_rel >= LEAD_S)[0]
        if len(steady_idx) > 1:
            jump = np.abs(np.diff(luma[steady_idx]))
            k = int(np.argmax(jump))
            item("⑤ 跳变", "pass" if float(jump[k]) <= LUMA_JUMP else "warn",
                 "第 %d 秒之后相邻帧平均亮度最大跳变 %.1f（第 %.2f 秒）, 稳态亮度范围 %.1f–%.1f" % (
                     LEAD_S, float(jump[k]), t_rel[steady_idx[k]], float(luma[steady_idx].min()), float(luma[steady_idx].max())))
        lines.append("        开头亮度（每秒一帧）: " + " ".join("%.0f" % luma[frame_at(t_rel, t)] for t in np.arange(0.0, min(LEAD_S, dur), 1.0)))

    # ---------- 落盘 ----------
    with open(os.path.join(d, "frames_index.csv"), "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["frame", "t_rel_s", "ts_monotonic", "seq", "bytes", "mean_gray", "motion_energy"])
        for i in range(n):
            w.writerow([i, "%.6f" % t_rel[i], "%.6f" % ts[i], rows[i]["seq"], frames[i][1], "%.2f" % luma[i], "%.3f" % motion[i]])

    head = ["# 质检报告", "", "目录: `%s`" % os.path.basename(d), ""]
    verdict = "不通过" if fails else ("通过（有警告）" if warns else "通过")
    tail_txt = "；尾帧被截断（录满时正常）" if tail else ""
    head.append("结论: **%s**（不通过 %d, 警告 %d）——%d 帧, %.2f 秒, %.2f fps%s" % (verdict, fails, warns, n, dur, fps, tail_txt))
    head.append("")
    report = "\n".join(head + lines) + "\n"
    with open(os.path.join(d, "qc_report.md"), "w", encoding="utf-8") as f:
        f.write(report)
    print(report, end="")
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
