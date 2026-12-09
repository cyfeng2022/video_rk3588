#!/bin/bash
# =====================================================================
# deploy.sh - RK3588 板卡运维入口（PC / 控制机执行）
#
# 只做运维：巡检、状态、日志、改配置、改网络、推流地址；不做打包/升级/回滚。
#   启停一律走 systemd；配置直接改板卡上的 config.json（写前自动备份）。
#
# 用法：
#   ./scripts/deploy.sh init
#   ./scripts/deploy.sh add 10.88.103.101 --sn SN0001 [--group lab] [--user firefly]
#   ./scripts/deploy.sh list
#   ./scripts/deploy.sh render 10.88.103.101 [--out /tmp/config.json]
#   ./scripts/deploy.sh healthcheck --all
#   ./scripts/deploy.sh status --all
#   ./scripts/deploy.sh logs 10.88.103.101 [-f]
#   ./scripts/deploy.sh fetch-logs --all [--dest /tmp/logs]
#   ./scripts/deploy.sh config 10.88.103.101 --path heartbeat.port --value 5005
#   ./scripts/deploy.sh net 10.88.103.131 --ip 10.88.103.131/24 --gw 10.88.103.1 \
#       [--dns 114.114.114.114,8.8.8.8] [--iface eth0] [--yes]
#   ./scripts/deploy.sh servers                      # 查看当前推流目标
#   ./scripts/deploy.sh servers 10.88.103.162        # 1 个目标
#   ./scripts/deploy.sh servers 10.88.103.162 10.88.103.144 10.88.14.119   # 3 个目标
#
# 目标直接写板卡 IP 即可，登录信息有三种给法（优先级从高到低）：
#   1) 命令行 --user / --pass 临时覆盖
#   2) 清单第 4 列 user + deploy.conf 的 FLEET_PASS
#   3) deploy.conf 的 BOARD_USER + 已配置的 SSH key
# 不需要 SN、不需要提前 add，知道 IP + 用户名 + 密码就能操作：
#   ./scripts/deploy.sh status 192.168.101.47 --user topeet --pass topeet
#   ./scripts/deploy.sh logs   192.168.101.47 --user topeet --pass topeet -f
#   ./scripts/deploy.sh healthcheck 192.168.101.47 --user topeet --pass topeet
#
# 环境变量 / deploy.conf：
#   FLEET_PASS     板卡用户密码（配置了 SSH key 后可留空）
#   SSH_KEY        SSH 私钥路径，默认 ~/.ssh/id_ed25519
#   LOG_DIR        板卡日志目录，默认 /home/firefly/dvsense/video_pipeline/build/logs
#   SERVER_IP      推流服务器地址（主）
#   SERVER_IPS     多目标推流地址，逗号分隔（为空则只用 SERVER_IP）
# =====================================================================
set -uo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
PROJECT_DIR=$(cd "${SCRIPT_DIR}/.." && pwd)

# ---------------- 默认配置 ----------------
INVENTORY="${SCRIPT_DIR}/deploy_inventory.tsv"
CONF_FILE="${SCRIPT_DIR}/deploy.conf"
TEMPLATE="${PROJECT_DIR}/build/config.json"
BUILD_DIR="${PROJECT_DIR}/build"
INSTALL_DIR="/opt/video_pipeline"
SERVICE="video_pipeline.service"
# 板卡上实际写日志的目录（service 的 StandardOutput 与程序 enable_file 都落这里）
LOG_DIR="${LOG_DIR:-/home/topeet/dvsense/video_pipeline/build/logs}"
BOARD_USER="topeet"
SERVER_IP="${SERVER_IP:-10.88.103.162}"
SERVER_IPS="${SERVER_IPS:-}"  # 逗号分隔的多目标；为空时回退 SERVER_IP
HEARTBEAT_PORT_BASE=5000      # SN0001 -> 5001
STREAM_PORT_BASE=6000         # SN0001 -> DVS 6000 / USB 6001
STREAM_PORT_STRIDE=2
PARALLEL=4
SSH_KEY="${SSH_KEY:-$HOME/.ssh/id_ed25519}"
FLEET_PASS="${FLEET_PASS:-}"
SSH_OPTS="-o StrictHostKeyChecking=accept-new -o ConnectTimeout=8 -o LogLevel=ERROR"

# 本地配置覆盖（首次 init 会生成）
[[ -f "${CONF_FILE}" ]] && source "${CONF_FILE}"

# ---------------- 颜色与输出 ----------------
if [[ -t 1 ]]; then
    C_OK=$'\e[32m'; C_ERR=$'\e[31m'; C_WARN=$'\e[33m'; C_DIM=$'\e[2m'; C_END=$'\e[0m'
else
    C_OK=""; C_ERR=""; C_WARN=""; C_DIM=""; C_END=""
fi
info() { echo "${C_DIM}[deploy]${C_END} $*"; }
ok()   { echo "  ${C_OK}OK${C_END}   $*"; }
bad()  { echo "  ${C_ERR}FAIL${C_END} $*"; }
warn() { echo "  ${C_WARN}WARN${C_END} $*"; }
die()  { echo "${C_ERR}ERROR:${C_END} $*" >&2; exit 1; }

usage() {
    awk 'NR > 2 { if ($0 ~ /^# =====/) exit; sub(/^# ?/, ""); print }' "$0"
}

