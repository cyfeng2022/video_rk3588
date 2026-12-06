#!/usr/bin/env bash
# =====================================================================
# set_network.sh - 部署时配置设备静态 IP / 网关 / DNS（netplan + systemd-networkd）
#
# 用法：
#   sudo ./scripts/set_network.sh 10.88.103.130 10.88.103.1     # 改 IP + 网关
#   sudo ./scripts/set_network.sh -d "223.5.5.5 1.1.1.1"        # 只改 DNS，IP/网关不动
#   sudo ./scripts/set_network.sh -g 10.88.103.1                # 只改网关
#   sudo ./scripts/set_network.sh 10.0.0.2/24 -n                # 只预览，不改
#
# 行为：
#   1. IP / 网关 / DNS 都是可选项：没传的那一项保留现有配置，不会被删除；
#      只有现有配置里也没有 DNS 时才使用默认 DNS。
#   2. 固定修改 /etc/netplan/01-netcfg.yaml，只替换该网卡对应的配置块；
#      配置块里脚本不管理的键（如 mtu、optional、dhcp4-overrides）原样保留。
#      文件不存在时会新建（可用 -f 指定其它文件）。
#   3. 若同一网卡还被其它文件定义（netplan 会合并，易互相覆盖），会从这些
#      文件里移除该网卡配置块，避免覆盖 01-netcfg.yaml（有备份，可回滚）。
#   4. 写入前备份全部 netplan 文件到 /etc/netplan/.backup-<时间戳>/；
#      netplan generate 失败、或应用后地址/默认路由未生效，自动回滚并恢复网络。
#   5. 改完立即 netplan apply 生效。
# =====================================================================
set -euo pipefail

ORIG_ARGS=("$@")
NETPLAN_DIR="${NETPLAN_DIR:-/etc/netplan}"   # 测试时可指向临时目录
DEFAULT_PREFIX=24
DEFAULT_DNS="114.114.114.114 8.8.8.8"

IFACE=""
ADDRESS=""
PREFIX=""
GATEWAY=""
DNS=""
NETPLAN_FILE=""
DRY_RUN=0
POS=()

info() { echo "[set_network] $*"; }
warn() { echo "[set_network] WARN: $*" >&2; }
die()  { echo "[set_network] ERROR: $*" >&2; exit 1; }

