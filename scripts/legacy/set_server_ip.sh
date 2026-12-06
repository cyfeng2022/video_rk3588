#!/usr/bin/env bash
# =====================================================================
# set_server_ip.sh - 一键修改推流目标（1~3 个 IP）并重启 video_pipeline
#
# 用法：
#   sudo ./scripts/set_server_ip.sh 10.88.103.162                       # 1 路
#   sudo ./scripts/set_server_ip.sh 10.88.103.162 10.88.103.144         # 2 路
#   sudo ./scripts/set_server_ip.sh 10.88.103.162 10.88.103.144 10.88.14.119   # 3 路
#   sudo ./scripts/set_server_ip.sh -2 10.88.103.201 10.88.103.200      # 旧写法：ip2 + ip
#   sudo ./scripts/set_server_ip.sh --single 10.88.103.200              # 恢复单路
#   sudo ./scripts/set_server_ip.sh -c /opt/video_pipeline/config.json 10.88.103.200
#   ./scripts/set_server_ip.sh --dry-run 10.88.103.200                  # 只打印将改哪里
#   sudo ./scripts/set_server_ip.sh -n 10.88.103.200                    # 只改配置不重启
#
# 行为：
#   1. 未指定 -c 时，自动从 systemd unit 解析实际生效的 config.json
#      （读取 WorkingDirectory 与 ExecStart 里的 -c 参数），避免改错副本；
#      解析不到再退回仓库内 build/config.json。
#   2. 同时写入三个字段，保证新旧二进制都能正确工作：
#        network.servers   新字段，1~N 个目标（程序优先读取）
#        network.server_ip  始终等于 servers[0]
#        network.server_ip2 等于 servers[1]（不足 2 个则为空串）
#      心跳会自动跟随 servers 列表，发往所有目标。
#   3. 修改前自动备份为 config.json.bak.<时间戳>，只保留最近 5 份。
#   4. 用 python3 校验 JSON 合法性，写失败/校验失败自动回滚。
#   5. 停止服务 → 改配置 → 启动服务，并等待其进入 active。
# =====================================================================
set -euo pipefail

ORIG_ARGS=("$@")
SERVICE="video_pipeline.service"
CONFIG=""
NO_RESTART=0
DRY_RUN=0
TARGET_IP2=""
SET_IP2=0
POSITIONAL=()

usage() {
    cat <<'EOF'
set_server_ip.sh - 一键修改推流目标（1~3 个 IP）并重启 video_pipeline

用法：
  sudo ./scripts/set_server_ip.sh <ip1> [ip2] [ip3]
  sudo ./scripts/set_server_ip.sh -2 <ip2> <ip1>      # 旧写法
  sudo ./scripts/set_server_ip.sh --single <ip1>      # 恢复单路
  sudo ./scripts/set_server_ip.sh [-c <config.json>] [-s <service>] [-n] [--dry-run] ...

选项：
  -c, --config <path>   指定配置文件（默认从 systemd unit 推断）
  -s, --service <name>  服务名（默认 video_pipeline.service）
  -2, --secondary <ip>  追加第二目标（等价于把 ip 放在第 2 个位置）
      --single          只保留一个目标（清空 server_ip2 / servers 多余项）
  -n, --no-restart      只改配置，不重启服务
  -d, --dry-run         只打印将修改什么，不写文件
  -h, --help            显示本帮助
EOF
}

die() { echo "ERROR: $*" >&2; exit 1; }
info() { echo "[set_server_ip] $*"; }

validate_ip() {
    local ip="$1" what="$2" octet
    if ! [[ "$ip" =~ ^([0-9]{1,3})\.([0-9]{1,3})\.([0-9]{1,3})\.([0-9]{1,3})$ ]]; then
        die "$what 不是合法的 IPv4：$ip"
    fi
    for octet in "${BASH_REMATCH[@]:1}"; do
        (( 10#$octet <= 255 )) || die "$what 的 IPv4 段超出 255：$ip"
    done
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        -c|--config)      [[ $# -ge 2 ]] || die "$1 需要一个路径"; CONFIG="$2"; shift 2 ;;
        -s|--service)     [[ $# -ge 2 ]] || die "$1 需要一个服务名"; SERVICE="$2"; shift 2 ;;
        -2|--secondary)   [[ $# -ge 2 ]] || die "$1 需要一个 IP"; TARGET_IP2="$2"; SET_IP2=1; shift 2 ;;
        --single)         TARGET_IP2=""; SET_IP2=1; shift ;;
        -n|--no-restart)  NO_RESTART=1; shift ;;
        -d|--dry-run)     DRY_RUN=1; shift ;;
        -h|--help)        usage; exit 0 ;;
        -*)               die "未知参数：$1（-h 查看用法）" ;;
        *)                POSITIONAL+=("$1"); shift ;;
    esac
done