# ---------------- 清单 ----------------
inv_ensure() {
    if [[ ! -f "${INVENTORY}" ]]; then
        printf '# ip\tsn\tgroup\tuser\tnote\n' > "${INVENTORY}"
        info "已创建清单: ${INVENTORY}"
    fi
}
inv_rows() { grep -vE '^[[:space:]]*(#|$)' "${INVENTORY}" 2>/dev/null; }
inv_all_ips() { inv_rows | cut -f1; }
inv_field() {  # $1=ip $2=列号
    inv_rows | awk -F'\t' -v ip="$1" -v c="$2" '$1==ip {print $c; exit}'
}
inv_add() {
    local ip="$1" sn="$2" group="$3" user="$4" note="$5"
    inv_ensure
    if inv_rows | awk -F'\t' -v ip="${ip}" '$1==ip {found=1} END{exit !found}'; then
        die "IP 已在清单中: ${ip}（如需修改请先删除该行）"
    fi
    if [[ -n "${sn}" ]] && inv_rows | awk -F'\t' -v s="${sn}" '$2==s {found=1} END{exit !found}'; then
        die "SN 已存在: ${sn}"
    fi
    printf '%s\t%s\t%s\t%s\t%s\n' "${ip}" "${sn}" "${group}" "${user}" "${note}" >> "${INVENTORY}"
    info "已添加: ${ip} sn=${sn:-<空>} group=${group:-default} user=${user}"
}

