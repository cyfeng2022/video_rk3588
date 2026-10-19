#!/usr/bin/env python3
"""
test_remote_command.py - video_pipeline 远程指令(remote_command)功能测试

测试用例(除最后一条外均安全,不会触发设备重启):
  1. 错误 device_id     → 应无 ACK(设备应静默丢弃,不重启)
  2. 广播其他设备       → 应无 ACK
  3. 未知命令           → 应无 ACK
  4. 格式错误(无冒号)   → 应无 ACK
  5. 错误 token         → 应无 ACK(仅当设备配置了 token 时有效)
  6. 正确 reboot 指令   → 应收 "OK reboot:<id>",设备约 1s 后重启,
                          随后监测设备下线再上线,验证完整重启流程
                          (默认跳过,需 --do-reboot 显式开启)

判定原理: 设备端只有真正接受 reboot 才回 ACK,因此"无 ACK"等价于"未触发重启"。

存活检测(用于真实重启用例):
  默认心跳模式(适用于禁 ping / 跨网段环境):
    监听设备心跳端口收心跳包判定在线状态,无需 ICMP。
    注意: 脚本必须运行在心跳接收端(即 config.json 中 server_ip 所指服务器)。
  --use-ping 可选 ping 模式(仅设备与测试机同网段且 ICMP 未禁用时)。

跨网段说明: UDP 广播不跨网段,reboot:ALL 不可用;多设备请逐台单播。

用法:
  python3 test_remote_command.py <设备IP>                    # 安全用例(不重启)
  python3 test_remote_command.py 192.168.1.10 --do-reboot    # 含真实重启(心跳模式)
  python3 test_remote_command.py 192.168.1.10 --do-reboot --use-ping
"""

import argparse
import socket
import subprocess
import sys
import threading
import time

ACK_TIMEOUT_S = 1.5        # 等待 ACK 的超时(错误指令不应有回包)
REBOOT_GRACE_S = 10        # reboot 指令发出后的宽限(设备延迟1s执行+在途心跳)
OFFLINE_FACTOR = 1.6       # 下线判定: 超过 间隔×此系数 无心跳 → 判定已下线
ONLINE_TIMEOUT_S = 240     # 等待设备重启回来的最长时长


class HeartbeatMonitor:
    """监听设备心跳端口,以心跳包作为设备存活信号(禁 ping 环境的 ICMP 替代)"""

    def __init__(self, port, device_id):
        self.device_id = device_id.encode()
        self.last_seen = 0.0          # 最近一次收到匹配心跳的时刻(0=从未收到)
        self._running = True
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            self._sock.bind(("0.0.0.0", port))
        except OSError as e:
            print(f"错误: 无法监听心跳端口 {port}: {e}\n"
                  f"提示: 脚本需运行在心跳接收端(config.json 中 server_ip 所指服务器)")
            sys.exit(2)
        self._sock.settimeout(0.5)
        self._thread = threading.Thread(target=self._recv_loop, daemon=True)
        self._thread.start()

    def _recv_loop(self):
        while self._running:
            try:
                data, _ = self._sock.recvfrom(256)
            except socket.timeout:
                continue
            except OSError:
                break
            if data == self.device_id:
                self.last_seen = time.time()

    def wait_alive(self, timeout):
        """等待收到首个心跳(确认设备在线)"""
        deadline = time.time() + timeout
        while time.time() < deadline:
            if self.last_seen > 0:
                return True
            time.sleep(0.5)
        return False

    def wait_offline(self, t_reboot, interval):
        """下线判定: reboot 宽限期后,最后一次心跳停留在 t_reboot 之前且已超过 1.6×间隔"""
        timeout = interval * (OFFLINE_FACTOR + 1.5) + REBOOT_GRACE_S
        deadline = time.time() + timeout
        while time.time() < deadline:
            now = time.time()
            # 收到晚于 reboot 时刻+宽限的心跳 → 设备还活着(进程未退出)
            if self.last_seen > t_reboot + REBOOT_GRACE_S:
                time.sleep(1)
                continue
            # 距 reboot 已足够久且无新心跳 → 进程已退出
            if now - t_reboot > interval * OFFLINE_FACTOR + REBOOT_GRACE_S:
                return True
            time.sleep(1)
        return False

    def wait_online(self, t_reboot, timeout):
        """上线判定: 收到时间戳晚于 reboot 时刻的新心跳"""
        deadline = time.time() + timeout
        while time.time() < deadline:
            if self.last_seen > t_reboot:
                return time.time() - t_reboot
            time.sleep(0.5)
        return 0.0

    def close(self):
        self._running = False
        self._sock.close()


