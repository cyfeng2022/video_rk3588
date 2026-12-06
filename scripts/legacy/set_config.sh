#!/usr/bin/env bash
# =====================================================================
# set_config.sh - 修改 config.json 中任意字段（可一键重启服务）
#
# 用法：
#   sudo ./scripts/set_config.sh network.server_ip 10.88.103.200
#   sudo ./scripts/set_config.sh channels[0].encoder.bitrate 8000000
#   sudo ./scripts/set_config.sh channels[dvs_camera].dvs.fps 100
#   sudo ./scripts/set_config.sh --json channels[0].encoder.rc_mode '"vbr"'
#
# 路径语法：
#   . 分隔层级；数组用 [下标] 或 [元素 name 值]
#   例：channels[dvs_camera].encoder.gop
#
# 值类型自动推断：
#   123 / -5      → 整数
#   4.0 / 1e3     → 小数
#   true / false  → 布尔
#   null          → null
#   其它          → 字符串
#   --json        → 按 JSON 字面量解析（可写数组、对象、带引号字符串）
#
# 行为：
#   1. 未指定 -c 时，自动从 systemd unit 解析实际生效的 config.json
#      （读取 WorkingDirectory 与 ExecStart 里的 -c 参数），避免改错副本。
#   2. 修改前自动备份为 config.json.bak.<时间戳>，只保留最近 5 份。
#   3. 原子写入 + JSON 校验 + 写入结果比对，失败自动回滚。
#   4. 默认 停止服务 → 改配置 → 启动服务，并等待其进入 active。
# =====================================================================
set -euo pipefail

ORIG_ARGS=("$@")
SERVICE="video_pipeline.service"
CONFIG=""
NO_RESTART=0
DRY_RUN=0
RAW_JSON=0
KEY_PATH=""
NEW_VAL=""
HAS_VAL=0

usage() {
    cat <<'EOF'
set_config.sh - 修改 config.json 中任意字段（可一键重启服务）

用法：
  sudo ./scripts/set_config.sh <路径> <新值>
  sudo ./scripts/set_config.sh [-c <config.json>] [-s <service>] [-n] [-d] [-j] <路径> <新值>

路径：
  network.server_ip                 顶层字段
  channels[0].encoder.bitrate        数组按下标（-1 = 最后一个）
  channels[dvs_camera].dvs.fps      数组按元素 name

选项：
  -c, --config <path>   指定配置文件（默认从 systemd unit 推断）
  -s, --service <name>  服务名（默认 video_pipeline.service）
  -j, --json            新值按 JSON 字面量解析（写字符串/数组/对象时用）
  -n, --no-restart      只改配置，不重启服务
  -d, --dry-run         只打印将改什么，不写文件、不改服务
  -h, --help            显示本帮助

注意：
  - 只修改已存在的字段；新增字段请手工编辑（server_ip2 可用 set_server_ip.sh -2）
  - 新值以 - 开头（如 -1）时用 -- 结束选项，例：... -- channels[0].encoder.qp_init -1
EOF
}

die() { echo "ERROR: $*" >&2; exit 1; }
info() { echo "[set_config] $*"; }

take_pos() {
    if [[ -z "$KEY_PATH" ]]; then
        KEY_PATH="$1"
    elif [[ $HAS_VAL -eq 0 ]]; then
        NEW_VAL="$1"
        HAS_VAL=1
    else
        die "多余的参数：$1"
    fi
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        -c|--config)      [[ $# -ge 2 ]] || die "$1 需要一个路径"; CONFIG="$2"; shift 2 ;;
        -s|--service)     [[ $# -ge 2 ]] || die "$1 需要一个服务名"; SERVICE="$2"; shift 2 ;;
        -j|--json)        RAW_JSON=1; shift ;;
        -n|--no-restart)  NO_RESTART=1; shift ;;
        -d|--dry-run)     DRY_RUN=1; shift ;;
        -h|--help)        usage; exit 0 ;;
        --)               shift; while [[ $# -gt 0 ]]; do take_pos "$1"; shift; done ;;
        -*)               die "未知参数：$1（-h 查看用法）" ;;
        *)                take_pos "$1"; shift ;;
    esac
done

[[ -n "$KEY_PATH" ]] || { usage; exit 1; }
[[ $HAS_VAL -eq 1 ]] || die "缺少新值（用法：set_config.sh <路径> <新值>）"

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
    printf '%s\n' "${SCRIPT_DIR}/../build/config.json"
}

if [[ -z "$CONFIG" ]]; then
    CONFIG="$(resolve_config)"
fi
CONFIG="$(readlink -f "$CONFIG" 2>/dev/null || printf '%s' "$CONFIG")"
[[ -f "$CONFIG" ]] || die "配置文件不存在：$CONFIG"

command -v python3 >/dev/null 2>&1 || die "需要 python3（用于安全改写并校验 JSON，本机未找到）"

RUNNING=0
if service_exists && systemctl is-active --quiet "$SERVICE"; then
    RUNNING=1
fi

info "服务     : $SERVICE$([[ $RUNNING -eq 1 ]] && echo ' (running)' || echo ' (inactive)')"
info "配置文件 : $CONFIG"

# ---- 核心：mode=check 只读校验；mode=write 原子写入 ----
# 退出码：0=有变化/已写入  2=值未变化  其它=出错
apply_config() {
    python3 - "$CONFIG" "$KEY_PATH" "$NEW_VAL" "$RAW_JSON" "$1" <<'PY'
import json, os, re, sys, tempfile

path, dotted, raw, raw_json, mode = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4] == "1", sys.argv[5]