# 根据 SN 推导序号（SN0007 -> 7），无数字时按清单顺序
sn_index() {
    local sn="$1" ip="$2" n
    n=$(printf '%s' "${sn}" | grep -oE '[0-9]+$' || true)
    if [[ -z "${n}" ]]; then
        n=$(inv_all_ips | awk -v ip="${ip}" '{i++; if ($0==ip) {print i; exit}}')
    fi
    [[ -z "${n}" ]] && n=1
    echo $((10#${n}))
}

# ---------------- 目标解析：IP 或 SN ----------------
# 板卡 IP 会变，SN 不变；面向板卡的命令都允许直接用 SN 指定目标
is_ip() { [[ "$1" =~ ^([0-9]{1,3}\.){3}[0-9]{1,3}$ ]]; }

sn_by_ip() { inv_field "$1" 2; }

# 参数 → IP：IP 原样返回，SN 查清单；解析不到返回 1
resolve_ip() {
    local t="$1" ip
    if is_ip "$t"; then printf '%s\n' "$t"; return 0; fi
    ip=$(inv_rows | awk -F'\t' -v s="$t" '$2==s {print $1; exit}')
    [[ -n "${ip}" ]] || return 1
    printf '%s\n' "$ip"
}

# 统一输出标签：ip (SN)
tlabel() {
    local s; s=$(sn_by_ip "$1")
    if [[ -n "${s}" ]]; then printf '%s (%s)' "$1" "$s"; else printf '%s' "$1"; fi
}

# ---------------- SSH / SCP ----------------
ssh_base() {
    local -a a=(ssh -i "${SSH_KEY}" ${SSH_OPTS})
    if [[ -n "${FLEET_PASS}" ]]; then
        command -v sshpass >/dev/null || die "设置了 FLEET_PASS 但未安装 sshpass"
        a=(sshpass -p "${FLEET_PASS}" "${a[@]}")
    else
        a+=(-o BatchMode=yes)
    fi
    printf '%s\n' "${a[@]}"
}

ssh_run() {  # $1=ip $2=user 其余为远端命令
    local ip="$1" user="$2"; shift 2
    local -a cmd; mapfile -t cmd < <(ssh_base)
    [[ ${#cmd[@]} -gt 0 ]] || return 1
    "${cmd[@]}" -l "${user}" "${ip}" "$@"
}

scp_put() {  # $1=src $2=ip $3=user $4=dst
    local -a a=(scp -i "${SSH_KEY}" ${SSH_OPTS})
    if [[ -n "${FLEET_PASS}" ]]; then
        a=(sshpass -p "${FLEET_PASS}" "${a[@]}")
    else
        a+=(-o BatchMode=yes)
    fi
    "${a[@]}" "$1" "${3}@${2}:$4"
}

scp_get() {  # $1=ip $2=user $3=远端路径 $4=本地路径
    local -a a=(scp -i "${SSH_KEY}" ${SSH_OPTS})
    if [[ -n "${FLEET_PASS}" ]]; then
        a=(sshpass -p "${FLEET_PASS}" "${a[@]}")
    else
        a+=(-o BatchMode=yes)
    fi
    "${a[@]}" "${2}@${1}:$3" "$4"
}

# 以 root 执行远端脚本（脚本通过 base64 传输，避免多层引号问题）
run_root() {  # $1=ip $2=user $3=脚本内容
    local ip="$1" user="$2" script="$3" b64
    b64=$(printf '%s' "${script}" | base64 -w0)
    if [[ "${user}" == "root" ]]; then
        ssh_run "${ip}" "${user}" "echo ${b64} | base64 -d | bash"
    elif [[ -n "${FLEET_PASS}" ]]; then
        ssh_run "${ip}" "${user}" \
            "echo '${FLEET_PASS}' | sudo -S -p '' bash -c 'echo ${b64} | base64 -d | bash'"
    else
        ssh_run "${ip}" "${user}" "echo ${b64} | base64 -d | sudo bash"
    fi
}

# ---------------- 配置渲染 ----------------
render_config() {  # $1=sn $2=输出文件
    local sn="$1" out="$2"
    [[ -f "${TEMPLATE}" ]] || die "模板不存在: ${TEMPLATE}"
    command -v python3 >/dev/null || die "需要 python3 渲染配置"
    local ips="${SERVER_IPS:-${SERVER_IP}}"
    python3 - "${TEMPLATE}" "${out}" "${sn}" "${SERVER_IP}" "${ips}" \
              "${HEARTBEAT_PORT_BASE}" "${STREAM_PORT_BASE}" "${STREAM_PORT_STRIDE}" <<'PY'
import json, re, sys
tpl, out, sn, server_ip, server_ips, hb_base, pbase, stride = sys.argv[1:9]
hb_base, pbase, stride = int(hb_base), int(pbase), int(stride)

cfg = json.load(open(tpl, encoding='utf-8'))
m = re.search(r'(\d+)\s*$', sn)
n = max(1, int(m.group(1)) if m else 1)

# 顶层 network：程序真正读取的字段
cfg.setdefault('heartbeat', {})
cfg['heartbeat']['device_id'] = sn
cfg['heartbeat']['port'] = hb_base + n

net = cfg.setdefault('network', {})
# 多目标：逗号分隔 → 去空/去重；主地址始终排在首位
targets = [s.strip() for s in server_ips.split(',') if s.strip()]
if server_ip and server_ip not in targets:
    targets.insert(0, server_ip)
net['servers'] = targets
net['server_ip'] = targets[0] if targets else server_ip
net['port_base'] = pbase + (n - 1) * stride
net['port_stride'] = stride

# 清理旧脚本误写的无效字段（程序不读，留着只会误导现场）
for ch in cfg.get('channels', []):
    chnet = ch.setdefault('network', {})
    chnet.pop('server_port', None)
    chnet.pop('server_ip', None)

json.dump(cfg, open(out, 'w', encoding='utf-8'), ensure_ascii=False, indent=4)
open(out, 'a').write('\n')
print(f"  device_id={sn}  heartbeat={cfg['heartbeat']['port']}  "
      f"servers={','.join(net['servers'])}  port_base={net['port_base']} "
      f"(DVS {net['port_base']} / USB {net['port_base'] + 1})")
PY
}

# 健康检查：输出逐项结果，全部通过返回 0
make_health_script() {
    cat <<'EOF' | sed "s|__LOG_DIR__|${LOG_DIR}|g"
LOG_DIR=__LOG_DIR__
LOG=""
for f in "${LOG_DIR}/video_streamer.log" "${LOG_DIR}/video_streamer.1.log"; do
    [ -f "$f" ] && LOG="$f" && break
done
[ -z "$LOG" ] && LOG=$(ls -t "${LOG_DIR}"/*.log 2>/dev/null | head -1)

fail=0
pass() { echo "  OK   $1"; }
flop() { echo "  FAIL $1"; fail=1; }

# 1) 服务状态
systemctl is-active --quiet video_pipeline && pass "systemd active" || flop "systemd 未处于 active"

# 2) 双路都已启动（缺一不可）
# 只在进程刚启动（<10min）时校验启动标记；长期运行后标记可能已被日志轮转冲掉，
# 此时靠下面的 stats 新鲜度与带宽检查判活，避免误报
since=$(date -d "$(systemctl show -p ActiveEnterTimestamp --value video_pipeline 2>/dev/null)" +%s 2>/dev/null || echo 0)
if [ "${since:-0}" -gt 0 ] && [ $(( $(date +%s) - since )) -lt 600 ]; then
    if grep -q "All 2 channel(s) running" "$LOG" 2>/dev/null; then
        pass "双路启动完成"
    else
        flop "近期启动但日志无 'All 2 channel(s) running'（可能只有一路起来）"
    fi
else
    pass "启动标记检查跳过（进程已运行 >10min）"
fi

# 3) 最新 stats 行的时间新鲜度 + 指标
now=$(date +%s)
last_line() { tac "$LOG" 2>/dev/null | grep -m1 "$1"; }
stats_age() {  # 输出距今年龄（秒），解析失败输出 -1
    local ts
    ts=$(printf '%s' "$1" | sed -n 's/^\[\([0-9-]* [0-9:]*\)\..*/\1/p')
    if [ -z "$ts" ]; then echo -1; return; fi
    echo $(( now - $(date -d "$ts" +%s) ))
}

dvs_line=$(last_line "\[dvs_camera\] DVS stats")
usb_line=$(last_line "\[usb_camera\] GST stats")

if [ -z "$dvs_line" ]; then
    flop "DVS: 无 stats 日志"
else
    age=$(stats_age "$dvs_line")
    if [ "$age" -ge 0 ] && [ "$age" -le 15 ]; then pass "DVS stats ${age}s 前"; else flop "DVS stats 异常（age=${age}s）"; fi
fi
if [ -z "$usb_line" ]; then
    flop "USB: 无 stats 日志"
else
    age=$(stats_age "$usb_line")
    if [ "$age" -ge 0 ] && [ "$age" -le 15 ]; then pass "USB stats ${age}s 前"; else flop "USB stats 异常（age=${age}s）"; fi
fi

# 4) 丢帧与积压（仅 DVS 有该字段）
dropped=$(printf '%s' "$dvs_line" | sed -n 's/.*dropped=\([0-9]*\).*/\1/p')
backlog=$(printf '%s' "$dvs_line" | sed -n 's/.*backlog=\([0-9]*\).*/\1/p')
if [ -n "$dropped" ] && [ "$dropped" -eq 0 ]; then pass "dropped=0"; else echo "  FAIL dropped=${dropped:-?}"; fail=1; fi
if [ -n "$backlog" ] && [ "$backlog" -lt 1000000 ]; then pass "backlog=${backlog} ev"; else echo "  WARN backlog=${backlog:-?} ev 偏大"; fi

# 5) 推流带宽（两路都要在发）
# 注意：日志在被并发写入时可能读到"半行"，因此从最近若干行里取第一个能解析出的数值
for ch in dvs_camera usb_camera; do
    mbps=$(tac "$LOG" 2>/dev/null | grep "\[$ch\] GST stats" \
           | grep -oE '\([0-9.]+ Mbps\)' | head -n1 | grep -oE '[0-9.]+')
    if [ -n "$mbps" ] && awk -v m="$mbps" 'BEGIN{exit !(m>0)}'; then
        pass "$ch 推流 ${mbps} Mbps"
    else
        echo "  FAIL $ch 无有效推流带宽"; fail=1
    fi
done

# 6) 最近错误（白名单：启动时的 HDR 同步降级为已知良性）
err=$(tail -n 400 "$LOG" 2>/dev/null | grep "\[error\]" | grep -v "MPP_ENC_GET_HDR_SYNC" | tail -n 3)
if [ -z "$err" ]; then pass "近期无 error"; else echo "  FAIL 近期 error:"; printf '%s\n' "$err" | sed 's/^/        /'; fail=1; fi

exit $fail
EOF
}

# ---------------- 单机操作 ----------------
# 登录用户优先级：命令行 --user > 清单第 4 列 > deploy.conf 的 BOARD_USER
user_of() {
    if [[ -n "${OPT_USER}" ]]; then printf '%s\n' "${OPT_USER}"; return; fi
    local u; u=$(inv_field "$1" 4)
    printf '%s\n' "${u:-${BOARD_USER}}"
}
sn_of()   { local s; s=$(inv_field "$1" 2); echo "${s}"; }

wait_health() {  # $1=ip $2=user $3=重试秒数
    local ip="$1" user="$2" limit="${3:-60}" waited=0
    local script; script=$(make_health_script)
    while :; do
        if run_root "${ip}" "${user}" "${script}"; then
            return 0
        fi
        (( waited >= limit )) && return 1
        sleep 3; waited=$((waited + 3))
    done
}

status_one() {  # $1=ip
    local ip="$1" user; user=$(user_of "${ip}")
    local script
    script=$(cat <<'EOF'
V=$(cat /opt/video_pipeline/VERSION 2>/dev/null || echo "-")
A=$(systemctl is-active video_pipeline 2>/dev/null || echo inactive)
U=$(systemctl show -p ActiveEnterTimestamp --value video_pipeline 2>/dev/null)
LOG=__LOG_DIR__/video_streamer.log
LAST=$(tac "$LOG" 2>/dev/null | grep -m1 "DVS stats" | sed -n 's/^\[\([^]]*\)\].*/\1/p')
CMA=$(awk '/CmaFree/{print $2}' /proc/meminfo)
printf 'ver=%s active=%s since=%s last_stats=%s cma_free=%sKB\n' "$V" "$A" "${U:- -}" "${LAST:--}" "$CMA"
EOF
)
    script=${script//__LOG_DIR__/${LOG_DIR}}
    local sn; sn=$(sn_of "${ip}")
    printf '%-16s %-8s ' "${ip}" "${sn:--}"
    # 不吞掉 ssh 报错：认证/网络失败时把最后一行原因带出来，便于判断是密码还是 key 的问题
    local out
    if ! out=$(ssh_run "${ip}" "${user}" "$script" 2>&1); then
        echo "UNREACHABLE"
        [[ -n "${out}" ]] && printf '    %s\n' "$(printf '%s\n' "${out}" | tail -n1)"
        return
    fi
    printf '%s\n' "${out}"
}

# ---------------- 目标选择 ----------------
TARGET_MODE=""
TARGET_GROUP=""
TARGET_IPS=()
OPT_DRY_RUN=false
OPT_FOLLOW=false
OPT_IP=""; OPT_GW=""; OPT_DNS=""; OPT_IFACE=""; OPT_YES=false

collect_targets() {
    local -a out=()
    case "${TARGET_MODE}" in
        all)   mapfile -t out < <(inv_all_ips) ;;
        group) mapfile -t out < <(inv_rows | awk -F'\t' -v g="${TARGET_GROUP}" '$3==g {print $1}') ;;
        ip)    out=("${TARGET_IPS[@]}") ;;
    esac
    printf '%s\n' "${out[@]}" | awk 'NF && !seen[$0]++'
}

# 在主 shell 里装载目标列表：为空时直接退出（collect_targets 在子 shell 中执行，
# 里面的 die 只会终止取出数据的那个进程）
TARGET_LIST=()
load_targets() {
    local -a raw=() ips=()
    mapfile -t raw < <(collect_targets)
    [[ ${#raw[@]} -eq 0 ]] && die "没有匹配的目标（先用 add 添加板卡）"
    local t ip
    for t in "${raw[@]}"; do
        if ! ip=$(resolve_ip "${t}"); then
            die "无法解析目标 '${t}'：不是合法 IP，也不在清单中"
        fi
        ips+=("${ip}")
    done
    # 去重：SN 和 IP 指向同一台时只保留一次
    mapfile -t TARGET_LIST < <(printf '%s\n' "${ips[@]}" | awk 'NF && !seen[$0]++')
    return 0
}

run_parallel() {  # $1=函数名，其余为目标 IP
    local fn="$1"; shift
    local -a ips=("$@")
    local tmp rc=0 n=${PARALLEL}
    tmp=$(mktemp -d)
    for ip in "${ips[@]}"; do
        ( "${fn}" "${ip}" > "${tmp}/${ip}.log" 2>&1; echo $? > "${tmp}/${ip}.rc" ) &
        while (( $(jobs -rp | wc -l) >= n )); do wait -n; done
    done
    wait
    echo ""
    echo "================================================"
    printf '%-16s %-9s %s\n' "IP" "SN" "结果"
    echo "------------------------------------------------"
    for ip in "${ips[@]}"; do
        local r; r=$(cat "${tmp}/${ip}.rc" 2>/dev/null || echo 255)
        if [[ "${r}" == "0" ]]; then
            printf '%-16s %-9s %s\n' "${ip}" "$(sn_of "${ip}")" "${C_OK}OK${C_END}"
        else
            printf '%-16s %-9s %s\n' "${ip}" "$(sn_of "${ip}")" "${C_ERR}FAILED${C_END}"
            printf '%s\n' "${C_DIM}--- ${ip} 日志 ---${C_END}"
            tail -n 12 "${tmp}/${ip}.log" | sed 's/^/  /'
            rc=1
        fi
    done
    echo "================================================"
    rm -rf "${tmp}"
    return ${rc}
}

# ---------------- 命令 ----------------
cmd_init() {
    inv_ensure
    if [[ ! -f "${CONF_FILE}" ]]; then
        cat > "${CONF_FILE}" <<EOF
# deploy.sh 本地配置（勿提交到代码库）
SERVER_IP=${SERVER_IP}
BOARD_USER=firefly
# FLEET_PASS=板卡密码            # 已配置 SSH key 时留空
# SSH_KEY=~/.ssh/id_ed25519
PARALLEL=4
EOF
        info "已生成 ${CONF_FILE}"
    fi
    [[ -f "${INVENTORY}" ]] || inv_ensure
    info "清单: ${INVENTORY}"
}

cmd_list() {
    inv_ensure
    local rows; rows=$(inv_rows)
    if [[ -z "${rows}" ]]; then
        info "清单为空，用 add 添加板卡"
        return 0
    fi
    printf '%-16s %-9s %-10s %-10s %-16s %s\n' "IP" "SN" "分组" "用户" "heartbeat" "推流端口"
    echo "-------------------------------------------------------------------------------"
    while IFS=$'\t' read -r ip sn group user note; do
        local n hb pb
        n=$(sn_index "${sn}" "${ip}")
        hb=$((HEARTBEAT_PORT_BASE + n))
        pb=$((STREAM_PORT_BASE + (n - 1) * STREAM_PORT_STRIDE))
        printf '%-16s %-9s %-10s %-10s %-16s %s\n' \
            "${ip}" "${sn:--}" "${group:--}" "${user:--}" "${hb}" "${pb}/$((pb + 1)) ${note:+(${note})}"
    done <<< "${rows}"
}

cmd_add() {
    local ip="${TARGET_IPS[0]:-}"
    [[ -n "${ip}" ]] || die "用法: deploy.sh add <ip> [--sn SN0001] [--group lab] [--user firefly] [--note xxx]"
    is_ip "${ip}" || die "add 需要板卡 IP（SN 请用 --sn 指定）: ${ip}"
    inv_add "${ip}" "${OPT_SN}" "${TARGET_GROUP:-default}" "${OPT_USER:-${BOARD_USER}}" "${OPT_NOTE}"
}

cmd_render() {
    [[ -n "${TARGET_IPS[0]:-}" ]] || die "用法: deploy.sh render <ip|SN> [--out file]"
    local ip; ip=$(resolve_ip "${TARGET_IPS[0]}") || die "无法解析目标: ${TARGET_IPS[0]}（不是 IP，也不在清单 SN 列中）"
    local sn; sn=$(sn_of "${ip}")
    [[ -n "${sn}" ]] || die "$(tlabel "${ip}") 在清单中没有 SN，请先 add --sn"
    local out="${OPT_OUT:-/tmp/config_${sn}.json}"
    info "渲染 $(tlabel "${ip}") -> ${out}"
    render_config "${sn}" "${out}" || die "渲染失败"
    ok "已生成 ${out}"
}

cmd_healthcheck() {
    load_targets; local -a ips=("${TARGET_LIST[@]}")
    run_parallel health_one "${ips[@]}"
}

health_one() {
    local ip="$1" user; user=$(user_of "${ip}")
    echo "--- $(tlabel "${ip}") ---"
    wait_health "${ip}" "${user}" 0
}

cmd_status() {
    load_targets; local -a ips=("${TARGET_LIST[@]}")
    printf '%-16s %-9s %s\n' "IP" "SN" "状态"
    echo "-------------------------------------------------------------------------------"
    for ip in "${ips[@]}"; do status_one "${ip}"; done
}

cmd_logs() {
    [[ -n "${TARGET_IPS[0]:-}" ]] || die "用法: deploy.sh logs <ip|SN> [-f]"
    local ip; ip=$(resolve_ip "${TARGET_IPS[0]}") || die "无法解析目标: ${TARGET_IPS[0]}（不是 IP，也不在清单 SN 列中）"
    local user; user=$(user_of "${ip}")
    info "日志: $(tlabel "${ip}")"
    local script="tail -n 100 ${LOG_DIR}/video_streamer.log 2>/dev/null || ls -l ${LOG_DIR}"
    if ${OPT_FOLLOW}; then
        local -a c; mapfile -t c < <(ssh_base)
        [[ ${#c[@]} -gt 0 ]] || return 1
        "${c[@]}" -t -l "${user}" "${ip}" "tail -f ${LOG_DIR}/video_streamer.log"
    else
        ssh_run "${ip}" "${user}" "${script}"
    fi
}

fetch_one() {  # $1=ip
    local ip="$1" user dest stamp; user=$(user_of "${ip}"); local tag; tag=$(tlabel "${ip}")
    dest="${OPT_DEST}/$(sn_of "${ip}" || true)"
    [[ -z "${dest}" || "${dest}" == "/" ]] && dest="${OPT_DEST}/${ip}"
    stamp=$(date +%Y%m%d_%H%M%S)
    [[ -d "${dest}" ]] || mkdir -p "${dest}" || { bad "${tag}: 无法创建 ${dest}"; return 1; }

    local tar_remote="/tmp/.vp_logs_${stamp}.tar.gz" tar_local="${dest}/logs_${stamp}.tar.gz"
    # 远端打成一个包，避免多次往返；软链/权限问题一律容忍
    if ! run_root "${ip}" "${user}" "set -e
mkdir -p ${LOG_DIR}
tar -czf ${tar_remote} -C ${LOG_DIR} . 2>/dev/null
chmod 644 ${tar_remote}"; then
        bad "${tag}: 远端打包日志失败"
        return 1
    fi
    if ! scp_get "${ip}" "${user}" "${tar_remote}" "${tar_local}" >/dev/null 2>&1; then
        bad "${tag}: 下载日志失败"
        run_root "${ip}" "${user}" "rm -f ${tar_remote}" >/dev/null 2>&1 || true
        return 1
    fi
    run_root "${ip}" "${user}" "rm -f ${tar_remote}" >/dev/null 2>&1 || true
    mkdir -p "${dest}/logs"
    tar -xzf "${tar_local}" -C "${dest}/logs" 2>/dev/null || true
    ok "${tag}: 日志已保存到 ${dest}/logs"
}

cmd_fetch_logs() {
    load_targets; local -a ips=("${TARGET_LIST[@]}")
    OPT_DEST="${OPT_DEST:-${PROJECT_DIR}/build/logs_collected}"
    info "收集日志: ${#ips[@]} 台 -> ${OPT_DEST}"
    run_parallel fetch_one "${ips[@]}"
}

cmd_config() {  # 改远端 config.json 的某个字段（可选重启）
    [[ -n "${OPT_PATH}" ]] || die "用法: deploy.sh config <ip> --path heartbeat.port --value 5005 [--no-restart]"
    [[ -n "${OPT_VALUE}" || "${OPT_VALUE_SET}" == true ]] || die "缺少 --value（可用 --value '' 写入空串，如清空 server_ip2）"
    load_targets; local -a ips=("${TARGET_LIST[@]}")
    if [[ ${#ips[@]} -gt 1 && -z "${OPT_PATH%%channels*}" ]]; then
        warn "channels 字段在多台上会写成同一个值，确认无误再继续"
    fi
    for ip in "${ips[@]}"; do
        local user; user=$(user_of "${ip}"); local tag; tag=$(tlabel "${ip}")
        local restart="systemctl restart ${SERVICE}"
        ${OPT_NO_RESTART} && restart="true"
        if ${OPT_DRY_RUN}; then
            info "[dry-run] ${tag}: ${OPT_PATH} = ${OPT_VALUE}$(${OPT_NO_RESTART} && echo ' (不重启)')"
            continue
        fi
        if run_root "${ip}" "${user}" "set -e
CFG=${INSTALL_DIR}/config.json
[ -f \"\$CFG\" ] || { echo 'NO_CONFIG'; exit 2; }
cp -p \"\$CFG\" \"\$CFG.bak.\$(date +%Y%m%d%H%M%S)\"
python3 - \"\$CFG\" '${OPT_PATH}' '${OPT_VALUE}' <<'PY'
import json, re, sys
cfgfile, path, raw = sys.argv[1], sys.argv[2], sys.argv[3]
cfg = json.load(open(cfgfile, encoding='utf-8'))
def val(s):
    for f in (int, float):
        try: return f(s)
        except ValueError: pass
    if s in ('true','false'): return s == 'true'
    if s == 'null': return None
    return s
cur = cfg
toks = re.findall(r'[^.\[\]]+|\[[^\]]*\]', path)
for i, t in enumerate(toks):
    last = i == len(toks) - 1
    if t.startswith('['):
        key = t[1:-1]
        if isinstance(cur, list):
            idx = 0 if key == '' else None
            for j, it in enumerate(cur):
                if isinstance(it, dict) and (it.get('name') == key or it.get('id') == key):
                    idx = j; break
            if idx is None:
                try: idx = int(key)
                except ValueError: sys.exit('bad index: ' + key)
            if last: cur[idx] = val(raw)
            else: cur = cur[idx]
        else:
            sys.exit('not a list: ' + t)
    else:
        if last: cur[t] = val(raw)
        else:
            if t not in cur:
                cur[t] = [] if i + 1 < len(toks) and toks[i+1].startswith('[') else {}
            cur = cur[t]
json.dump(cfg, open(cfgfile, 'w', encoding='utf-8'), ensure_ascii=False, indent=4)
open(cfgfile, 'a').write('\n')
print('  已更新', path)
PY
python3 -c 'import json,sys;json.load(open(sys.argv[1]))' \"\$CFG\""; then
            ok "${tag}: ${OPT_PATH} = ${OPT_VALUE}"
            run_root "${ip}" "${user}" "${restart}" >/dev/null 2>&1 || warn "${tag}: 重启失败"
        else
            bad "${tag}: 修改失败（已备份 .bak.<时间戳>）"
        fi
    done
}

cmd_net() {  # 改远端 netplan 的静态 IP / 网关 / DNS（带自动回滚守卫）
    [[ -n "${OPT_IP}" ]] || die "用法: deploy.sh net <ip> --ip 10.88.103.131/24 --gw 10.88.103.1 [--dns 8.8.8.8,114.114.114.114] [--iface eth0] [--yes]"
    [[ "${OPT_IP}" =~ ^([0-9]{1,3}\.){3}[0-9]{1,3}/[0-9]{1,2}$ ]] || die "--ip 必须带掩码，例如 10.88.103.131/24"
    [[ "${OPT_GW}" =~ ^([0-9]{1,3}\.){3}[0-9]{1,3}$ ]] || die "--gw 不合法: ${OPT_GW:-<空>}"
    local iface="${OPT_IFACE:-eth0}"
    local dns_csv="${OPT_DNS:-114.114.114.114,8.8.8.8}"
    [[ "${dns_csv}" =~ ^[0-9.,[:space:]]+$ ]] || die "--dns 只允许 IP 与逗号"
    dns_csv=$(printf '%s' "${dns_csv}" | sed 's/[[:space:]]*,[[:space:]]*/, /g')

    load_targets; local -a ips=("${TARGET_LIST[@]}")
    [[ ${#ips[@]} -eq 1 ]] || die "net 一次只能改一台（批量改 IP 会全部失联）"
    local ip="${ips[0]}" user; user=$(user_of "${ip}"); local tag; tag=$(tlabel "${ip}")
    info "目标: ${tag} -> ${OPT_IP}  网关 ${OPT_GW}  网卡 ${iface}  DNS [${dns_csv}]"

    if ${OPT_DRY_RUN}; then
        info "[dry-run] 备份 /etc/netplan/01-netcfg.yaml 后写入新配置并 netplan apply"
        return 0
    fi
    if ! ${OPT_YES}; then
        [[ -t 0 ]] || die "非交互环境请加 --yes"
        local ans; read -r -p "确认修改 ${ip} 的网络配置？(yes/N) " ans
        [[ "${ans}" == "yes" ]] || die "已取消"
    fi
    [[ "${OPT_IP%%/*}" != "${ip}" ]] && warn "IP 已变更：应用后 ${ip} 不可达，请改用 ${OPT_IP%%/*}"

    local script
    script=$(cat <<RS
set -e
IFACE="${iface}"
CIDR="${OPT_IP}"
GW="${OPT_GW}"
NP=/etc/netplan/01-netcfg.yaml
ip link show "\${IFACE}" >/dev/null 2>&1 || { echo "NO_IFACE"; exit 4; }
[ -f "\${NP}" ] || { echo "NO_NETPLAN"; exit 5; }
BAK="\${NP}.bak.\$(date +%Y%m%d%H%M%S)"
cp -p "\${NP}" "\${BAK}"
cat > "\${NP}" <<YAML
network:
  version: 2
  renderer: networkd
  ethernets:
    \${IFACE}:
      dhcp4: no
      addresses:
        - \${CIDR}
      routes:
        - to: default
          via: \${GW}
      nameservers:
        addresses: [${dns_csv}]
YAML
chmod 600 "\${NP}"
if ! netplan generate; then
  cp -p "\${BAK}" "\${NP}"
  echo "GENERATE_FAILED"
  exit 3
fi
cat > /usr/local/sbin/netplan-guard.sh <<GUARD
#!/bin/bash
sleep 120
if ! ip -4 -o addr show \${IFACE} | grep -q "\${CIDR%/*}"; then
  cp -p "\${BAK}" "\${NP}"
  netplan apply
  logger -t netplan-guard "new IP \${CIDR} not up, rolled back"
fi
GUARD
chmod +x /usr/local/sbin/netplan-guard.sh
setsid nohup /usr/local/sbin/netplan-guard.sh >/tmp/netplan-guard.log 2>&1 &
setsid nohup bash -c "sleep 1; netplan apply" >/tmp/netplan-apply.log 2>&1 &
echo "APPLIED"
RS
)
    local out
    out=$(run_root "${ip}" "${user}" "${script}" 2>&1) || true
    case "${out}" in
        *APPLIED*)         ok "${tag}: 已写入并应用（120s 内新 IP 未生效会自动回滚）" ;;
        *NO_IFACE*)        bad "${tag}: 网卡 ${iface} 不存在" ;;
        *NO_NETPLAN*)      bad "${tag}: /etc/netplan/01-netcfg.yaml 不存在" ;;
        *GENERATE_FAILED*) bad "${tag}: 配置校验失败，已还原原文件" ;;
        *)                 bad "${tag}: 执行失败: ${out}" ;;
    esac
}

cmd_servers() {  # 本地修改 build/config.json 的推流目标（1~3 个 IP）
    local file="${OPT_OUT:-${BUILD_DIR}/config.json}"
    [[ -f "${file}" ]] || die "配置文件不存在: ${file}"

    # 不带 IP 参数 → 只显示当前目标
    if [[ ${#TARGET_IPS[@]} -eq 0 ]]; then
        python3 - "$file" <<'PY'
import json, sys
cfg = json.load(open(sys.argv[1], encoding='utf-8'))
net = cfg.get('network', {})
servers = net.get('servers') or [net.get('server_ip', '')]
print(f"当前目标 ({len([s for s in servers if s])} 个): {', '.join(s for s in servers if s)}")
PY
        return 0
    fi

    [[ ${#TARGET_IPS[@]} -le 3 ]] || die "最多支持 3 个 IP（当前 ${#TARGET_IPS[@]} 个）"
    local ip
    for ip in "${TARGET_IPS[@]}"; do
        [[ "${ip}" =~ ^([0-9]{1,3}\.){3}[0-9]{1,3}$ ]] || die "非法 IP: ${ip}"
    done

    if ${OPT_DRY_RUN}; then
        info "[dry-run] 将写入 ${file}: ${TARGET_IPS[*]}"
        return 0
    fi

    cp -p "${file}" "${file}.bak"
    python3 - "$file" "${TARGET_IPS[@]}" <<'PY'
import json, sys
path, ips = sys.argv[1], sys.argv[2:]
uniq = []
for ip in ips:
    if ip not in uniq:
        uniq.append(ip)
cfg = json.load(open(path, encoding='utf-8'))
net = cfg.setdefault('network', {})
net['servers'] = uniq
net['server_ip'] = uniq[0] if uniq else ''
net['server_ip2'] = uniq[1] if len(uniq) > 1 else ''
json.dump(cfg, open(path, 'w', encoding='utf-8'), ensure_ascii=False, indent=4)
open(path, 'a').write('\n')
print(f"  IP 数量: {len(uniq)}")
print(f"  servers    = {uniq}")
print(f"  server_ip  = {net['server_ip']}")
print(f"  server_ip2 = {net['server_ip2'] or '(空)'}")
PY
    ok "已更新 ${file}（备份: ${file}.bak）"
}

# ---------------- 参数解析 ----------------
OPT_SN=""; OPT_USER=""; OPT_NOTE=""; OPT_OUT=""
OPT_DEST=""; OPT_PATH=""; OPT_VALUE=""
OPT_NO_RESTART=false
OPT_VALUE_SET=false
cmd="${1:-}"; shift || true

while [[ $# -gt 0 ]]; do
    case "$1" in
        --all)        TARGET_MODE="all"; shift ;;
        --group)      TARGET_MODE="group"; TARGET_GROUP="$2"; shift 2 ;;
        --parallel)   PARALLEL="$2"; shift 2 ;;
        --sn)         OPT_SN="$2"; shift 2 ;;
        --user)       OPT_USER="$2"; shift 2 ;;
        --pass)       FLEET_PASS="$2"
                      command -v sshpass >/dev/null || die "--pass 需要本机安装 sshpass（sudo apt install sshpass）"
                      shift 2 ;;
        --note)       OPT_NOTE="$2"; shift 2 ;;
        --out)        OPT_OUT="$2"; shift 2 ;;
        --dest)       OPT_DEST="$2"; shift 2 ;;
        --path)       OPT_PATH="$2"; shift 2 ;;
        --value)      OPT_VALUE="$2"; OPT_VALUE_SET=true; shift 2 ;;
        --ip)         OPT_IP="$2"; shift 2 ;;
        --gw)         OPT_GW="$2"; shift 2 ;;
        --dns)        OPT_DNS="$2"; shift 2 ;;
        --iface)      OPT_IFACE="$2"; shift 2 ;;
        --yes|-y)     OPT_YES=true; shift ;;
        --no-restart) OPT_NO_RESTART=true; shift ;;
        --dry-run)    OPT_DRY_RUN=true; shift ;;
        -f|--follow)  OPT_FOLLOW=true; shift ;;
        -h|--help)    usage; exit 0 ;;
        -*)           die "未知参数: $1" ;;
        *)            TARGET_IPS+=("$1"); [[ -z "${TARGET_MODE}" ]] && TARGET_MODE="ip"; shift ;;
    esac
done

case "${cmd}" in
    init)        cmd_init ;;
    add)         cmd_add ;;
    list)        cmd_list ;;
    render)      cmd_render ;;
    healthcheck) inv_ensure; cmd_healthcheck ;;
    status)      inv_ensure; cmd_status ;;
    logs)        cmd_logs ;;
    fetch-logs)  inv_ensure; cmd_fetch_logs ;;
    config)      inv_ensure; TARGET_MODE="${TARGET_MODE:-ip}"; cmd_config ;;
    net)         inv_ensure; TARGET_MODE="${TARGET_MODE:-ip}"; cmd_net ;;
    servers)     cmd_servers ;;
    ""|help|-h|--help) usage ;;
    *)           die "未知命令: ${cmd}（-h 查看用法）" ;;
esac
