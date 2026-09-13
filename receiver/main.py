"""
main.py - 接收端入口

固定监听 8080(USB摄像头) 和 8081(DVS事件相机) 两路视频流。

用法:
  # 默认：仅显示两路画面
  python main.py

  # 仅保存图片到 ./output 下的 usb_camera/ 和 dvs_camera/ 子目录
  python main.py --save ./output

  # 同时显示和保存
  python main.py --display --save ./output

  # 指定硬件解码
  python main.py --hwaccel vaapi
"""

import argparse
import logging
import os
import signal
import time
from datetime import datetime

import numpy as np

from stream_server import StreamServer

logger = logging.getLogger("receiver")

# 固定端口映射：端口 → 通道名称（用于窗口标题和保存目录）
PORT_MAP = {
    8080: "usb_camera",
    8081: "dvs_camera",
}


def setup_logging(level: str = "INFO"):
    fmt = "%(asctime)s [%(levelname)s] %(name)s: %(message)s"
    logging.basicConfig(
        level=getattr(logging, level.upper(), logging.INFO),
        format=fmt,
        datefmt="%H:%M:%S",
    )


def draw_stats(image: np.ndarray, stats_text: str) -> np.ndarray:
    """在画面左上角叠加统计信息"""
    try:
        import cv2
        y = 0
        for line in stats_text.split('\n'):
            cv2.putText(image, line, (10, 25 + y * 25),
                        cv2.FONT_HERSHEY_SIMPLEX, 0.6, (0, 255, 0), 2)
            y += 1
    except ImportError:
        pass
    return image


def save_frame(image: np.ndarray, save_dir: str):
    """保存帧为 PNG 图片，文件名格式: YYYYMMDD_HHMMSS_mmm.png"""
    import cv2
    ts = datetime.now().strftime("%Y%m%d_%H%M%S_%f")[:-3]
    filename = os.path.join(save_dir, f"{ts}.png")
    cv2.imwrite(filename, image)


def display_loop(servers: list[StreamServer], ports: list[int],
                 show_display: bool, save_dir: str, save_fps: int = 25):
    """
    主循环：显示和/或保存两路视频流。

    每个端口对应一个 StreamServer，窗口/目录命名使用 PORT_MAP 中的通道名。
    保存帧率通过 save_fps 控制，默认 25fps。
    """
    import cv2

    open_windows: set[str] = set()
    last_stats_time = time.time()

    # 延迟基准：{(port, sid): (first_pts, first_monotonic_us)}
    latency_baselines: dict[tuple[int, int], tuple[int, float]] = {}

    # 保存节流：{channel_name: last_save_monotonic_time}
    save_interval = 1.0 / save_fps if save_fps > 0 else 0
    last_save_times: dict[str, float] = {}

    any_running = lambda: any(s.running for s in servers)

    while any_running():
        # 收集所有服务器的活跃会话
        all_sessions: list[tuple[int, int, object]] = []  # (port, sid, session)

        for port, server in zip(ports, servers):
            server.cleanup_stale()
            sessions = server.get_active_sessions()
            for sid, session in sessions.items():
                all_sessions.append((port, sid, session))

        # 关闭不再活跃的窗口
        if show_display:
            active_keys = {(p, s) for p, s, _ in all_sessions}
            stale_windows = set()
            for w in open_windows:
                # 窗口名格式: <channel_name>_ch<sid>
                parts = w.rsplit('_ch', 1)
                if len(parts) == 2:
                    # 查找对应端口
                    ch_name = parts[0]
                    found_port = None
                    for pp, nn in PORT_MAP.items():
                        if nn == ch_name:
                            found_port = pp
                            break
                    if found_port is not None:
                        sid = int(parts[1])
                        if (found_port, sid) not in active_keys:
                            stale_windows.add(w)
            for w in stale_windows:
                cv2.destroyWindow(w)
                open_windows.discard(w)

        now_mono_us = time.monotonic() * 1_000_000

        for port, sid, session in all_sessions:
            ch_name = PORT_MAP.get(port, f"port{port}")
            window_name = f"{ch_name}_ch{sid}"
            frame = session.frame_store.consume_new()

            if frame is not None:
                img = frame.image

                # 延迟计算
                key = (port, sid)
                latency_ms = 0.0
                if key not in latency_baselines:
                    latency_baselines[key] = (frame.pts, now_mono_us)
                else:
                    first_pts, first_mono = latency_baselines[key]
                    sender_elapsed = frame.pts - first_pts
                    local_elapsed = now_mono_us - first_mono
                    latency_ms = (local_elapsed - sender_elapsed) / 1000.0

                # 保存图片（按 save_fps 节流）
                if save_dir and save_interval > 0:
                    now_mono = time.monotonic()
                    last_save = last_save_times.get(ch_name, 0.0)
                    if now_mono - last_save >= save_interval:
                        ch_save_dir = os.path.join(save_dir, ch_name)
                        save_frame(img, ch_save_dir)
                        last_save_times[ch_name] = now_mono

                # 显示画面
                if show_display:
                    stats = (
                        f"{ch_name}  (port {port})",
                        f"{session.addr[0]}:{session.addr[1]}",
                        f"Decode FPS: {session.decode_fps:.1f}",
                        f"Latency: {latency_ms:.0f} ms",
                        f"Packets: {session.recv_count}  Dropped: {session.packet_queue.dropped_count}",
                        f"Queue: {session.packet_queue.qsize()}",
                    )
                    img_with_stats = draw_stats(img.copy(), '\n'.join(stats))
                    cv2.imshow(window_name, img_with_stats)
                    open_windows.add(window_name)

        if show_display:
            key = cv2.waitKey(1) & 0xFF
            if key == ord('q') or key == 27:
                break

        # 无显示模式：每秒打印一次统计
        if not show_display:
            now = time.time()
            if now - last_stats_time >= 1.0:
                last_stats_time = now
                for port, sid, session in all_sessions:
                    ch_name = PORT_MAP.get(port, f"port{port}")
                    frame = session.frame_store.get_latest()
                    lat = 0.0
                    k = (port, sid)
                    if frame and k in latency_baselines:
                        first_pts, first_mono = latency_baselines[k]
                        sender_elapsed = frame.pts - first_pts
                        local_elapsed = now_mono_us - first_mono
                        lat = (local_elapsed - sender_elapsed) / 1000.0
                    logger.info(
                        f"[{ch_name}] :{port} #{sid} {session.addr[0]}:{session.addr[1]} | "
                        f"fps={session.decode_fps:.1f} | "
                        f"lat={lat:.0f}ms | "
                        f"pkts={session.recv_count} | "
                        f"dropped={session.packet_queue.dropped_count} | "
                        f"q={session.packet_queue.qsize()}"
                    )

        time.sleep(0.001)

    if show_display:
        cv2.destroyAllWindows()


