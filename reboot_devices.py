#!/usr/bin/env python3
"""
reboot_devices.py - video_pipeline 设备批量重启/状态探测脚本(逐台单播)

适用于跨网段/禁 ping 环境: 逐台单播 UDP 指令,通过 ACK 确认送达,
不依赖 ICMP,不使用广播(广播不跨网段)。

设备列表文件格式(每行一台, # 开头为注释):
    # IP          device_id
    192.168.1.11  SN0001
    192.168.1.12  SN0002

用法:
  python3 reboot_devices.py devices.txt --status            # 仅探测各设备在线状态
  python3 reboot_devices.py devices.txt                     # 批量重启(需 -y 确认)
  python3 reboot_devices.py devices.txt -y --token secret   # 免确认批量重启

流程: 全部指令先发出 → 统一收集 ACK → 未确认设备自动重试一轮 → 输出汇总报告。
设备收到 reboot 后约 1s 执行系统重启,重启期间推流与心跳中断属正常现象。
"""

import argparse
import socket
import sys
import time

COLLECT_TIMEOUT_S = 3.0    # 每轮收集 ACK 的时长
RETRY_COUNT = 1            # 未确认设备的重试轮数


def load_devices(path):
    """解析设备列表文件,返回 [(ip, device_id), ...]"""
    devices = []
    with open(path) as f:
        for lineno, line in enumerate(f, 1):
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            parts = line.split()
            if len(parts) != 2:
                print(f"警告: 第 {lineno} 行格式错误(应为 'IP device_id'),已跳过: {line}")
                continue
            devices.append((parts[0], parts[1]))
    return devices


def broadcast_and_collect(sock, devices, port, cmd, token):
    """向所有设备逐台单播指令,收集 ACK。
    返回 (已确认列表, 未确认列表),元素为 (ip, device_id)。"""
    for ip, dev in devices:
        msg = f"{cmd}:{dev}" + (f":{token}" if token else "")
        sock.sendto(msg.encode(), (ip, port))

    confirmed, pending = [], dict(devices)  # ip -> device_id
    deadline = time.time() + COLLECT_TIMEOUT_S
    while pending and time.time() < deadline:
        try:
            data, (from_ip, _) = sock.recvfrom(256)
        except socket.timeout:
            continue
        text = data.decode(errors="replace")
        if from_ip in pending and text == f"OK {cmd}:{pending[from_ip]}":
            confirmed.append((from_ip, pending.pop(from_ip)))
    return confirmed, list(pending.items())


def main():
    ap = argparse.ArgumentParser(description="video_pipeline 设备批量重启/状态探测")
    ap.add_argument("devices", help="设备列表文件(每行: IP device_id)")
    ap.add_argument("--port", type=int, default=9091, help="remote_command 端口(默认 9091)")
    ap.add_argument("--token", default="", help="设备配置的 token(默认空)")
    ap.add_argument("--status", action="store_true",
                    help="仅探测在线状态(status 指令),不重启")
    ap.add_argument("-y", "--yes", action="store_true", help="跳过重启确认提示")
    args = ap.parse_args()

    cmd = "status" if args.status else "reboot"
    try:
        devices = load_devices(args.devices)
    except OSError as e:
        print(f"错误: 无法读取设备列表: {e}")
        sys.exit(2)
    if not devices:
        print("错误: 设备列表为空")
        sys.exit(2)

    print(f"=== {len(devices)} 台设备, 指令={cmd}, 端口={args.port} ===")
    if not args.status and not args.yes:
        ans = input(f"确认重启以上 {len(devices)} 台设备? [y/N] ")
        if ans.strip().lower() != "y":
            print("已取消")
            sys.exit(0)

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(0.2)

    # 发送 + 收集 ACK,未确认设备自动重试
    pending = devices
    confirmed = []
    for round_no in range(RETRY_COUNT + 1):
        if round_no > 0:
            print(f"\n重试第 {round_no} 轮({len(pending)} 台未确认)...")
        ok, pending = broadcast_and_collect(sock, pending, args.port, cmd, args.token)
        confirmed.extend(ok)
        for ip, dev in ok:
            print(f"  [OK]     {ip:16s} {dev}")
        if not pending:
            break

    # 汇总
    print(f"\n=== 结果: {len(confirmed)}/{len(devices)} 台已确认 ===")
    if pending:
        print("以下设备未确认(可能离线/指令未送达/ACK 丢失),请人工检查:")
        for ip, dev in pending:
            print(f"  [NO-ACK] {ip:16s} {dev}")
    if not args.status and confirmed:
        print("\n已确认设备约 1s 后开始重启,推流与心跳将短暂中断。")
        print("可通过 --status 稍后探测各设备是否恢复在线:")
        print(f"  python3 {sys.argv[0]} {args.devices} --status"
              + (f" --token {args.token}" if args.token else ""))

    sock.close()
    sys.exit(0 if not pending else 1)


if __name__ == "__main__":
    main()
