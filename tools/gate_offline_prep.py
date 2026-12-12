#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gate_offline_prep.py —— PC 离线调参的数据准备：给 record 录回的每一帧建「服务端会怎么答」的逐帧标签，
                        并把每一帧按板端门控的取样口径抽成 160×120 的小图缓存起来
上游: tools/build/seqs/<目录>/ 下的 stream.mjpg 与 record.log（同 seqs_check.py）
下游: tools/build/gate_offline/ 下的 labels/<目录名>_labels_dense.csv、grids/<目录名>_g6_p<相位>.npy、times/<目录名>.npy
      只给 tools/gate_sim.py 用；不改数据集目录里的任何文件
依赖: OpenCV / numpy / ultralytics（服务端的 .venv；模型与置信度阈值同服务端）
只读输入；录像里有人，输出目录已被 .gitignore 忽略，不能进公开仓库

用法（仓库根目录，Git Bash）:
    cloud_detection_server/.venv/Scripts/python.exe tools/gate_offline_prep.py tools/build/seqs/<目录> [更多目录]

板端取样口径（任务书 §三 + mjpeg2rgb.c:91-94 实读）:
    摄像头 MJPG -> libjpeg 解成 RGB888 -> RGB565（G = G8 >> 2，直接截断，6 位）-> 每 4 行每 4 列取 1 个点的 G
    -> 160×120 = 19,200 点。这里用 OpenCV 解码后按同样的截断规则取 G，是板端的近似（两边都是 libjpeg-turbo，
    个别像素可能差 1 个最低位）；真正的数值以板上影子版的打印为准。

相位: 每 4 格取 1 点，取在哪一格（相位）板端实现时才定；这里同时存 (0,0) 与 (2,2) 两个相位，
      调参时用 (0,0)，(2,2) 只用来查结论对相位敏不敏感
"""

import csv
import os
import sys
import time

import cv2
import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SERVER_DIR = os.path.join(ROOT, "cloud_detection_server")
OUT_DIR = os.path.join(ROOT, "tools", "build", "gate_offline")
GRID_W, GRID_H = 160, 120
PHASES = ((0, 0), (2, 2))

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from seqs_check import read_stream, read_log  # noqa: E402

if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8")


def sample_g6(bgr, row0, col0):
    """按板端口径取 160×120 的 6 位 G：先 >> 2 截断成 RGB565 的 G，再每 4 行 4 列取 1 点。"""
    g8 = bgr[row0:row0 + GRID_H * 4:4, col0:col0 + GRID_W * 4:4, 1]
    return (g8 >> 2).astype(np.uint8)


def main():
    dirs = sys.argv[1:]
    if not dirs:
        sys.exit("用法: gate_offline_prep.py <数据集目录> [更多目录]")
    for sub in ("labels", "grids", "times"):
        os.makedirs(os.path.join(OUT_DIR, sub), exist_ok=True)

    sys.path.insert(0, SERVER_DIR)
    from app.config import Settings
    from app.detector import YoloDetector
    s = Settings.from_env()
    det = YoloDetector(os.path.join(SERVER_DIR, s.model_path) if not os.path.isabs(s.model_path) else s.model_path,
                       s.confidence_threshold)
    det.load()
    if not det.loaded:
        sys.exit("模型加载失败: %s" % det.load_error)
    print("model=%s conf=%.2f device=cpu" % (det.model_name, s.confidence_threshold))

    for d in dirs:
        name = os.path.basename(os.path.normpath(d))
        data, frames, tail = read_stream(os.path.join(d, "stream.mjpg"))
        rows = read_log(os.path.join(d, "record.log"))
        n = len(frames)
        if n == 0 or not rows:
            sys.exit("%s: 没有完整的帧或逐帧日志为空" % name)
        ts = np.array([r["ts"] for r in rows[:n]], np.float64)

        grids = {p: np.zeros((n, GRID_H, GRID_W), np.uint8) for p in PHASES}
        labels = []
        infer_ms = []
        t_start = time.perf_counter()
        for i, (off, length) in enumerate(frames):
            img = cv2.imdecode(np.frombuffer(data[off:off + length], np.uint8), cv2.IMREAD_COLOR)
            if img is None:
                sys.exit("%s: 第 %d 帧解不出" % (name, i))
            for p in PHASES:
                grids[p][i] = sample_g6(img, p[0], p[1])
            res = det.detect(img)
            infer_ms.append(res.inference_ms)
            people = [x for x in res.detections if x.class_name == "person"]
            best = max(people, key=lambda x: x.confidence) if people else None
            area = 0.0
            if best is not None:
                area = (best.x2 - best.x1) * (best.y2 - best.y1) / float(img.shape[0] * img.shape[1])
            labels.append([i, "%.6f" % (ts[i] - ts[0]), 1 if best else 0,
                           "%.3f" % best.confidence if best else "",
                           "%.3f" % area, len(people), len(res.detections), "%.1f" % res.inference_ms])
            if (i + 1) % 200 == 0:
                print("%s: %d/%d 帧, 累计 %.0f 秒" % (name, i + 1, n, time.perf_counter() - t_start), flush=True)

        with open(os.path.join(OUT_DIR, "labels", "%s_labels_dense.csv" % name), "w", newline="", encoding="utf-8") as f:
            w = csv.writer(f)
            w.writerow(["frame", "t_rel_s", "person", "person_conf", "person_box_area_frac", "n_person", "n_detections", "inference_ms"])
            w.writerows(labels)
        for p in PHASES:
            np.save(os.path.join(OUT_DIR, "grids", "%s_g6_p%d%d.npy" % (name, p[0], p[1])), grids[p])
        np.save(os.path.join(OUT_DIR, "times", "%s.npy" % name), ts - ts[0])
        pos = sum(r[2] for r in labels)
        print("%s 完成: %d 帧, 有人 %d 帧 (%.1f%%), 单帧推理中位 %.0f ms, 用时 %.0f 秒" % (
            name, n, pos, 100.0 * pos / n, float(np.median(infer_ms)), time.perf_counter() - t_start), flush=True)


if __name__ == "__main__":
    main()