[[ ${#POSITIONAL[@]} -ge 1 ]] || { usage; exit 1; }
[[ ${#POSITIONAL[@]} -le 3 ]] || die "最多支持 3 个 IP（当前 ${#POSITIONAL[@]} 个）"

# ---- 组装目标列表（保序去重）----
IPS=()
add_ip() {
    local ip="$1" x
    for x in "${IPS[@]:-}"; do
        [[ "$x" == "$ip" ]] && return 0
    done
    IPS+=("$ip")
}
for ip in "${POSITIONAL[@]}"; do
    validate_ip "$ip" "推流目标"
    add_ip "$ip"
done
if [[ $SET_IP2 -eq 1 && -n "$TARGET_IP2" ]]; then
    validate_ip "$TARGET_IP2" "server_ip2"
    add_ip "$TARGET_IP2"
fi
if [[ $SET_IP2 -eq 1 && -z "$TARGET_IP2" && ${#IPS[@]} -gt 1 ]]; then
    die "--single 只能指定一个 IP（当前 ${#IPS[@]} 个）"
fi
[[ ${#IPS[@]} -le 3 ]] || die "去重后仍有 ${#IPS[@]} 个 IP，最多支持 3 个"

IPS_CSV="$(IFS=,; echo "${IPS[*]}")"

# ---- 解析实际生效的配置文件 ----
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

service_exists() {
    command -v systemctl >/dev/null 2>&1 && systemctl cat "$SERVICE" >/dev/null 2>&1
}

resolve_config() {
    local wd exec_start arg
    if service_exists; then
        wd="$(systemctl cat "$SERVICE" | awk -F= '/^WorkingDirectory=/{print $2; exit}')"
        exec_start="$(systemctl cat "$SERVICE" | awk -F= '/^ExecStart=/{sub(/^ExecStart=/, ""); print; exit}')"
        arg="$(printf '%s\n' "$exec_start" | awk '{for (i = 1; i <= NF; i++) if ($i == "-c") {print $(i + 1); exit}}')"
        if [[ -n "$arg" ]]; then
            [[ "$arg" = /* ]] || arg="${wd:-.}/$arg"
            printf '%s\n' "$arg"
            return
        fi
        if [[ -n "$wd" && -f "$wd/config.json" ]]; then
            printf '%s\n' "$wd/config.json"
            return
        fi
    fi
    # 本脚本位于 scripts/legacy/，仓库根目录在上两级
    printf '%s\n' "${SCRIPT_DIR}/../../build/config.json"
}

if [[ -z "$CONFIG" ]]; then
    CONFIG="$(resolve_config)"
fi
CONFIG="$(readlink -f "$CONFIG" 2>/dev/null || printf '%s' "$CONFIG")"
[[ -f "$CONFIG" ]] || die "配置文件不存在：$CONFIG"

command -v python3 >/dev/null 2>&1 || die "需要 python3（用于安全改写并校验 JSON，本机未找到）"

read_net() {
    python3 - "$CONFIG" "$1" <<'PY'
import json, sys
cfg = json.load(open(sys.argv[1], encoding="utf-8"))
net = cfg.get("network", {})
servers = net.get("servers") or [s for s in (net.get("server_ip", ""), net.get("server_ip2", "")) if s]
print(",".join(servers))
PY
}

OLD_CSV="$(read_net servers)" || die "读取 $CONFIG 的 network 失败"
OLD_IPS=()
if [[ -n "$OLD_CSV" ]]; then
    IFS=',' read -r -a OLD_IPS <<< "$OLD_CSV"
fi

RUNNING=0
if service_exists && systemctl is-active --quiet "$SERVICE"; then
    RUNNING=1
fi

info "服务       : $SERVICE$([[ $RUNNING -eq 1 ]] && echo ' (running)' || echo ' (inactive)')"
info "配置文件   : $CONFIG"
info "当前目标   : ${OLD_CSV:-<空>}"
info "修改为     : ${IPS_CSV}   （${#IPS[@]} 个目标）"

if [[ "$OLD_CSV" == "$IPS_CSV" ]]; then
    info "配置未变化，无需修改"
    exit 0
fi

if [[ $DRY_RUN -eq 1 ]]; then
    info "dry-run：不写文件、不改服务"
    exit 0
fi

# ---- 需要操作服务时确保有 root 权限 ----
if [[ $NO_RESTART -eq 0 && $EUID -ne 0 ]]; then
    if command -v sudo >/dev/null 2>&1; then
        info "需要 root 权限操作服务，改用 sudo 重新执行"
        exec sudo -- "$0" "${ORIG_ARGS[@]}"
    else
        die "停止/启动服务需要 root，请用 root 运行或加 -n 只改文件"
    fi
fi

# ---- 停服务 ----
if [[ $NO_RESTART -eq 0 && $RUNNING -eq 1 ]]; then
    info "停止服务 ..."
    systemctl stop "$SERVICE"
    # 等待进程真正退出，避免旧的 GStreamer 端口仍被占用
    for _ in $(seq 1 20); do
        systemctl is-active --quiet "$SERVICE" || break
        sleep 0.5
    done
fi

# ---- 备份 ----
BACKUP="${CONFIG}.bak.$(date +%Y%m%d%H%M%S)"
cp -p "$CONFIG" "$BACKUP"
info "已备份到 $BACKUP"
# 只保留最近 5 份备份
ls -1t "${CONFIG}".bak.* 2>/dev/null | tail -n +6 | while IFS= read -r f; do rm -f "$f"; done || true

# ---- 原子替换 servers / server_ip / server_ip2（保留原文件排版）----
python3 - "$CONFIG" "$IPS_CSV" <<'PY'
import json, os, re, sys, tempfile

path, csv = sys.argv[1], sys.argv[2]
ips = [s for s in csv.split(",") if s]
with open(path, "r", encoding="utf-8") as f:
    src = f.read()

json.loads(src)                            # 先确认原文件合法

def one_match(pattern, label, text):
    ms = list(re.finditer(pattern, text))
    if len(ms) > 1:
        sys.exit(f"文件中出现 {len(ms)} 处 {label}，无法确定改哪一处，请手动修改")
    return ms[0] if ms else None

def insert_line_after(text, key, payload):
    mp = re.search(r'"%s"\s*:' % key, text)
    if not mp:
        return None
    line_start = text.rfind("\n", 0, mp.start()) + 1
    indent = re.match(r"[ \t]*", text[line_start:]).group(0)
    line_end = text.find("\n", mp.end())
    if line_end == -1:
        return text.rstrip() + "\n" + indent + payload + "\n"
    head = text[:line_end].rstrip()
    if not head.endswith(","):
        head += ","
    return head + "\n" + indent + payload + text[line_end:]

new_src = src

# 1) server_ip = ips[0]
m = one_match(r'("server_ip"\s*:\s*")([^"]*)(")', "server_ip", new_src)
if m is None:
    sys.exit("config.json 中不存在 network.server_ip")
new_src = new_src[:m.start(2)] + ips[0] + new_src[m.end(2):]

# 2) server_ip2 = ips[1]（不足则空串）
ip2 = ips[1] if len(ips) > 1 else ""
m2 = one_match(r'("server_ip2"\s*:\s*")([^"]*)(")', "server_ip2", new_src)
if m2 is not None:
    new_src = new_src[:m2.start(2)] + ip2 + new_src[m2.end(2):]
elif ip2:
    out = insert_line_after(new_src, "server_ip", '"server_ip2": "%s",' % ip2)
    if out is None:
        sys.exit("插入 server_ip2 失败")
    new_src = out

# 3) servers = 完整列表（存在则原位替换，不存在则插到 server_ip2 之后）
arr = json.dumps(ips, ensure_ascii=False)
m3 = one_match(r'"servers"\s*:\s*\[[^\]]*\]', "servers", new_src)
if m3 is not None:
    new_src = new_src[:m3.start()] + '"servers": ' + arr + new_src[m3.end():]
else:
    key = "server_ip2" if re.search(r'"server_ip2"\s*:', new_src) else "server_ip"
    out = insert_line_after(new_src, key, '"servers": %s,' % arr)
    if out is None:
        sys.exit("插入 servers 失败")
    new_src = out

json.loads(new_src)                        # 再确认结果合法

st = os.stat(path)
fd, tmp = tempfile.mkstemp(dir=os.path.dirname(os.path.abspath(path)), prefix=".config.", suffix=".tmp")
try:
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(new_src)
    os.chmod(tmp, st.st_mode & 0o7777)
    try:
        os.chown(tmp, st.st_uid, st.st_gid)
    except PermissionError:
        pass
    os.replace(tmp, path)
except BaseException:
    try:
        os.unlink(tmp)
    except OSError:
        pass
    raise
PY

# ---- 最终校验，失败则回滚 ----
if ! python3 -c 'import json,sys; json.load(open(sys.argv[1]))' "$CONFIG" >/dev/null 2>&1; then
    cp -p "$BACKUP" "$CONFIG"
    die "写入后 JSON 校验失败，已回滚到 $BACKUP"
fi

NOW_CSV="$(read_net servers)"
[[ "$NOW_CSV" == "$IPS_CSV" ]] || { cp -p "$BACKUP" "$CONFIG"; die "写入结果不符（${NOW_CSV:-<空>}），已回滚"; }

info "配置已更新：${OLD_CSV:-<空>} -> ${NOW_CSV}"

# ---- 启服务 ----
if [[ $NO_RESTART -eq 0 ]]; then
    if service_exists; then
        info "启动服务 ..."
        systemctl start "$SERVICE"
        OK=0
        for _ in $(seq 1 30); do
            if systemctl is-active --quiet "$SERVICE"; then OK=1; break; fi
            sleep 0.5
        done
        if [[ $OK -eq 1 ]]; then
            info "服务已启动（active）"
            info "提示：心跳与两路流都会发往 ${NOW_CSV}"
        else
            systemctl status "$SERVICE" --no-pager -n 20 || true
            die "服务未进入 active，请检查上面的状态输出"
        fi
    else
        info "未找到 $SERVICE，仅完成配置修改（可用 -s 指定服务名）"
    fi
elif [[ $RUNNING -eq 1 ]]; then
    info "注意：-n 模式没有重启服务，改动要等下次重启才生效"
fi