def infer(s):
    if s in ("true", "false"):
        return s == "true"
    if s in ("null", "~"):
        return None
    if re.fullmatch(r"-?(0|[1-9][0-9]*)", s):
        return int(s)
    if re.fullmatch(r"-?(0|[1-9][0-9]*)(\.[0-9]+)([eE][+-]?[0-9]+)?", s) or \
       re.fullmatch(r"-?(0|[1-9][0-9]*)[eE][+-]?[0-9]+", s):
        return float(s)
    if len(s) >= 2 and s[0] == s[-1] and s[0] in ('"', "'"):
        return s[1:-1]
    return s

def fmt(v):
    s = json.dumps(v, ensure_ascii=False)
    return s if len(s) <= 80 else s[:77] + "..."

def tokenize(p):
    toks = []
    for part in p.split("."):
        if not part:
            sys.exit("路径有空段：" + p)
        m = re.fullmatch(r"([^\[\]]+)((?:\[[^\[\]]*\])*)", part)
        if not m:
            sys.exit("路径段非法：" + part)
        toks.append(m.group(1))
        toks += re.findall(r"\[([^\[\]]*)\]", m.group(2))
    return toks

def resolve_index(lst, tok):
    if re.fullmatch(r"-?\d+", tok):
        i = int(tok)
        if not (-len(lst) <= i < len(lst)):
            sys.exit("数组下标越界：%s（长度 %d）" % (tok, len(lst)))
        return i
    for i, item in enumerate(lst):
        if isinstance(item, dict) and item.get("name") == tok:
            return i
    sys.exit('数组里没有 name="%s" 的元素' % tok)

def walk(root, toks):
    cur = root
    for t in toks:
        if isinstance(cur, dict):
            if t not in cur:
                sys.exit("字段不存在：'%s'（本脚本只改已有字段）" % t)
            cur = cur[t]
        elif isinstance(cur, list):
            cur = cur[resolve_index(cur, t)]
        else:
            sys.exit("路径无法解析到 '%s'：父级不是对象/数组" % t)
    return cur

toks = tokenize(dotted)
try:
    new = json.loads(raw) if raw_json else infer(raw)
except json.JSONDecodeError as e:
    sys.exit("--json 值不是合法 JSON：%s" % e)

try:
    with open(path, "r", encoding="utf-8") as f:
        src = f.read()
except OSError as e:
    sys.exit("读取配置失败：%s" % e)
try:
    cfg = json.loads(src)
except json.JSONDecodeError as e:
    sys.exit("原配置不是合法 JSON：%s" % e)

old = walk(cfg, toks)
same = old == new and isinstance(old, bool) == isinstance(new, bool)
if mode == "check":
    print("[set_config] %s: %s -> %s" % (dotted, fmt(old), fmt(new)))
if same:
    sys.exit(2)

if mode == "check":
    sys.exit(0)

# ---- 写入：沿用原文件的缩进风格重新序列化，保证 diff 只落在目标行 ----
parent = walk(cfg, toks[:-1])
last = toks[-1]
if isinstance(parent, dict):
    parent[last] = new
elif isinstance(parent, list):
    parent[resolve_index(parent, last)] = new
else:
    sys.exit("无法写入：父级既不是对象也不是数组")

m = re.search(r'\n([ \t]+)"', src)
if m:
    out = json.dumps(cfg, indent=m.group(1), ensure_ascii=False)
else:
    out = json.dumps(cfg, ensure_ascii=False, separators=(",", ":"))
if src.endswith("\n"):
    out += "\n"

# 落盘前先在内存里回读校验，绝不写入半成品
try:
    after = json.loads(out)
except json.JSONDecodeError as e:
    sys.exit("改写后 JSON 非法，未写入：%s" % e)
if walk(after, toks) != new:
    sys.exit("改写结果不符，未写入")

st = os.stat(path)
fd, tmp = tempfile.mkstemp(dir=os.path.dirname(os.path.abspath(path)), prefix=".config.", suffix=".tmp")
try:
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(out)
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
print("[set_config] 已写入：%s = %s" % (dotted, fmt(new)))
PY
}

# ---- 预检：解析路径、推断类型、比较新旧值（不写文件）----
rc=0
apply_config check || rc=$?
if [[ $rc -eq 2 ]]; then
    info "配置未变化（已是目标值），无需修改"
    exit 0
fi
[[ $rc -eq 0 ]] || exit $rc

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
    for _ in $(seq 1 20); do
        systemctl is-active --quiet "$SERVICE" || break
        sleep 0.5
    done
fi

# ---- 备份 ----
BACKUP="${CONFIG}.bak.$(date +%Y%m%d%H%M%S)"
cp -p "$CONFIG" "$BACKUP"
info "已备份到 $BACKUP"
ls -1t "${CONFIG}".bak.* 2>/dev/null | tail -n +6 | while IFS= read -r f; do rm -f "$f"; done || true

# ---- 写入 ----
rc=0
apply_config write || rc=$?
if [[ $rc -ne 0 && $rc -ne 2 ]]; then
    cp -p "$BACKUP" "$CONFIG"
    die "写入失败，已回滚到 $BACKUP"
fi

# ---- 最终校验 ----
if ! python3 -c 'import json,sys; json.load(open(sys.argv[1]))' "$CONFIG" >/dev/null 2>&1; then
    cp -p "$BACKUP" "$CONFIG"
    die "写入后 JSON 校验失败，已回滚到 $BACKUP"
fi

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