def main():
    parser = argparse.ArgumentParser(
        description="RK video_pipeline 接收端 - 双路 H.264 实时流接收（USB:8080 + DVS:8081）"
    )
    parser.add_argument('--host', default='0.0.0.0',
                        help='监听地址 (默认: 0.0.0.0)')
    parser.add_argument('--transport', choices=['tcp', 'udp'], default='udp',
                        help='传输协议: tcp / udp (默认: udp)')
    parser.add_argument('--display', action='store_true', default=False,
                        help='显示视频流画面')
    parser.add_argument('--save', default=None, metavar='DIR',
                        help='保存图片到 DIR/usb_camera/ 和 DIR/dvs_camera/ 目录')
    parser.add_argument('--save-fps', type=int, default=25,
                        help='保存图片的帧率 (默认: 25)')
    parser.add_argument('--hwaccel', default=None,
                        help='硬件解码: vaapi / cuda / qsv / none (默认: 软件)')
    parser.add_argument('--max-queue', type=int, default=30,
                        help='码流包队列上限 (默认: 30)')
    parser.add_argument('--log-level', default='INFO',
                        help='日志级别: DEBUG / INFO / WARNING / ERROR')

    args = parser.parse_args()
    setup_logging(args.log_level)

    # 确定运行模式
    show_display = args.display
    save_dir = args.save

    # 默认：既不指定 --display 也不指定 --save 时，仅显示
    if not show_display and not save_dir:
        show_display = True

    # 创建保存目录
    if save_dir:
        os.makedirs(save_dir, exist_ok=True)
        for ch_name in PORT_MAP.values():
            ch_dir = os.path.join(save_dir, ch_name)
            os.makedirs(ch_dir, exist_ok=True)

    ports = list(PORT_MAP.keys())  # [8080, 8081]
    mode_parts = []
    if show_display:
        mode_parts.append("display")
    if save_dir:
        mode_parts.append(f"save→{save_dir}")
    logger.info(f"Mode: {' + '.join(mode_parts)} | Transport: {args.transport.upper()}")
    logger.info(f"Listening: {', '.join(f'{p}({PORT_MAP[p]})' for p in ports)} "
                f"(host={args.host}, transport={args.transport})")

    # 为每个端口创建独立的 StreamServer
    servers: list[StreamServer] = []
    for port in ports:
        server = StreamServer(
            host=args.host,
            port=port,
            hwaccel=args.hwaccel,
            max_queue=args.max_queue,
            transport=args.transport,
        )
        servers.append(server)

    # 信号处理：关闭 socket 以解除 UDP recvfrom 阻塞
    def signal_handler(sig, frame):
        logger.info("Shutting down...")
        for s in servers:
            s.running = False
            # 关闭底层 socket 以解除阻塞的 recvfrom
            try:
                if s._server_socket:
                    s._server_socket.close()
            except Exception:
                pass

    signal.signal(signal.SIGINT, signal_handler)
    signal.signal(signal.SIGTERM, signal_handler)

    # 启动所有服务器
    for s in servers:
        s.start()

    try:
        display_loop(servers, ports, show_display, save_dir, args.save_fps)
    except KeyboardInterrupt:
        pass
    finally:
        for s in servers:
            s.stop()
        logger.info("Receiver exited")


if __name__ == '__main__':
    main()