def ping_alive(host):
    return subprocess.run(
        ["ping", "-c", "1", "-W", "1", host],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0


def main():
    ap = argparse.ArgumentParser(description="video_pipeline 远程指令功能测试")
    ap.add_argument("host", help="设备 IP 地址")
    ap.add_argument("--port", type=int, default=9091, help="remote_command 端口(默认 9091)")
    ap.add_argument("--device-id", default="SN0001", help="被测设备的 device_id(默认 SN0001)")
    ap.add_argument("--token", default="", help="设备配置的 token(默认空)")
    ap.add_argument("--do-reboot", action="store_true", help="执行真实重启测试(默认跳过)")
    ap.add_argument("--heartbeat-port", type=int, default=5000,
                    help="设备心跳端口(默认 5000,对应 config.json heartbeat.port)")
    ap.add_argument("--heartbeat-interval", type=int, default=60,
                    help="设备心跳间隔秒数(默认 60,对应 heartbeat.interval_seconds)")
    ap.add_argument("--use-ping", action="store_true",
                    help="用 ping 检测存活(仅同网段且 ICMP 未禁用时)")
    args = ap.parse_args()

    target = (args.host, args.port)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(ACK_TIMEOUT_S)

    results = []  # (用例名, 是否通过, 备注)

    def run_case(name, msg, expect_ack):
        ack = None
        try:
            sock.sendto(msg.encode(), target)
            data, _ = sock.recvfrom(256)
            ack = data.decode(errors="replace")
        except socket.timeout:
            pass
        if expect_ack:
            ok = ack is not None
            note = f"ACK={ack!r}" if ok else "未收到 ACK"
        else:
            ok = ack is None
            note = "无 ACK(正确忽略)" if ok else f"异常: 收到 ACK={ack!r}"
        results.append((name, ok, note))
        print(f"[{'PASS' if ok else 'FAIL'}] {name}: {note}")

    print(f"=== 目标设备 {args.host}:{args.port}, device_id={args.device_id} ===\n")

    # --- 前置检查: status 探测确认指令口在线(应用层 ping,预期有 ACK) ---
    status_msg = f"status:{args.device_id}" + (f":{args.token}" if args.token else "")
    run_case("status 探测(指令口在线)", status_msg, expect_ack=True)

    # --- 安全用例: 以下指令均不应触发重启(预期无 ACK) ---
    run_case("错误 device_id", "reboot:SN9999", expect_ack=False)
    run_case("其他设备", "reboot:SN0002", expect_ack=False)
    run_case("未知命令", f"shutdown:{args.device_id}", expect_ack=False)
    run_case("格式错误(无冒号)", "reboot", expect_ack=False)
    if args.token:
        run_case("错误 token", f"reboot:{args.device_id}:wrong_token", expect_ack=False)

    # --- 真实重启用例(需 --do-reboot 显式开启) ---
    monitor = None
    if args.do_reboot:
        print()
        if not args.use_ping:
            # 心跳模式: 先确认设备心跳正常(脚本须跑在心跳接收端)
            monitor = HeartbeatMonitor(args.heartbeat_port, args.device_id)
            print(f"等待首个心跳(端口 {args.heartbeat_port}, 间隔 {args.heartbeat_interval}s)...")
            if not monitor.wait_alive(args.heartbeat_interval * 1.5 + 10):
                results.append(("心跳在线确认", False, "超时未收到心跳"))
                print("[FAIL] 心跳在线确认: 超时未收到心跳, "
                      "请确认脚本运行在心跳接收端服务器上")
                monitor.close()
                monitor = None
            else:
                results.append(("心跳在线确认", True, ""))
                print("[PASS] 心跳在线确认")

        if monitor is not None or args.use_ping:
            msg = f"reboot:{args.device_id}" + (f":{args.token}" if args.token else "")
            expected_ack = f"OK reboot:{args.device_id}"
            ack = None
            try:
                sock.sendto(msg.encode(), target)
                data, _ = sock.recvfrom(256)
                ack = data.decode(errors="replace")
            except socket.timeout:
                pass
            if ack != expected_ack:
                results.append(("reboot 指令 ACK", False, f"期望 {expected_ack!r}, 实际 {ack!r}"))
                print(f"[FAIL] reboot 指令 ACK: 期望 {expected_ack!r}, 实际 {ack!r}")
            else:
                results.append(("reboot 指令 ACK", True, f"ACK={ack!r}"))
                print(f"[PASS] reboot 指令 ACK: {ack!r}")
                t_reboot = time.time()

                # 下线判定
                if args.use_ping:
                    print("  等待设备下线(ping)...")
                    time.sleep(REBOOT_GRACE_S)
                    miss, off, dl = 0, False, time.time() + 90
                    while time.time() < dl:
                        if ping_alive(args.host):
                            miss = 0
                        else:
                            miss += 1
                            if miss >= 3:
                                off = True
                                break
                        time.sleep(1)
                else:
                    print(f"  等待设备下线(心跳静默 > {int(args.heartbeat_interval * OFFLINE_FACTOR)}s)...")
                    off = monitor.wait_offline(t_reboot, args.heartbeat_interval)
                results.append(("设备下线", off, "" if off else "超时未下线"))
                print(f"  [{'PASS' if off else 'FAIL'}] 设备下线")

                # 上线判定
                on = False
                if off:
                    if args.use_ping:
                        print(f"  等待设备上线(最长 {ONLINE_TIMEOUT_S}s)...")
                        dl = time.time() + ONLINE_TIMEOUT_S
                        while time.time() < dl:
                            if ping_alive(args.host):
                                on = True
                                break
                            time.sleep(2)
                        if on:
                            print(f"  设备已上线(耗时 {int(time.time() - t_reboot)}s)")
                    else:
                        print("  等待设备上线(心跳恢复)...")
                        elapsed = monitor.wait_online(t_reboot, ONLINE_TIMEOUT_S)
                        on = elapsed > 0
                        if on:
                            print(f"  设备已上线(重启全程 {int(elapsed)}s)")
                results.append(("设备重启上线", on, "" if on else "超时未上线"))
                print(f"  [{'PASS' if on else 'FAIL'}] 设备重启上线")

        if monitor:
            monitor.close()
    else:
        print("\n(跳过真实重启测试, 加 --do-reboot 开启)")

    # --- 汇总 ---
    passed = sum(1 for _, ok, _ in results if ok)
    print(f"\n=== 结果: {passed}/{len(results)} 通过 ===")
    for name, ok, note in results:
        line = f"  {'PASS' if ok else 'FAIL'}  {name}"
        if note and not ok:
            line += f"  ({note})"
        print(line)

    sock.close()
    sys.exit(0 if passed == len(results) else 1)


if __name__ == "__main__":
    main()