usage() {
    cat <<'EOF'
set_network.sh - 配置设备静态 IP / 网关 / DNS（netplan）

用法：
  sudo ./scripts/set_network.sh [IP[/前缀]] [网关] [选项]

选项：
  -a, --address <ip[/prefix]>  静态 IP（也可用位置参数，前缀缺省 /24）
  -g, --gateway <ip>           网关（也可用位置参数）
  -p, --prefix <len>           前缀长度，缺省 24（IP 里带了 /xx 时以 IP 里为准）
  -d, --dns "<ip> [ip...]"     DNS，空格或逗号分隔
  -i, --iface <name>           网卡名，缺省自动识别（默认路由所在网卡）
  -f, --file <path>            要修改的 netplan 文件，缺省固定为 01-netcfg.yaml
  -n, --dry-run                只打印将要写入的配置块，不改文件、不生效
  -h, --help                   显示本帮助

未指定的项保留现有配置：
  - IP / 网关 / DNS 不传就不改，不会被清空；
  - 只有现有配置里也没有 DNS 时，才使用默认值 114.114.114.114 8.8.8.8。

示例：
  sudo ./scripts/set_network.sh 192.168.1.50/24 192.168.1.1
  sudo ./scripts/set_network.sh -d "114.114.114.114,8.8.8.8"     # 只改 DNS
  sudo ./scripts/set_network.sh 172.16.5.20/16 -g 172.16.0.1 -n

注意：
  - 通过 SSH 远程修改成不同网段的 IP 时，apply 后当前连接会断开，
    请立刻用新 IP 重新连接；脚本会在 apply 前完成备份，失败会自动回滚。
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        -a|--address) [[ $# -ge 2 ]] || die "$1 需要一个 IP"; ADDRESS="$2"; shift 2 ;;
        -g|--gateway) [[ $# -ge 2 ]] || die "$1 需要一个 IP"; GATEWAY="$2"; shift 2 ;;
        -p|--prefix)  [[ $# -ge 2 ]] || die "$1 需要一个前缀长度"; PREFIX="$2"; shift 2 ;;
        -d|--dns)     [[ $# -ge 2 ]] || die "$1 需要 DNS 地址"; DNS="$2"; shift 2 ;;
        -i|--iface)   [[ $# -ge 2 ]] || die "$1 需要一个网卡名"; IFACE="$2"; shift 2 ;;
        -f|--file)    [[ $# -ge 2 ]] || die "$1 需要一个路径"; NETPLAN_FILE="$2"; shift 2 ;;
        -n|--dry-run) DRY_RUN=1; shift ;;
        -h|--help)    usage; exit 0 ;;
        --)           shift; while [[ $# -gt 0 ]]; do POS+=("$1"); shift; done ;;
        -*)           die "未知参数：$1（-h 查看用法）" ;;
        *)            POS+=("$1"); shift ;;
    esac
done

if [[ ${#POS[@]} -ge 1 && -z "$ADDRESS" ]]; then ADDRESS="${POS[0]}"; fi
if [[ ${#POS[@]} -ge 2 && -z "$GATEWAY" ]]; then GATEWAY="${POS[1]}"; fi
[[ ${#POS[@]} -le 2 ]] || die "多余参数：${POS[*]:2}"
if [[ -z "$ADDRESS" && -z "$GATEWAY" && -z "$DNS" ]]; then
    usage
    die "至少指定 IP、网关、DNS 之一（未指定的项会保留现有配置）"
fi

# IP 可写成 a.b.c.d/xx
if [[ "$ADDRESS" == */* ]]; then
    PREFIX="${ADDRESS#*/}"
    ADDRESS="${ADDRESS%%/*}"
fi

# DNS：逗号/空格都支持（未指定时交给下面的解析步骤继承现有值）
DNS_NORM=""
if [[ -n "$DNS" ]]; then
    read -r -a DNS_ARR <<< "$(printf '%s' "$DNS" | tr ',' ' ')"
    DNS_NORM="${DNS_ARR[*]}"
fi

# ---- root 权限（测试目录下跳过，便于本地验证）----
if [[ $EUID -ne 0 ]]; then
    if [[ "$NETPLAN_DIR" != "/etc/netplan" ]]; then
        warn "测试模式（NETPLAN_DIR=$NETPLAN_DIR），跳过 root 检查"
    elif command -v sudo >/dev/null 2>&1; then
        info "需要 root 权限，改用 sudo 重新执行"
        exec sudo -E -- "$0" "${ORIG_ARGS[@]}"
    else
        die "请用 root 执行（sudo $0 ...）"
    fi
fi

command -v python3 >/dev/null 2>&1 || die "需要 python3（本机未找到）"
[[ -d "$NETPLAN_DIR" ]] || die "netplan 目录不存在：$NETPLAN_DIR"

# ---- 自动识别网卡 ----
if [[ -z "$IFACE" ]]; then
    IFACE="$(ip -o route show default 2>/dev/null \
        | awk '{for(i=1;i<=NF;i++) if($i=="dev"){print $(i+1); exit}}')"
    [[ -n "$IFACE" ]] || IFACE="$(ip -o link show 2>/dev/null \
        | awk -F': ' '$2!="lo"{sub(/@.*/,"",$2); print $2; exit}')"
    [[ -n "$IFACE" ]] || die "无法自动识别网卡，请用 -i 指定"
    info "自动识别网卡：$IFACE"
fi
ip link show dev "$IFACE" >/dev/null 2>&1 || die "网卡不存在：$IFACE"

# ---- 确定要修改的 netplan 文件：固定 01-netcfg.yaml ----
# 同一网卡若还被别的文件定义，netplan 会合并且靠后的文件生效，会覆盖本文件，
# 因此下面会把这些文件里的同网卡配置块移除，保证 01-netcfg.yaml 是唯一来源。
if [[ -n "$NETPLAN_FILE" ]]; then
    [[ -f "$NETPLAN_FILE" ]] || die "指定的 netplan 文件不存在：$NETPLAN_FILE"
    TARGET="$NETPLAN_FILE"
else
    TARGET="$NETPLAN_DIR/01-netcfg.yaml"
fi

declare -a OTHERS=()
while IFS= read -r f; do
    if [[ -z "$f" ]]; then continue; fi
    if [[ "$(readlink -f "$f")" == "$(readlink -f "$TARGET")" ]]; then continue; fi
    OTHERS+=("$f")
done < <(grep -lE "^[[:space:]]+${IFACE}:" "$NETPLAN_DIR"/*.yaml 2>/dev/null | sort || true)

FILE_EXISTED=0
if [[ -f "$TARGET" ]]; then FILE_EXISTED=1; fi

RENDERER="$(grep -hE '^[[:space:]]*renderer:' "$NETPLAN_DIR"/*.yaml 2>/dev/null \
    | awk '{print $2; exit}' || true)"
RENDERER="${RENDERER:-networkd}"

info "网卡     : $IFACE"
info "netplan  : $TARGET$( [[ $FILE_EXISTED -eq 1 ]] && echo '（原地修改该网卡的配置块）' || echo '（新建）' )"
if [[ ${#OTHERS[@]} -gt 0 ]]; then
    info "检测到 $IFACE 被多个文件重复定义，将合并到上面这个文件："
    for f in "${OTHERS[@]}"; do info "  - 从 $f 移除 $IFACE 的配置块"; done
fi

# ---- 备份 ----
BACKUP_DIR=""
if [[ $DRY_RUN -eq 0 ]]; then
    BACKUP_DIR="$NETPLAN_DIR/.backup-$(date +%Y%m%d%H%M%S)"
    mkdir -p "$BACKUP_DIR"
    cp -p "$NETPLAN_DIR"/*.yaml "$BACKUP_DIR"/ 2>/dev/null || true
    info "已备份到 $BACKUP_DIR"
fi

# ---- 解析（未指定的项继承现有值）+ 校验 + 写入 ----
RESOLVED_FILE="$(mktemp /tmp/.set_network.XXXXXX)"
trap 'rm -f "$RESOLVED_FILE"' EXIT

python3 - "$TARGET" "$DRY_RUN" "$IFACE" "$ADDRESS" "$PREFIX" "$GATEWAY" "$DNS_NORM" \
         "$DEFAULT_PREFIX" "$DEFAULT_DNS" "$RENDERER" "$RESOLVED_FILE" \
         ${OTHERS[@]+"${OTHERS[@]}"} <<'PY'
import ipaddress, os, re, shlex, sys, tempfile

(path, dry, iface, given_addr, given_prefix, given_gw, given_dns,
 prefix_default, dns_default, renderer, resolved_path) = sys.argv[1:12]
others = sys.argv[12:]
dry = dry == "1"

MANAGED = {"dhcp4", "dhcp6", "addresses", "routes", "nameservers", "gateway4"}


def indent_of(l):
    return len(l) - len(l.lstrip())


def read_lines(p):
    with open(p, encoding="utf-8") as f:
        return f.read().splitlines(keepends=True)


def find_ethernets(lines):
    for i, l in enumerate(lines):
        m = re.match(r'^(\s*)ethernets:\s*(#.*)?$', l)
        if m:
            return i, len(m.group(1))
    return None, None


def find_iface(lines, e_idx, e_ind):
    """返回该网卡配置块的 (起始行, 结束行, 缩进)；找不到返回 None。"""
    i = e_idx + 1
    while i < len(lines):
        l = lines[i]
        if not l.strip() or l.lstrip().startswith("#"):
            i += 1
            continue
        if indent_of(l) <= e_ind:
            return None
        m = re.match(r'^(\s*)(["\']?)([^"\':\s]+)\2:\s*(#.*)?$', l)
        if m and m.group(3) == iface:
            ind = indent_of(l)
            j, last = i + 1, i
            while j < len(lines):
                t = lines[j]
                if t.strip():
                    if indent_of(t) <= ind:
                        break
                    last = j
                j += 1
            return i, last, ind
        i += 1
    return None


def split_children(lines, start, last, ind):
    """把网卡块内的直接子键按 (key, 原始行) 切开，便于保留脚本不管理的键。
    只有缩进等于子键缩进的行才开启新键，更深缩进的行（如 routes 下的 via）
    归入当前键，避免被误判成独立键。"""
    chunks, cur, child_ind = [], None, None
    i = start + 1
    while i <= last:
        l = lines[i]
        if not l.strip():
            if cur:
                cur[1].append(l)
            i += 1
            continue
        cur_ind = indent_of(l)
        m = re.match(r'^(\s*)([A-Za-z0-9_.\-]+):', l)
        if m and cur_ind > ind and (child_ind is None or cur_ind == child_ind):
            child_ind = cur_ind
            if cur:
                chunks.append(cur)
            cur = [m.group(2), [l]]
        elif cur:
            cur[1].append(l)
        i += 1
    if cur:
        chunks.append(cur)
    return chunks


def has_children(lines, idx, ind):
    for l in lines[idx + 1:]:
        if not l.strip() or l.lstrip().startswith("#"):
            continue
        return indent_of(l) > ind
    return False


def extract_list(text, key):
    """提取 key 的列表值，支持 [a, b] 与 - a 两种写法。"""
    lines = text.splitlines()
    for i, l in enumerate(lines):
        m = re.match(r'^(\s*)%s:\s*(.*)$' % re.escape(key), l)
        if not m:
            continue
        ind = len(m.group(1))
        val = m.group(2).split("#")[0].strip()
        if val.startswith("[") and val.endswith("]"):
            return [x.strip().strip("\"'") for x in val[1:-1].split(",") if x.strip()]
        out = []
        for t in lines[i + 1:]:
            if not t.strip() or t.lstrip().startswith("#"):
                continue
            if indent_of(t) <= ind:
                break
            mm = re.match(r'^\s*-\s*(.+?)\s*(#.*)?$', t)
            if mm:
                out.append(mm.group(1).strip().strip("\"'"))
        return out
    return []


def extract_nameservers(text):
    lines = text.splitlines()
    for i, l in enumerate(lines):
        if not re.match(r'^\s*nameservers:\s*(#.*)?$', l):
            continue
        ind = indent_of(l)
        sub = [l]
        for t in lines[i + 1:]:
            if t.strip() and indent_of(t) <= ind:
                break
            sub.append(t)
        return extract_list("\n".join(sub), "addresses")
    return []


def extract_default_gateway(text):
    m = re.search(r'^\s*gateway4:\s*([0-9.]+)', text, re.M)
    if m:
        return m.group(1)
    lines = text.splitlines()
    in_routes, routes_ind, cur_to = False, 0, None
    for l in lines:
        if not l.strip() or l.lstrip().startswith("#"):
            continue
        if re.match(r'^\s*routes:\s*$', l):
            in_routes, routes_ind = True, indent_of(l)
            continue
        if in_routes:
            if indent_of(l) <= routes_ind:
                in_routes = False
                continue
            mm = re.match(r'^\s*-\s+to:\s*(\S+)', l)
            if mm:
                cur_to = mm.group(1)
                continue
            mm = re.match(r'^\s*via:\s*([0-9.]+)', l)
            if mm and cur_to in (None, "default", "0.0.0.0/0"):
                return mm.group(1)
    return ""


def write_atomic(p, text):
    d = os.path.dirname(os.path.abspath(p))
    fd, tmp = tempfile.mkstemp(dir=d, prefix=".netplan.", suffix=".tmp")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(text)
        os.chmod(tmp, 0o600)
        os.replace(tmp, p)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


def dump(lines):
    out = "".join(lines)
    return out if out.endswith("\n") else out + "\n"


# ---- 1) 读取现有配置块（继承未指定的项，并保留不管理的键）----
block_text, preserved = "", []
ind = None
if os.path.exists(path):
    lines = read_lines(path)
    e_idx, e_ind = find_ethernets(lines)
    if e_idx is None:
        sys.exit("文件里没有 ethernets: 段，未修改：%s" % path)
    found = find_iface(lines, e_idx, e_ind)
    if found:
        start, last, ind = found
        block_text = "".join(lines[start:last + 1])
        if re.search(r'^\s*(match|set-name):', block_text, re.M):
            sys.exit("网卡 %s 的配置块含 match/set-name，脚本不自动改写：%s（请手工处理）"
                     % (iface, path))
        for key, ls in split_children(lines, start, last, ind):
            if key not in MANAGED:
                preserved.extend(ls)

ex_addr, ex_prefix = "", ""
addr_list = extract_list(block_text, "addresses")
if addr_list:
    if "/" in addr_list[0]:
        ex_addr, ex_prefix = addr_list[0].split("/", 1)
    else:
        ex_addr, ex_prefix = addr_list[0], prefix_default
ex_gw = extract_default_gateway(block_text)
ex_dns = extract_nameservers(block_text)

# ---- 2) 解析：指定值 > 现有值 > 默认值 ----
if given_addr:
    addr = given_addr
    prefix = given_prefix or prefix_default
    src_addr = "given"
elif ex_addr:
    addr, prefix = ex_addr, (ex_prefix or prefix_default)
    src_addr = "existing"
else:
    sys.exit("未指定 IP，且现有配置里没有可继承的地址（用 -a 指定）")

try:
    a = ipaddress.ip_address(addr)
except ValueError as e:
    sys.exit("IP 地址非法：%s（%s）" % (addr, e))
if a.version != 4:
    sys.exit("只支持 IPv4 地址：%s" % addr)
if not str(prefix).isdigit() or not (1 <= int(prefix) <= 32):
    sys.exit("前缀长度非法：%s（应为 1-32）" % prefix)
prefix = int(prefix)
net = ipaddress.ip_network("%s/%d" % (addr, prefix), strict=False)
if src_addr == "given":
    if int(net.network_address) == int(a):
        sys.exit("不能把网络地址 %s/%d 配给网卡" % (addr, prefix))
    if prefix <= 30 and int(net.broadcast_address) == int(a):
        sys.exit("不能把广播地址 %s/%d 配给网卡" % (addr, prefix))

if given_gw:
    gw, src_gw = given_gw, "given"
elif ex_gw:
    gw, src_gw = ex_gw, "existing"
else:
    gw, src_gw = "", "none"
if gw:
    try:
        g = ipaddress.ip_address(gw)
    except ValueError as e:
        sys.exit("网关非法：%s（%s）" % (gw, e))
    if g not in net:
        if src_gw == "given":
            sys.exit("网关 %s 不在 %s 网段内" % (gw, net))
        sys.exit("现有网关 %s 不在新网段 %s 内，请用 -g 指定新网关" % (gw, net))

if given_dns:
    dns_list, src_dns = given_dns.split(), "given"
elif ex_dns:
    dns_list, src_dns = ex_dns, "existing"
else:
    dns_list, src_dns = dns_default.split(), "default"
for d in dns_list:
    try:
        ipaddress.ip_address(d)
    except ValueError:
        sys.exit("DNS 非法：%s" % d)

# 解析结果供 shell 做日志与校验（值只含 IP/数字，用 shlex.quote 兜底）
with open(resolved_path, "w", encoding="utf-8") as f:
    f.write("RES_ADDRESS=%s\n" % shlex.quote(addr))
    f.write("RES_PREFIX=%d\n" % prefix)
    f.write("RES_GATEWAY=%s\n" % shlex.quote(gw))
    f.write("RES_DNS=%s\n" % shlex.quote(" ".join(dns_list)))
    f.write("SRC_ADDRESS=%s\n" % src_addr)
    f.write("SRC_GATEWAY=%s\n" % src_gw)
    f.write("SRC_DNS=%s\n" % src_dns)

# ---- 3) 生成配置块并写入目标文件 ----
def block(indent):
    p = " " * indent
    out = [f"{p}{iface}:",
           f"{p}  dhcp4: no",
           f"{p}  dhcp6: no",
           f"{p}  addresses: [{addr}/{prefix}]"]
    if gw:
        out += [f"{p}  routes:",
                f"{p}    - to: default",
                f"{p}      via: {gw}"]
    out += [f"{p}  nameservers:",
            f"{p}    addresses: [{', '.join(dns_list)}]"]
    return [l + "\n" for l in out]


if os.path.exists(path):
    if ind is not None:
        shown = block(ind) + preserved
        out_lines = lines[:start] + shown + lines[last + 1:]
    else:
        # 文件里有 ethernets 但没有该网卡：插入到 ethernets 段末尾
        j, last = e_idx + 1, e_idx
        while j < len(lines):
            t = lines[j]
            if t.strip():
                if indent_of(t) <= e_ind:
                    break
                last = j
            j += 1
        shown = block(e_ind + 2)
        out_lines = lines[:last + 1] + shown + lines[last + 1:]
        if last >= 0 and not out_lines[last].endswith("\n"):
            out_lines[last] += "\n"
else:
    shown = block(4)
    out_lines = ["# 由 set_network.sh 生成：部署静态 IP\n",
                 "network:\n",
                 "  version: 2\n",
                 f"  renderer: {renderer}\n",
                 "  ethernets:\n"] + shown

if dry:
    sys.stdout.write("".join(shown))
    print("[set_network] dry-run：以上为将写入 %s 的配置块，未改动任何文件" % path)
else:
    write_atomic(path, dump(out_lines))
    print("[set_network] 已写入：%s" % path)

# ---- 4) 其它文件：移除同一网卡的重复定义，避免互相覆盖或语法错误 ----
for p in others:
    if not os.path.exists(p):
        continue
    lines = read_lines(p)
    e_idx, e_ind = find_ethernets(lines)
    if e_idx is None:
        continue
    found = find_iface(lines, e_idx, e_ind)
    if not found:
        continue
    s, l, _ind = found
    new_lines = lines[:s] + lines[l + 1:]
    # ethernets 段已空则连键一起删，避免留下 null 映射导致 netplan 报错
    if not has_children(new_lines, e_idx, e_ind):
        del new_lines[e_idx]
    if dry:
        print("[set_network] dry-run：将从 %s 移除 %s 的重复配置块" % (p, iface))
    else:
        write_atomic(p, dump(new_lines))
        print("[set_network] 已从 %s 移除 %s 的重复配置块" % (p, iface))
PY

[[ -s "$RESOLVED_FILE" ]] || die "解析配置失败"
# shellcheck disable=SC1090
. "$RESOLVED_FILE"
rm -f "$RESOLVED_FILE"

src_cn() {
    case "$1" in
        given)    echo "指定" ;;
        existing) echo "保留现有" ;;
        default)  echo "默认" ;;
        *)        echo "不配置" ;;
    esac
}

info "地址     : $RES_ADDRESS/$RES_PREFIX（$(src_cn "$SRC_ADDRESS")）"
if [[ -n "$RES_GATEWAY" ]]; then
    info "网关     : $RES_GATEWAY（$(src_cn "$SRC_GATEWAY")）"
else
    info "网关     : （不配置）"
fi
info "DNS      : $RES_DNS（$(src_cn "$SRC_DNS")）"

if [[ $DRY_RUN -eq 1 ]]; then exit 0; fi

# ---- 校验 + 生效 + 失败回滚 ----
rollback() {
    warn "回滚 netplan 配置 ..."
    rm -f "$TARGET"
    cp -p "$BACKUP_DIR"/*.yaml "$NETPLAN_DIR"/ 2>/dev/null || true
    netplan apply >/dev/null 2>&1 || true
    warn "已回滚到 $BACKUP_DIR（如需手工恢复：cp -p $BACKUP_DIR/*.yaml $NETPLAN_DIR/ && netplan apply）"
}

if [[ "${SET_NETWORK_SKIP_APPLY:-0}" == "1" ]]; then
    warn "SET_NETWORK_SKIP_APPLY=1（测试模式）：跳过 generate/apply/校验"
else
    if ! GEN_OUT="$(netplan generate 2>&1)"; then
        echo "$GEN_OUT" >&2
        rollback
        die "netplan generate 校验失败，已回滚"
    fi

    # 兜底：apply 超过 60s 视为异常，避免远程执行时卡死
    info "netplan generate 校验通过，执行 netplan apply 生效 ..."
    if ! APPLY_OUT="$(timeout 60 netplan apply 2>&1)"; then
        echo "$APPLY_OUT" >&2
        rollback
        die "netplan apply 失败，已回滚"
    fi

    # 校验地址与默认路由是否真的生效（网络可能异步 up，最多等 5s）
    OK_ADDR=0
    for _ in $(seq 1 25); do
        if ip -4 addr show dev "$IFACE" 2>/dev/null | grep -Fq "inet $RES_ADDRESS/$RES_PREFIX"; then
            OK_ADDR=1
            break
        fi
        sleep 0.2
    done

    OK_GW=1
    if [[ -n "$RES_GATEWAY" ]]; then
        OK_GW=0
        for _ in $(seq 1 10); do
            if ip route show default 2>/dev/null | grep -Fq "via $RES_GATEWAY"; then
                OK_GW=1
                break
            fi
            sleep 0.2
        done
    fi

    if [[ $OK_ADDR -eq 0 || $OK_GW -eq 0 ]]; then
        rollback
        if [[ $OK_ADDR -eq 0 ]]; then
            die "地址 $RES_ADDRESS/$RES_PREFIX 未在 $IFACE 上生效，已回滚（检查网线/网卡是否 up）"
        fi
        die "默认路由 via $RES_GATEWAY 未生效，已回滚"
    fi
fi

info "配置完成"
ip -4 addr show dev "$IFACE" | awk '/inet /{print "  " $0}' || true
ip route show default || true
info "备份目录：$BACKUP_DIR"
info "远程执行提示：若新 IP 与当前网段不同，SSH 连接会断开，请用新 IP 重连"
