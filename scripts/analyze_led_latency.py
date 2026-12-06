#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
analyze_led_latency.py - 方案B 分析脚本

用高帧率视频同时拍下「实物 LED」和「服务器显示器」，逐帧找 LED 亮起与
屏幕上光斑出现的时刻，时间差即端到端（光 -> 屏幕）延迟。

用法示例:
  python3 scripts/analyze_led_latency.py led_test.mp4 \
      --led 80,220,60,60 --screen 520,180,320,240 --fps 240

也可以先交互式框选:
  python3 scripts/analyze_led_latency.py led_test.mp4 --select --fps 240

依赖: pip install opencv-python-headless numpy

拍摄建议:
  - LED 闪烁间隔保持不规则（0.5~1.0s），避免周期信号造成延迟歧义。
  - 手机慢动作请用固定帧率、手动曝光；LED 和显示器尽量放在同一水平带，
    避免卷帘快门在垂直方向引入额外时间差。
  - 屏幕 ROI 只框住 LED 在画面上的成像区域，不要包含其它亮内容。
"""

from __future__ import annotations

import argparse
import csv
import sys

import numpy as np
import cv2

ROTATE_MAP = {
    90: cv2.ROTATE_90_CLOCKWISE,
    180: cv2.ROTATE_180,
    270: cv2.ROTATE_90_COUNTERCLOCKWISE,
}


# ---------------------------------------------------------------- 参数与工具

def parse_roi(text: str) -> tuple[int, int, int, int]:
    parts = [p for p in text.replace(":", ",").replace(" ", ",").split(",") if p]
    if len(parts) != 4:
        raise argparse.ArgumentTypeError("ROI 格式应为 x,y,w,h")
    try:
        x, y, w, h = (int(float(p)) for p in parts)
    except ValueError:
        raise argparse.ArgumentTypeError(f"ROI 不是数字: {text}")
    if w <= 0 or h <= 0:
        raise argparse.ArgumentTypeError("ROI 宽高必须为正")
    return x, y, w, h


def crop_roi(frame: np.ndarray, roi: tuple[int, int, int, int]) -> np.ndarray:
    x, y, w, h = roi
    H, W = frame.shape[:2]
    x0, y0 = max(0, x), max(0, y)
    x1, y1 = min(W, x + w), min(H, y + h)
    if x1 - x0 < 2 or y1 - y0 < 2:
        raise ValueError(f"ROI 越界或过小: {roi}, 帧尺寸 {W}x{H}")
    return frame[y0:y1, x0:x1]


def led_level(roi_bgr: np.ndarray) -> float:
    """LED 亮度：取灰度 99 分位，对 ROI 内少量杂散像素不敏感。"""
    gray = cv2.cvtColor(roi_bgr, cv2.COLOR_BGR2GRAY)
    return float(np.percentile(gray, 99))


def screen_level(roi_bgr: np.ndarray, bright_thr: int) -> float:
    """屏幕亮度：亮像素占比。用最大通道值，兼容 DVS 的红色/绿色事件点。"""
    mx = roi_bgr.max(axis=2)
    return float(np.count_nonzero(mx >= bright_thr)) / float(mx.size)


def rotate_frame(frame: np.ndarray, deg: int) -> np.ndarray:
    if deg == 0:
        return frame
    code = ROTATE_MAP.get(deg)
    if code is None:
        raise ValueError(f"不支持的旋转角度: {deg}")
    return cv2.rotate(frame, code)


# ---------------------------------------------------------------- 信号与边沿

def detect_rises(sig: np.ndarray, fps: float, frame_offset: int,
                 low_pct: float, high_pct: float,
                 lo_frac: float, hi_frac: float,
                 min_off_frames: int) -> list[float]:
    """滞回检测上升沿，返回秒级时间（带亚帧插值）。"""
    if sig.size < 3:
        return []

    lo = float(np.percentile(sig, low_pct))
    hi = float(np.percentile(sig, high_pct))
    span = hi - lo
    if span < 1e-9:
        return []

    thr_lo = lo + span * lo_frac
    thr_hi = lo + span * hi_frac
    below = sig < thr_lo

    # 每个位置之前连续处于低电平的帧数，用于抑制单帧噪声
    run = np.zeros(sig.size, dtype=np.int32)
    cnt = 0
    for i in range(sig.size):
        cnt = cnt + 1 if below[i] else 0
        run[i] = cnt

    edges: list[float] = []
    i = 0
    n = sig.size
    while i < n:
        if not below[i]:
            i += 1
            continue
        j = i
        while j < n and below[j]:
            j += 1
        if j >= n:
            break
        if run[j - 1] < min_off_frames:
            i = j
            continue

        k = j
        while k < n and sig[k] < thr_hi:
            k += 1
        if k >= n:
            break

        s0 = float(sig[k - 1]) if k > 0 else float(sig[k])
        s1 = float(sig[k])
        if s1 > s0:
            frac = (thr_hi - s0) / (s1 - s0)
        else:
            frac = 1.0
        edges.append((frame_offset + k - 1 + frac) / fps)

        i = k
        while i < n and sig[i] >= thr_lo:
            i += 1
    return edges


# ---------------------------------------------------------------- 延迟估计

def estimate_delay(led: list[float], scr: list[float],
                   max_delay_ms: float, bin_ms: float = 0.5):
    """对所有「屏幕沿 - LED 沿」做直方图，峰值即延迟。

    这样不依赖两列边沿的索引对齐，能容忍开头/结尾缺失的边沿。
    返回 (delay_s, peak_score, second_score, all_diffs_ms)。
    """
    diffs = []
    for l in led:
        for s in scr:
            d_ms = (s - l) * 1000.0
            if 0.0 < d_ms <= max_delay_ms:
                diffs.append(d_ms)
    if not diffs:
        return None, 0.0, 0.0, np.array([])

    diffs = np.asarray(diffs, dtype=np.float64)
    nb = int(max_delay_ms / bin_ms) + 2
    hist, _ = np.histogram(diffs, bins=np.arange(0, (nb + 1) * bin_ms, bin_ms))
    smooth = np.convolve(hist, np.ones(5) / 5.0, mode="same")

    peak_i = int(np.argmax(smooth))
    best = float(smooth[peak_i])

    half = max(1, int(round(10.0 / bin_ms)))  # 排除峰附近 ±10ms
    mask = np.ones_like(smooth, dtype=bool)
    mask[max(0, peak_i - half): peak_i + half + 1] = False
    second = float(smooth[mask].max()) if mask.any() else 0.0

    delay_s = (peak_i * bin_ms + bin_ms / 2.0) / 1000.0
    return delay_s, best, second, diffs


def match_pairs(led: list[float], scr: list[float],
                delay_s: float, tol_s: float):
    """按延迟先验做一对一贪心匹配，返回 [(led_time, scr_time, latency_s)]。"""
    cands = []
    for i, l in enumerate(led):
        for j, s in enumerate(scr):
            d = s - l
            if abs(d - delay_s) <= tol_s:
                cands.append((abs(d - delay_s), i, j))
    cands.sort(key=lambda x: x[0])

    used_l, used_s = set(), set()
    pairs = []
    for _, i, j in cands:
        if i in used_l or j in used_s:
            continue
        used_l.add(i)
        used_s.add(j)
        pairs.append((led[i], scr[j], scr[j] - led[i]))
    pairs.sort(key=lambda p: p[0])
    return pairs


# ---------------------------------------------------------------- 主流程

def analyze(args: argparse.Namespace) -> int:
    cap = cv2.VideoCapture(args.video)
    if not cap.isOpened():
        print(f"错误: 无法打开视频 {args.video}", file=sys.stderr)
        return 2

    meta_fps = float(cap.get(cv2.CAP_PROP_FPS) or 0.0)
    fps = args.fps if args.fps > 0 else meta_fps
    if fps <= 0:
        print("错误: 无法从视频读出帧率，请用 --fps 指定", file=sys.stderr)
        return 2
    if args.fps > 0 and meta_fps > 0 and abs(meta_fps - args.fps) > 1.0:
        print(f"提示: 视频元数据帧率 {meta_fps:.3f}，使用指定值 {args.fps}")

    total = int(cap.get(cv2.CAP_PROP_FRAME_COUNT) or 0)
    duration = total / fps if total > 0 else 0.0
    print(f"视频: {args.video}  fps={fps:.3f}  帧数={total}  时长={duration:.2f}s")

    start_idx = max(0, int(args.start_s * fps))
    end_idx = int(args.end_s * fps) if args.end_s > 0 else 0

    # 交互式框选：读取首帧
    led_roi, scr_roi = args.led, args.screen
    if args.select:
        cap.set(cv2.CAP_PROP_POS_FRAMES, 0)
        ok, first = cap.read()
        if not ok:
            print("错误: 无法读取首帧", file=sys.stderr)
            return 2
        first = rotate_frame(first, args.rotate)
        try:
            led_roi = tuple(int(v) for v in cv2.selectROI("1/2: 框选 LED", first, False))
            scr_roi = tuple(int(v) for v in cv2.selectROI("2/2: 框选服务器屏幕", first, False))
            cv2.destroyAllWindows()
        except cv2.error as e:
            print(f"错误: 交互框选失败（需要图形界面）: {e}", file=sys.stderr)
            return 2
        if led_roi[2] == 0 or scr_roi[2] == 0:
            print("错误: 未完成 ROI 框选", file=sys.stderr)
            return 2
        cap.set(cv2.CAP_PROP_POS_FRAMES, 0)  # 框选读取过首帧，重置后再分析

    if led_roi is None or scr_roi is None:
        print("错误: 需要 --led 和 --screen（或使用 --select）", file=sys.stderr)
        return 2

    print(f"LED ROI:    {led_roi}")
    print(f"屏幕 ROI:   {scr_roi}")

    sig_led: list[float] = []
    sig_scr: list[float] = []
    idx = 0
    first_window_idx = start_idx
    frame_h = 0

    while True:
        ok, frame = cap.read()
        if not ok:
            break
        if idx < start_idx or (end_idx and idx >= end_idx):
            idx += 1
            continue
        frame = rotate_frame(frame, args.rotate)
        frame_h = frame.shape[0]
        sig_led.append(led_level(crop_roi(frame, led_roi)))
        sig_scr.append(screen_level(crop_roi(frame, scr_roi), args.bright_threshold))
        idx += 1

    cap.release()

    if len(sig_led) < 10:
        print("错误: 有效帧数过少，检查 --start-s/--end-s 或视频路径", file=sys.stderr)
        return 2

    if args.preview:
        # 用首帧画框，方便确认 ROI 是否准确
        cap2 = cv2.VideoCapture(args.video)
        ok, first = cap2.read()
        cap2.release()
        if ok:
            first = rotate_frame(first, args.rotate)
            cv2.rectangle(first, (led_roi[0], led_roi[1]),
                          (led_roi[0] + led_roi[2], led_roi[1] + led_roi[3]), (0, 255, 0), 2)
            cv2.rectangle(first, (scr_roi[0], scr_roi[1]),
                          (scr_roi[0] + scr_roi[2], scr_roi[1] + scr_roi[3]), (0, 255, 255), 2)
            cv2.imwrite(args.preview, first)
            print(f"ROI 预览已保存: {args.preview}")

    led_edges = detect_rises(np.asarray(sig_led), fps, first_window_idx,
                             args.low_pct, args.high_pct,
                             args.lo_frac, args.hi_frac, args.min_off_frames)
    scr_edges = detect_rises(np.asarray(sig_scr), fps, first_window_idx,
                             args.low_pct, args.high_pct,
                             args.lo_frac, args.hi_frac, args.min_off_frames)

    print(f"检测到 LED 上升沿 {len(led_edges)} 个，屏幕上升沿 {len(scr_edges)} 个")
    if len(led_edges) < 2 or len(scr_edges) < 2:
        print("错误: 边沿太少。常见原因: ROI 不准、LED 没进入相机视野、"
              "服务器屏幕没有显示该相机画面、或 LED 一直常亮。", file=sys.stderr)
        return 1

    delay_s, best, second, diffs = estimate_delay(led_edges, scr_edges, args.max_delay_ms)
    if delay_s is None:
        print(f"错误: 在 0~{args.max_delay_ms:.0f}ms 内找不到匹配的延迟。"
              "请确认屏幕里显示的是同一路画面。", file=sys.stderr)
        return 1

    tol_s = args.match_tol_ms / 1000.0 if args.match_tol_ms > 0 else 1.5 / fps
    pairs = match_pairs(led_edges, scr_edges, delay_s, tol_s)

    lat_ms = np.asarray([p[2] for p in pairs], dtype=np.float64) * 1000.0
    print()
    print(f"延迟峰值: {delay_s * 1000.0:.1f} ms"
          f"（匹配 {len(pairs)} 对，容差 ±{tol_s * 1000.0:.1f} ms）")
    if lat_ms.size == 0:
        print("错误: 没有配对成功的样本", file=sys.stderr)
        return 1

    p50, p95 = np.percentile(lat_ms, [50, 95])
    print(f"统计: min={lat_ms.min():.1f}  p50={p50:.1f}  p95={p95:.1f}  "
          f"max={lat_ms.max():.1f}  mean={lat_ms.mean():.1f}  std={lat_ms.std():.1f} (ms)")
    print(f"建议取 min={lat_ms.min():.1f} ms 作为真实延迟估计"
          "（它扣除了显示器停留/刷新带来的正向偏置）")

    if second > 0 and second >= 0.6 * best:
        print("警告: 直方图存在强度接近的次峰（{:.1f} vs {:.1f}），"
              "LED 闪烁间隔可能太规律，无法区分相差一个闪烁周期的延迟。"
              "建议用不规则间隔（0.5~1.0s）重拍。".format(second, best))

    # 卷帘快门提示
    dy = abs((scr_roi[1] + scr_roi[3] / 2) - (led_roi[1] + led_roi[3] / 2))
    if frame_h > 0:
        skew_ms = dy / frame_h * (1000.0 / fps)
        if skew_ms >= 1.0:
            print(f"提示: 两 ROI 垂直中心相差 {dy:.0f} 行；若相机是卷帘快门，"
                  f"可能引入约 {skew_ms:.1f} ms 偏差（把两者放在同一水平带可规避）。")

    if args.csv:
        with open(args.csv, "w", newline="", encoding="utf-8") as f:
            w = csv.writer(f)
            w.writerow(["pair", "led_time_s", "screen_time_s", "latency_ms"])
            for i, (l, s, d) in enumerate(pairs):
                w.writerow([i, f"{l:.6f}", f"{s:.6f}", f"{d * 1000.0:.3f}"])
        print(f"明细已保存: {args.csv}")

    return 0


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        description="LED 闪烁 + 高速录像的端到端延迟分析",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    p.add_argument("video", help="高帧率视频文件")
    p.add_argument("--led", type=parse_roi, help="实物 LED 的 ROI: x,y,w,h")
    p.add_argument("--screen", type=parse_roi, help="服务器屏幕上 LED 成像区域的 ROI: x,y,w,h")
    p.add_argument("--select", action="store_true", help="交互式框选两个 ROI（需要图形界面）")
    p.add_argument("--fps", type=float, default=0.0, help="覆盖视频帧率，0 表示用元数据")
    p.add_argument("--rotate", type=int, default=0, choices=(0, 90, 180, 270),
                   help="按角度旋转画面后再套用 ROI")
    p.add_argument("--start-s", type=float, default=0.0, help="分析起始时间（秒）")
    p.add_argument("--end-s", type=float, default=0.0, help="分析结束时间（秒），0 表示到结尾")
    p.add_argument("--bright-threshold", type=int, default=200,
                   help="屏幕亮像素阈值（最大通道 0-255）")
    p.add_argument("--low-pct", type=float, default=10.0, help="低电平分位数")
    p.add_argument("--high-pct", type=float, default=99.0, help="高电平分位数")
    p.add_argument("--lo-frac", type=float, default=0.35, help="低阈值 = 低电平 + span*该比例")
    p.add_argument("--hi-frac", type=float, default=0.65, help="高阈值 = 低电平 + span*该比例")
    p.add_argument("--min-off-frames", type=int, default=2, help="上升沿前至少连续低电平帧数")
    p.add_argument("--max-delay-ms", type=float, default=600.0, help="最大可测延迟")
    p.add_argument("--match-tol-ms", type=float, default=0.0,
                   help="配对容差，0 表示 1.5 帧")
    p.add_argument("--preview", help="保存带 ROI 框的首帧图片")
    p.add_argument("--csv", help="保存逐次延迟明细 CSV")
    return p


if __name__ == "__main__":
    sys.exit(analyze(build_parser().parse_args()))
