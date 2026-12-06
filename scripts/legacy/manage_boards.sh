#!/bin/bash
# =====================================================================
# manage_boards.sh - RK3588 板卡批量部署与管理工具
#
# 功能：
#   1. 自动递增分配静态 IP（指定前3个网段 + 初始IP，后续自动递增）
#   2. 下发/读取 config.json 配置文件
#   3. 控制服务启动/停止/重启、实时查看日志、清除日志文件
#
# 连接方式：
#   ADB - 新板卡首次部署（USB 连接，无需网络/IP，适合出厂初始化）
#   SSH - 日常运维（通过网络 IP 连接，适合已部署板卡）
#
# 依赖：
#   sshpass        - SSH 模式必需（sudo apt install sshpass）
#   android-tools-adb - ADB 模式必需（sudo apt install android-tools-adb）
# 运行环境：Linux（开发用 RK3588 或 WSL）
#
# 用法：./manage_boards.sh help
# =====================================================================
set -uo pipefail

# ==================== 可编辑配置 ====================
# 注意：以下为默认值。推荐用 'set-start-ip' 命令动态配置，无需改脚本：
#         ./manage_boards.sh set-start-ip <起始IP> [网关]
#       外部配置文件 .boards_config 会覆盖以下默认值（启动时自动加载）
START_IP="192.168.1.100"         # 起始IP（第1台板卡分配此IP，后续自动 +1 递增）
GATEWAY="192.168.1.1"            # 网关
NETMASK_CIDR="24"                # 子网掩码 (CIDR)
DNS_SERVERS="8.8.8.8 114.114.114.114"
BOARD_USER="firefly"             # 板卡SSH用户名
BOARD_PASS="firefly"             # 板卡SSH密码
INSTALL_DIR="/opt/video_pipeline"
NET_INTERFACE="eth0"             # 网卡接口名（可用 ip link 查看）
RUNTIME_PKG=""                   # 运行时包路径（留空则自动查找 build/ 目录）
ADB_DEVICE=""                    # ADB设备序列号（留空自动选择第一个；多设备时用 adb-devices 查看）
ADB_SUDO=""                      # ADB shell 特权命令前缀（adb shell 默认 root 留空；需 sudo 则填 "sudo"）

# ---- 设备编号自动递增（每台板卡分配唯一编号，生成定制 config.json）----
DEVICE_ID_START=1                # 起始设备编号（第1台分配此编号，后续自动 +1 递增）
DEVICE_ID_PREFIX="SN"            # 设备ID前缀（生成 SN0001 / SN0002 ...）
DEVICE_ID_DIGITS=4               # 设备ID数字位数（零填充，如4 → 0001）
HEARTBEAT_PORT_BASE=5000         # 心跳端口基数（编号1→5000, 编号2→5001, 编号3→5002 ...）
USB_PORT_BASE=6000               # USB相机流端口基数（编号1→6000, 编号2→6001 ...）
DVS_PORT_BASE=7000               # DVS相机流端口基数（编号1→7000, 编号2→7001 ...）
PORT_STEP=1                      # 端口步长（三段千位独立互不干扰，步长1即可；5xxx段可容纳1000台板卡）

# ---- 流媒体服务器地址（部署前设定，写入每台板卡 config.json，服务器IP一般固定不变）----
SERVER_IP=""                     # 服务器IP（如 "10.88.103.137"；留空则不修改，使用 config.json 模板中的值）
# ===================================================

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
STATE_FILE="${SCRIPT_DIR}/.boards_state"
IDS_FILE="${SCRIPT_DIR}/.boards_ids"       # 设备编号状态文件（记录已分配编号和对应IP）
CONFIG_FILE="${SCRIPT_DIR}/.boards_config"   # 外部配置文件（set-start-ip 等命令写入，启动时自动加载）
SSH_OPTS="-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=10 -o LogLevel=ERROR"

# ==================== 加载外部配置（覆盖脚本默认值）====================
# 外部配置文件由 set-start-ip / set-gateway 等命令维护，避免每次修改脚本
# 文件格式：KEY=value（shell 兼容，可被 source 加载）
if [[ -f "$CONFIG_FILE" ]]; then
    # shellcheck disable=SC1090
    source "$CONFIG_FILE"
fi

# ==================== 颜色输出 ====================
RED='\033[0;31m'; GREEN='\033[0;32m'; YELLOW='\033[1;33m'; CYAN='\033[0;36m'; NC='\033[0m'
info()  { echo -e "${GREEN}[INFO]${NC} $*"; }
warn()  { echo -e "${YELLOW}[WARN]${NC} $*"; }
error() { echo -e "${RED}[ERROR]${NC} $*"; }
title() { echo -e "\n${CYAN}==== $* ====${NC}"; }

# ==================== 依赖检查 ====================
check_sshpass() {
    command -v sshpass &>/dev/null || { error "sshpass 未安装: sudo apt install sshpass"; exit 1; }
}
check_adb() {
    command -v adb &>/dev/null || { error "adb 未安装: sudo apt install android-tools-adb"; exit 1; }
}

# ==================== SSH 工具函数 ====================
# SSH 执行远程命令
ssh_exec() {
    local host="$1"; shift
    sshpass -p "$BOARD_PASS" ssh $SSH_OPTS "$BOARD_USER@$host" "$@"
}

# SCP 上传
scp_to() {
    local host="$1" local_path="$2" remote_path="$3"
    sshpass -p "$BOARD_PASS" scp $SSH_OPTS "$local_path" "$BOARD_USER@$host:$remote_path"
}

# SCP 下载
scp_from() {
    local host="$1" remote_path="$2" local_path="$3"
    sshpass -p "$BOARD_PASS" scp $SSH_OPTS "$BOARD_USER@$host:$remote_path" "$local_path"
}

# ==================== ADB 工具函数 ====================
# 获取第一个可用 ADB 设备序列号
adb_get_device() {
    local devs
    devs=$(adb devices 2>/dev/null | awk 'NR>1 && $2=="device" {print $1}')
    [[ -n "$devs" ]] && echo "$devs" | head -1 || echo ""
}

# 获取当前 ADB 设备（优先使用配置，否则自动选择）
adb_current_device() {
    local serial="${ADB_DEVICE:-$(adb_get_device)}"
    echo "$serial"
}

# ADB 执行远程命令
adb_exec() {
    local serial
    serial=$(adb_current_device)
    if [[ -z "$serial" ]]; then
        error "未发现 ADB 设备，请检查 USB 连接"
        return 1
    fi
    adb -s "$serial" shell "$@"
}

# ADB 上传（local_path → remote_path）
adb_push() {
    local serial
    serial=$(adb_current_device)
    if [[ -z "$serial" ]]; then
        error "未发现 ADB 设备，请检查 USB 连接"
        return 1
    fi
    local local_path="$1" remote_path="$2"
    adb -s "$serial" push "$local_path" "$remote_path"
}

# ADB 下载（remote_path → local_path）
adb_pull() {
    local serial
    serial=$(adb_current_device)
    if [[ -z "$serial" ]]; then
        error "未发现 ADB 设备，请检查 USB 连接"
        return 1
    fi
    local remote_path="$1" local_path="$2"
    adb -s "$serial" pull "$remote_path" "$local_path"
}

# ==================== 通用工具函数 ====================
# 查找运行时包
find_runtime_pkg() {
    if [[ -n "$RUNTIME_PKG" && -f "$RUNTIME_PKG" ]]; then echo "$RUNTIME_PKG"; return; fi
    local pkg
    pkg=$(ls -t "${PROJECT_DIR}"/build/video_pipeline_runtime_*.tar.gz 2>/dev/null | head -1)
    [[ -n "$pkg" ]] && echo "$pkg" || echo ""
}

# 从 START_IP 解析出网段前缀和起始最后一位
START_IP_PREFIX="${START_IP%.*}"      # 如 192.168.1
START_IP_LAST="${START_IP##*.}"        # 如 100

# 获取下一个可用IP（以 START_IP 为起点，已分配的最高IP +1，下界为 START_IP）
get_next_ip() {
    local highest=$((START_IP_LAST - 1))
    if [[ -f "$STATE_FILE" ]]; then
        while IFS= read -r ip; do
            [[ -z "$ip" ]] && continue
            if [[ "$ip" =~ ^${START_IP_PREFIX}\.([0-9]+)$ ]]; then
                local last=${BASH_REMATCH[1]}
                [[ $last -gt $highest ]] && highest=$last
            fi
        done < "$STATE_FILE"
    fi
    echo "${START_IP_PREFIX}.$((highest + 1))"
}

record_ip()    { echo "$1" >> "$STATE_FILE"; info "已记录板卡: $1"; }
is_assigned()  { [[ -f "$STATE_FILE" ]] && grep -qFx "$1" "$STATE_FILE"; }
get_all_ips()  { [[ -f "$STATE_FILE" ]] && grep -v '^$' "$STATE_FILE"; }

# ---- 设备编号管理 ----
# 编号格式：前缀 + 零填充数字，如 SN0001 / SN0002 ...
# 端口分配：编号N → 各端口 = 端口基数 + (N - 起始编号) * 端口步长

# 零填充编号数字（如 1 → 0001）
pad_id_num() {
    local n="$1"
    printf "%0${DEVICE_ID_DIGITS}d" "$n"
}

# 编号N → 设备ID字符串（如 SN0001）
make_device_id() {
    local n="$1"
    echo "${DEVICE_ID_PREFIX}$(pad_id_num "$n")"
}

# 获取下一个可用设备编号（以 DEVICE_ID_START 为起点，已分配最高编号 +1）
get_next_device_id() {
    local highest=$((DEVICE_ID_START - 1))
    if [[ -f "$IDS_FILE" ]]; then
        while IFS=' ' read -r num ip; do
            [[ -z "$num" ]] && continue
            [[ "$num" =~ ^[0-9]+$ ]] || continue
            [[ $num -gt $highest ]] && highest=$num
        done < "$IDS_FILE"
    fi
    echo $((highest + 1))
}

# 编号N → 心跳端口
heartbeat_port_for() {
    local n="$1"
    echo $((HEARTBEAT_PORT_BASE + (n - DEVICE_ID_START) * PORT_STEP))
}

# 编号N → USB相机流端口
usb_port_for() {
    local n="$1"
    echo $((USB_PORT_BASE + (n - DEVICE_ID_START) * PORT_STEP))
}

# 编号N → DVS相机流端口
dvs_port_for() {
    local n="$1"
    echo $((DVS_PORT_BASE + (n - DEVICE_ID_START) * PORT_STEP))
}

# 记录编号分配（格式：编号 IP）
record_id() {
    local num="$1" ip="$2"
    echo "$num $ip" >> "$IDS_FILE"
    info "已记录设备编号: $num → $(make_device_id "$num") @ $ip"
}

# 生成定制 config.json：根据设备编号修改 device_id 和三个端口
# 用法：generate_board_config <设备编号> <输出文件路径> [模板config.json路径]
generate_board_config() {
    local num="$1" out_file="$2" template="${3:-${PROJECT_DIR}/build/config.json}"
    [[ ! -f "$template" ]] && template="${PROJECT_DIR}/config.json"
    [[ ! -f "$template" ]] && { error "找不到 config.json 模板"; return 1; }

    local dev_id hb_port usb_port dvs_port
    dev_id=$(make_device_id "$num")
    hb_port=$(heartbeat_port_for "$num")
    usb_port=$(usb_port_for "$num")
    dvs_port=$(dvs_port_for "$num")

    # 用 python3 安全修改 JSON 字段（优先），否则用 sed 回退
    if command -v python3 &>/dev/null; then
        python3 - "$template" "$out_file" "$dev_id" "$hb_port" "$usb_port" "$dvs_port" "$SERVER_IP" << 'PYEOF'
import json, sys
src, dst, dev_id, hb_port, usb_port, dvs_port, server_ip = sys.argv[1:8]
with open(src, 'r') as f:
    cfg = json.load(f)
cfg['heartbeat']['device_id'] = dev_id
cfg['heartbeat']['port'] = int(hb_port)
# 修改 channels 数组中每个通道的 server_port 和 server_ip
for ch in cfg.get('channels', []):
    net = ch.get('network', {})
    if ch.get('name') == 'usb_camera':
        net['server_port'] = int(usb_port)
    elif ch.get('name') == 'dvs_camera':
        net['server_port'] = int(dvs_port)
    # 服务器IP（如已设置则覆盖）
    if server_ip:
        net['server_ip'] = server_ip
with open(dst, 'w') as f:
    json.dump(cfg, f, indent=4, ensure_ascii=False)
    f.write('\n')
PYEOF
    else
        # sed 回退方案（不够健壮，但无需 python3）
        local tmp_sed
        tmp_sed=$(mktemp)
        cp "$template" "$tmp_sed"
        sed -i "s/\"device_id\": *\"[^\"]*\"/\"device_id\": \"$dev_id\"/" "$tmp_sed"
        sed -i "0,/\"port\": *[0-9]*/s/\"port\": *[0-9]*/\"port\": $hb_port/" "$tmp_sed"
        if [[ -n "$SERVER_IP" ]]; then
            sed -i "s/\"server_ip\": *\"[^\"]*\"/\"server_ip\": \"$SERVER_IP\"/g" "$tmp_sed"
        fi
        cp "$tmp_sed" "$out_file"
        rm -f "$tmp_sed"
        warn "python3 不可用，使用 sed 修改（仅修改 device_id / heartbeat.port / server_ip）"
        warn "server_port 需手动确认或安装 python3"
    fi
    local msg="device_id=$dev_id heartbeat=$hb_port usb=$usb_port dvs=$dvs_port"
    [[ -n "$SERVER_IP" ]] && msg="$msg server_ip=$SERVER_IP"
    info "生成 config.json: $msg"
    return 0
}

# ==================== SSH 远程操作 ====================
# SSH：停止服务
ssh_stop() {
    local host="$1"
    ssh_exec "$host" "kill \$(cat ${INSTALL_DIR}/run.pid 2>/dev/null) 2>/dev/null" 2>/dev/null || true
    sleep 1
    ssh_exec "$host" "kill -9 \$(cat ${INSTALL_DIR}/run.pid 2>/dev/null) 2>/dev/null" 2>/dev/null || true
    ssh_exec "$host" "rm -f ${INSTALL_DIR}/run.pid" 2>/dev/null || true
}

# SSH：启动服务
ssh_start() {
    local host="$1"
    ssh_exec "$host" "mkdir -p ${INSTALL_DIR}/logs && cd ${INSTALL_DIR} && \
        nohup ./run.sh >> ${INSTALL_DIR}/logs/stdout.log 2>&1 & \
        echo \$! > ${INSTALL_DIR}/run.pid" 2>/dev/null
    sleep 1
    local pid
    pid=$(ssh_exec "$host" "cat ${INSTALL_DIR}/run.pid 2>/dev/null" 2>/dev/null)
    if [[ -n "$pid" ]] && ssh_exec "$host" "kill -0 $pid" 2>/dev/null; then
        info "服务已启动 (PID: $pid) @ $host"
    else
        warn "服务可能未正常启动 @ $host，请检查日志: $0 logs $host"
    fi
}

# SSH：部署运行时包
ssh_deploy_pkg() {
    local host="$1" pkg="$2"
    scp_to "$host" "$pkg" "/tmp/runtime.tar.gz" || { error "上传失败 @ $host"; return 1; }
    ssh_exec "$host" "sudo tar -xzf /tmp/runtime.tar.gz -C / && \
        sudo chown -R ${BOARD_USER}:${BOARD_USER} ${INSTALL_DIR} && \
        sudo chmod +x ${INSTALL_DIR}/video_pipeline ${INSTALL_DIR}/run.sh && \
        rm -f /tmp/runtime.tar.gz && \
        sudo cp ${INSTALL_DIR}/video_pipeline.service /etc/systemd/system/ && \
        sudo cp ${INSTALL_DIR}/99-usb-authorized.rules /etc/udev/rules.d/ && \
        sudo udevadm control --reload-rules && \
        sudo udevadm trigger --subsystem-match=usb --action=add 2>/dev/null || true && \
        sudo systemctl daemon-reload && \
        sudo systemctl enable video_pipeline.service" || { error "解压/安装失败 @ $host"; return 1; }
    return 0
}

# SSH：设置静态IP（通过netplan）
ssh_set_static_ip() {
    local host="$1" new_ip="$2"
    local tmp_netplan
    tmp_netplan=$(mktemp)
    cat > "$tmp_netplan" << EOF
network:
  version: 2
  renderer: networkd
  ethernets:
    ${NET_INTERFACE}:
      addresses:
        - ${new_ip}/${NETMASK_CIDR}
      gateway4: ${GATEWAY}
      nameservers:
        addresses: [${DNS_SERVERS}]
EOF
    scp_to "$host" "$tmp_netplan" "/tmp/01-static.yaml" || { rm -f "$tmp_netplan"; return 1; }
    rm -f "$tmp_netplan"
    # netplan apply 会切换IP导致SSH断开，返回非零是正常的
    ssh_exec "$host" "sudo cp /tmp/01-static.yaml /etc/netplan/01-static.yaml && \
        sudo chmod 600 /etc/netplan/01-static.yaml && sudo netplan apply" 2>/dev/null || true
    return 0
}

# ==================== ADB 远程操作 ====================
# ADB：停止服务
adb_stop() {
    adb_exec "kill \$(cat ${INSTALL_DIR}/run.pid 2>/dev/null) 2>/dev/null" 2>/dev/null || true
    sleep 1
    adb_exec "kill -9 \$(cat ${INSTALL_DIR}/run.pid 2>/dev/null) 2>/dev/null" 2>/dev/null || true
    adb_exec "rm -f ${INSTALL_DIR}/run.pid" 2>/dev/null || true
}

# ADB：启动服务
adb_start() {
    adb_exec "mkdir -p ${INSTALL_DIR}/logs && cd ${INSTALL_DIR} && \
        nohup ./run.sh >> ${INSTALL_DIR}/logs/stdout.log 2>&1 & \
        echo \$! > ${INSTALL_DIR}/run.pid" 2>/dev/null
    sleep 1
    local pid
    pid=$(adb_exec "cat ${INSTALL_DIR}/run.pid 2>/dev/null" 2>/dev/null)
    if [[ -n "$pid" ]] && adb_exec "kill -0 $pid" 2>/dev/null; then
        info "服务已启动 (PID: $pid) @ ADB设备"
    else
        warn "服务可能未正常启动 @ ADB设备，请检查日志: $0 adb-logs"
    fi
}

# ADB：部署运行时包
adb_deploy_pkg() {
    local pkg="$1"
    adb_push "$pkg" "/tmp/runtime.tar.gz" || { error "ADB 上传失败"; return 1; }
    adb_exec "${ADB_SUDO} tar -xzf /tmp/runtime.tar.gz -C / && \
        ${ADB_SUDO} chown -R ${BOARD_USER}:${BOARD_USER} ${INSTALL_DIR} && \
        ${ADB_SUDO} chmod +x ${INSTALL_DIR}/video_pipeline ${INSTALL_DIR}/run.sh && \
        rm -f /tmp/runtime.tar.gz && \
        ${ADB_SUDO} cp ${INSTALL_DIR}/video_pipeline.service /etc/systemd/system/ && \
        ${ADB_SUDO} cp ${INSTALL_DIR}/99-usb-authorized.rules /etc/udev/rules.d/ && \
        ${ADB_SUDO} udevadm control --reload-rules && \
        (${ADB_SUDO} udevadm trigger --subsystem-match=usb --action=add 2>/dev/null || true) && \
        ${ADB_SUDO} systemctl daemon-reload && \
        ${ADB_SUDO} systemctl enable video_pipeline.service" || { error "ADB 解压/安装失败"; return 1; }
    return 0
}

# ADB：设置静态IP（通过netplan）
# ADB 走 USB，netplan apply 不会断开 ADB 连接
adb_set_static_ip() {
    local new_ip="$1"
    local tmp_netplan
    tmp_netplan=$(mktemp)
    cat > "$tmp_netplan" << EOF
network:
  version: 2
  renderer: networkd
  ethernets:
    ${NET_INTERFACE}:
      addresses:
        - ${new_ip}/${NETMASK_CIDR}
      gateway4: ${GATEWAY}
      nameservers:
        addresses: [${DNS_SERVERS}]
EOF
    adb_push "$tmp_netplan" "/tmp/01-static.yaml" || { rm -f "$tmp_netplan"; return 1; }
    rm -f "$tmp_netplan"
    adb_exec "${ADB_SUDO} cp /tmp/01-static.yaml /etc/netplan/01-static.yaml && \
        ${ADB_SUDO} chmod 600 /etc/netplan/01-static.yaml && \
        ${ADB_SUDO} netplan apply" 2>/dev/null || true
    return 0
}

# ==================== 命令实现 ====================

cmd_init() {
    title "初始化状态文件"
    local need_create=false
    if [[ -f "$STATE_FILE" ]]; then
        warn "IP状态文件已存在: $STATE_FILE"
    else
        touch "$STATE_FILE"
        info "IP状态文件已创建: $STATE_FILE"
        need_create=true
    fi
    if [[ -f "$IDS_FILE" ]]; then
        warn "编号状态文件已存在: $IDS_FILE"
    else
        touch "$IDS_FILE"
        info "编号状态文件已创建: $IDS_FILE"
        need_create=true
    fi
    if [[ "$need_create" == false ]]; then
        warn "如需重新初始化，请先删除: rm $STATE_FILE $IDS_FILE && $0 init"
        return
    fi
    echo ""
    info "起始IP:     $START_IP"
    info "网关:       $GATEWAY"
    info "子网:       /$NETMASK_CIDR"
    info "起始编号:   $DEVICE_ID_START ($(make_device_id "$DEVICE_ID_START"))"
    info "端口基数:   heartbeat=$HEARTBEAT_PORT_BASE usb=$USB_PORT_BASE dvs=$DVS_PORT_BASE 步长=$PORT_STEP"
}

# IP 地址格式校验
validate_ip() {
    local ip="$1"
    [[ "$ip" =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]] || return 1
    local a b c d
    IFS='.' read -r a b c d <<< "$ip"
    [[ $a -ge 0 && $a -le 255 && $b -ge 0 && $b -le 255 \
       && $c -ge 0 && $c -le 255 && $d -ge 0 && $d -le 255 ]]
}

# 设置起始IP和网关（持久化到 .boards_config，无需修改脚本）
# 用法: set-start-ip <起始IP> [网关]
cmd_set_start_ip() {
    local start_ip="$1" gateway="${2:-}"
    if [[ -z "$start_ip" ]]; then
        error "用法: $0 set-start-ip <起始IP> [网关]"
        error "示例: $0 set-start-ip 192.168.1.100"
        error "      $0 set-start-ip 192.168.1.100 192.168.1.1"
        exit 1
    fi
    if ! validate_ip "$start_ip"; then
        error "起始IP格式无效: $start_ip"
        exit 1
    fi

    # 网关：未指定则从起始IP推导（前3段.1）
    if [[ -z "$gateway" ]]; then
        gateway="${start_ip%.*}.1"
        info "网关未指定，自动推导为: $gateway"
    else
        if ! validate_ip "$gateway"; then
            error "网关格式无效: $gateway"
            exit 1
        fi
    fi

    # 校验网关与起始IP是否在同一网段（前3段一致）
    local start_prefix="${start_ip%.*}"
    local gw_prefix="${gateway%.*}"
    if [[ "$start_prefix" != "$gw_prefix" ]]; then
        warn "起始IP($start_ip) 与网关($gateway) 不在同一网段，请确认是否正确"
        read -r -p "继续保存？[y/N] " ans
        [[ "$ans" =~ ^[Yy]$ ]] || { info "已取消"; exit 0; }
    fi

    # 写入外部配置文件（覆盖对应字段，保留其他字段）
    local tmp
    tmp=$(mktemp)
    # 先写入本次指定的字段
    echo "START_IP=\"$start_ip\"" >> "$tmp"
    echo "GATEWAY=\"$gateway\"" >> "$tmp"
    # 合并已有的其他字段（避免重复键）
    if [[ -f "$CONFIG_FILE" ]]; then
        while IFS='=' read -r k v; do
            [[ -z "$k" || "$k" == "START_IP" || "$k" == "GATEWAY" ]] && continue
            echo "$k=$v" >> "$tmp"
        done < "$CONFIG_FILE"
    fi
    mv "$tmp" "$CONFIG_FILE"

    # 同步更新当前进程变量（无需重新执行脚本即可立即生效）
    START_IP="$start_ip"
    GATEWAY="$gateway"
    START_IP_PREFIX="${START_IP%.*}"
    START_IP_LAST="${START_IP##*.}"

    title "起始IP与网关已更新"
    info "起始IP: $START_IP"
    info "网关:   $GATEWAY"
    info "网段:   $START_IP_PREFIX.0/$NETMASK_CIDR"
    info "配置文件: $CONFIG_FILE"
    echo ""
    info "下一个待分配IP: $(get_next_ip)"
    warn "如已部署过板卡，新起始IP不会影响已分配的IP（记录在 $STATE_FILE）"
    warn "如需重置IP分配记录: rm $STATE_FILE && $0 init"
}

# 设置设备起始编号（持久化，无需修改脚本）
# 用法: set-device-id <起始编号>
#       set-device-id 1     - 第1台分配编号1 → SN0001
#       set-device-id 101   - 第1台分配编号101 → SN0101
cmd_set_device_id() {
    local start_id="$1"
    [[ -z "$start_id" ]] && {
        error "用法: $0 set-device-id <起始编号>"
        error "示例: $0 set-device-id 1      # 第1台分配 SN0001"
        error "      $0 set-device-id 101    # 第1台分配 SN0101"
        exit 1
    }
    # 校验是正整数
    [[ "$start_id" =~ ^[0-9]+$ ]] || { error "起始编号必须是正整数: $start_id"; exit 1; }
    [[ "$start_id" -ge 1 ]] || { error "起始编号必须 ≥ 1"; exit 1; }

    # 写入配置文件（覆盖/新增 DEVICE_ID_START，保留其他字段）
    local tmp
    tmp=$(mktemp)
    echo "DEVICE_ID_START=$start_id" > "$tmp"
    if [[ -f "$CONFIG_FILE" ]]; then
        while IFS='=' read -r k v; do
            [[ -z "$k" || "$k" == "DEVICE_ID_START" ]] && continue
            echo "$k=$v" >> "$tmp"
        done < "$CONFIG_FILE"
    fi
    mv "$tmp" "$CONFIG_FILE"
    DEVICE_ID_START="$start_id"

    title "设备起始编号已设置"
    info "起始编号: $DEVICE_ID_START"
    info "第1台板卡: $(make_device_id "$DEVICE_ID_START")"
    info "端口分配: heartbeat=$(heartbeat_port_for "$DEVICE_ID_START") usb=$(usb_port_for "$DEVICE_ID_START") dvs=$(dvs_port_for "$DEVICE_ID_START")"
    echo ""
    info "下一个待分配编号: $(get_next_device_id) ($(make_device_id "$(get_next_device_id)"))"
    warn "如已部署过板卡，新起始编号不影响已分配的编号（记录在 $IDS_FILE）"
    warn "如需重置编号分配记录: rm $IDS_FILE"
}

# 设置流媒体服务器IP（持久化，写入每台板卡 config.json 的 channels[].network.server_ip）
# 用法: set-server-ip <服务器IP>
#       set-server-ip 10.88.103.137
#       set-server-ip auto            - 清除指定，使用 config.json 模板中的默认值
cmd_set_server_ip() {
    local ip="$1"
    if [[ -z "$ip" ]]; then
        error "用法: $0 set-server-ip <服务器IP>"
        error "示例: $0 set-server-ip 10.88.103.137"
        error "      $0 set-server-ip auto   # 清除，使用模板默认值"
        exit 1
    fi

    # auto 模式：清除 SERVER_IP 配置
    if [[ "$ip" == "auto" ]]; then
        if [[ -f "$CONFIG_FILE" ]]; then
            local tmp
            tmp=$(mktemp)
            grep -v '^SERVER_IP=' "$CONFIG_FILE" > "$tmp" 2>/dev/null || true
            mv "$tmp" "$CONFIG_FILE"
        fi
        SERVER_IP=""
        title "已清除服务器IP"
        info "生成 config.json 时将使用模板中的默认 server_ip 值"
        return
    fi

    # 校验IP格式
    if ! validate_ip "$ip"; then
        error "无效的IP地址: $ip"
        exit 1
    fi

    # 写入配置文件（覆盖/新增 SERVER_IP，保留其他字段）
    local tmp
    tmp=$(mktemp)
    echo "SERVER_IP=\"$ip\"" > "$tmp"
    if [[ -f "$CONFIG_FILE" ]]; then
        while IFS='=' read -r k v; do
            [[ -z "$k" || "$k" == "SERVER_IP" ]] && continue
            echo "$k=$v" >> "$tmp"
        done < "$CONFIG_FILE"
    fi
    mv "$tmp" "$CONFIG_FILE"
    SERVER_IP="$ip"

    title "服务器IP已设置"
    info "server_ip: $SERVER_IP"
    info "部署时将写入 config.json 的所有 channels[].network.server_ip 字段"
    echo ""
    info "查看配置: $0 config"
    info "清除设置: $0 set-server-ip auto"
}

# 设置运行时包路径（持久化，PC 上部署时指定运行时包存放位置）
# 用法: set-runtime-pkg <运行时包路径>
#       set-runtime-pkg auto    - 清除指定，恢复自动查找 build/ 目录
cmd_set_runtime_pkg() {
    local pkg_path="$1"
    if [[ -z "$pkg_path" ]]; then
        error "用法: $0 set-runtime-pkg <运行时包路径>"
        error "示例: $0 set-runtime-pkg /home/user/video_pipeline_runtime_aarch64.tar.gz"
        error "      $0 set-runtime-pkg auto   # 清除指定，恢复自动查找"
        exit 1
    fi

    # auto 模式：清除 RUNTIME_PKG 配置
    if [[ "$pkg_path" == "auto" ]]; then
        # 从配置文件中移除 RUNTIME_PKG 行
        if [[ -f "$CONFIG_FILE" ]]; then
            local tmp
            tmp=$(mktemp)
            grep -v '^RUNTIME_PKG=' "$CONFIG_FILE" > "$tmp" 2>/dev/null || true
            mv "$tmp" "$CONFIG_FILE"
        fi
        RUNTIME_PKG=""
        title "已清除运行时包路径"
        info "恢复为自动查找模式: ${PROJECT_DIR}/build/video_pipeline_runtime_*.tar.gz"
        # 显示自动查找结果
        local found
        found=$(find_runtime_pkg)
        if [[ -n "$found" ]]; then
            info "当前自动查找到: $found"
        else
            warn "未找到运行时包，请先从 RK3588 拷贝到 build/ 目录"
        fi
        return
    fi

    # 校验路径存在（支持相对路径转绝对路径）
    if [[ ! -f "$pkg_path" ]]; then
        # 尝试转绝对路径
        if [[ -f "$(pwd)/$pkg_path" ]]; then
            pkg_path="$(pwd)/$pkg_path"
        else
            error "文件不存在: $pkg_path"
            error "请确认运行时包路径正确（从 RK3588 拷贝过来的 *.tar.gz 文件）"
            exit 1
        fi
    fi
    # 转为绝对路径
    pkg_path="$(cd "$(dirname "$pkg_path")" && pwd)/$(basename "$pkg_path")"

    # 写入配置文件（覆盖/新增 RUNTIME_PKG 字段，保留其他字段）
    local tmp
    tmp=$(mktemp)
    echo "RUNTIME_PKG=\"$pkg_path\"" >> "$tmp"
    if [[ -f "$CONFIG_FILE" ]]; then
        while IFS='=' read -r k v; do
            [[ -z "$k" || "$k" == "RUNTIME_PKG" ]] && continue
            echo "$k=$v" >> "$tmp"
        done < "$CONFIG_FILE"
    fi
    mv "$tmp" "$CONFIG_FILE"

    RUNTIME_PKG="$pkg_path"
    title "运行时包路径已设置"
    info "路径: $RUNTIME_PKG"
    info "大小: $(du -h "$RUNTIME_PKG" | cut -f1)"
    info "配置文件: $CONFIG_FILE"
    warn "后续 provision/deploy 将使用此路径，无需重新指定"
}

# 查看当前配置
cmd_config() {
    title "当前配置"
    echo "  --- 网络 ---"
    echo "  起始IP:        $START_IP"
    echo "  网关:          $GATEWAY"
    echo "  子网掩码:      /$NETMASK_CIDR"
    echo "  DNS:           $DNS_SERVERS"
    echo "  SSH用户:       $BOARD_USER"
    echo "  安装目录:      $INSTALL_DIR"
    echo "  网卡接口:      $NET_INTERFACE"
    echo "  ADB设备:       ${ADB_DEVICE:-（自动选择第一个）}"
    echo "  ADB特权前缀:   ${ADB_SUDO:-（留空=root默认）}"
    echo ""
    echo "  --- 设备编号 ---"
    echo "  起始编号:      $DEVICE_ID_START"
    echo "  ID前缀:        $DEVICE_ID_PREFIX"
    echo "  ID位数:        $DEVICE_ID_DIGITS (零填充)"
    echo "  端口步长:      $PORT_STEP"
    echo "  心跳端口基数:  $HEARTBEAT_PORT_BASE"
    echo "  USB端口基数:   $USB_PORT_BASE"
    echo "  DVS端口基数:   $DVS_PORT_BASE"
    local next_id
    next_id=$(get_next_device_id)
    echo "  下一个编号:    $next_id ($(make_device_id "$next_id"))"
    echo "  对应端口:      heartbeat=$(heartbeat_port_for "$next_id") usb=$(usb_port_for "$next_id") dvs=$(dvs_port_for "$next_id")"
    echo ""
    echo "  --- 服务器 ---"
    if [[ -n "$SERVER_IP" ]]; then
        echo "  server_ip:     $SERVER_IP"
        echo "    状态:        将写入 config.json 的 channels[].network.server_ip"
    else
        echo "  server_ip:     未设置（使用 config.json 模板中的默认值）"
        echo "    设置命令:    $0 set-server-ip <服务器IP>"
    fi
    echo ""
    # 运行时包
    echo "  --- 运行时包 ---"
    if [[ -n "$RUNTIME_PKG" ]]; then
        echo "  路径:          $RUNTIME_PKG"
        if [[ -f "$RUNTIME_PKG" ]]; then
            echo "    状态:        存在 ($(du -h "$RUNTIME_PKG" | cut -f1))"
        else
            echo "    状态:        文件不存在！请重新设置: $0 set-runtime-pkg <路径>"
        fi
    else
        echo "  路径:          自动查找 ${PROJECT_DIR}/build/"
        local found
        found=$(find_runtime_pkg)
        if [[ -n "$found" ]]; then
            echo "    状态:        已找到 $found"
        else
            echo "    状态:        未找到，请设置: $0 set-runtime-pkg <路径>"
        fi
    fi
    echo ""
    echo "  --- 文件 ---"
    echo "  配置文件:      $CONFIG_FILE"
    if [[ -f "$CONFIG_FILE" ]]; then
        echo "    外部配置:    已加载"
    else
        echo "    外部配置:    未创建（使用脚本默认值）"
    fi
    echo "  IP状态文件:    $STATE_FILE"
    echo "  编号状态文件:  $IDS_FILE"
    echo ""
    info "下一个待分配IP: $(get_next_ip)"
    info "下一个待分配编号: $(get_next_device_id) ($(make_device_id "$(get_next_device_id)"))"
    echo ""
    echo "修改方法:"
    echo "  $0 set-start-ip <起始IP> [网关]       - 设置起始IP和网关"
    echo "  $0 set-device-id <起始编号>           - 设置设备起始编号"
    echo "  $0 set-server-ip <服务器IP>          - 设置流媒体服务器IP（写入所有通道的 server_ip）"
    echo "  $0 set-runtime-pkg <运行时包路径>     - 指定运行时包路径"
    echo "  $0 set-runtime-pkg auto               - 恢复自动查找"
}

# 列出已连接的 ADB 设备
cmd_adb_devices() {
    check_adb
    title "已连接的 ADB 设备"
    local dev_count
    dev_count=$(adb devices 2>/dev/null | awk 'NR>1 && $2=="device"' | wc -l)
    if [[ "$dev_count" -eq 0 ]]; then
        warn "未发现 ADB 设备，请检查 USB 连接"
        return
    fi
    adb devices -l
    echo ""
    if [[ "$dev_count" -gt 1 ]]; then
        warn "检测到 $dev_count 台设备，provision adb 将使用第一台"
        warn "如需指定设备，请编辑脚本顶部 ADB_DEVICE 变量"
    else
        local serial
        serial=$(adb_get_device)
        info "当前使用设备: $serial"
        info "如需指定其他设备，编辑脚本顶部 ADB_DEVICE=<序列号>"
    fi
}

# 进入 ADB shell
cmd_adb_shell() {
    check_adb
    local serial
    serial=$(adb_current_device)
    if [[ -z "$serial" ]]; then
        error "未发现 ADB 设备"
        exit 1
    fi
    info "进入 ADB shell (设备: $serial)，输入 exit 退出"
    adb -s "$serial" shell
}

# ADB 实时日志
cmd_adb_logs() {
    check_adb
    title "ADB 实时日志 (Ctrl+C 退出)"
    adb_exec "mkdir -p ${INSTALL_DIR}/logs; \
        if ls ${INSTALL_DIR}/logs/*.log &>/dev/null 2>&1; then \
            tail -f ${INSTALL_DIR}/logs/*.log; \
        elif [ -f ${INSTALL_DIR}/logs/stdout.log ]; then \
            tail -f ${INSTALL_DIR}/logs/stdout.log; \
        else echo '暂无日志文件，请先启动服务'; fi"
}

# ADB 查看服务状态
cmd_adb_status() {
    check_adb
    title "服务状态 (ADB 设备)"
    local pid
    pid=$(adb_exec "cat ${INSTALL_DIR}/run.pid 2>/dev/null" 2>/dev/null)
    if [[ -n "$pid" ]] && adb_exec "kill -0 $pid 2>/dev/null" 2>/dev/null; then
        info "运行中 (PID: $pid)"
        adb_exec "ps -o etime= -p $pid 2>/dev/null" 2>/dev/null | sed 's/^/  运行时间: /'
    else
        warn "未运行"
    fi
    adb_exec "du -sh ${INSTALL_DIR}/logs/ 2>/dev/null" 2>/dev/null | sed 's/^/  日志大小: /'
}

# ADB 停止服务
cmd_adb_stop() {
    check_adb
    title "停止服务 (ADB 设备)"
    adb_stop
    info "服务已停止"
}

# ADB 启动服务
cmd_adb_start() {
    check_adb
    title "启动服务 (ADB 设备)"
    adb_start
}

# ADB 重启服务
cmd_adb_restart() {
    check_adb
    title "重启服务 (ADB 设备)"
    adb_stop
    sleep 1
    adb_start
}

# ADB 清除日志
cmd_adb_clear_logs() {
    check_adb
    title "清除日志 (ADB 设备)"
    local before
    before=$(adb_exec "du -sh ${INSTALL_DIR}/logs/ 2>/dev/null" 2>/dev/null | cut -f1)
    info "清除前: ${before:-0}"
    adb_exec "rm -f ${INSTALL_DIR}/logs/*" 2>/dev/null || true
    info "日志已清除"
}

# ADB 下发 config.json
cmd_adb_push_config() {
    check_adb
    local local_file="${1:-${PROJECT_DIR}/build/config.json}"
    [[ ! -f "$local_file" ]] && { error "本地文件不存在: $local_file"; exit 1; }
    title "下发 config.json → ADB 设备"
    info "本地文件: $local_file ($(du -h "$local_file" | cut -f1))"
    adb_push "$local_file" "${INSTALL_DIR}/config.json" || { error "下发失败"; exit 1; }
    info "下发成功: ${INSTALL_DIR}/config.json"
    warn "如需生效，请重启服务: $0 adb-restart"
}

# ADB 读取 config.json
cmd_adb_pull_config() {
    check_adb
    local local_file="${1:-./config_adb.json}"
    title "读取 config.json ← ADB 设备"
    adb_pull "${INSTALL_DIR}/config.json" "$local_file" || { error "读取失败"; exit 1; }
    info "已保存: $local_file ($(du -h "$local_file" | cut -f1))"
}

# ADB 直接打印板卡上的 config.json（不保存到本地）
cmd_adb_show_config() {
    check_adb
    title "config.json (ADB 设备)"
    if ! adb_exec "test -f ${INSTALL_DIR}/config.json" 2>/dev/null; then
        error "板卡上不存在 config.json: ${INSTALL_DIR}/config.json"
        error "请先下发配置: $0 adb-push-config [本地文件]"
        exit 1
    fi
    echo ""
    # 优先用 python3 美化输出，失败则直接 cat
    adb_exec "python3 -m json.tool ${INSTALL_DIR}/config.json 2>/dev/null || cat ${INSTALL_DIR}/config.json"
    echo ""
    local size
    size=$(adb_exec "du -h ${INSTALL_DIR}/config.json 2>/dev/null" 2>/dev/null | cut -f1)
    info "文件大小: ${size:-未知}  路径: ${INSTALL_DIR}/config.json"
}

# 通过 ADB 部署运行时包到当前连接的板卡
cmd_adb_deploy() {
    check_adb
    local pkg
    pkg=$(find_runtime_pkg)
    [[ -z "$pkg" ]] && { error "未找到运行时包，请先执行: ./scripts/pack_runtime.sh"; exit 1; }

    title "通过 ADB 部署运行时"
    info "运行时包: $pkg ($(du -h "$pkg" | cut -f1))"

    info "停止现有服务..."
    adb_stop

    info "上传并解压..."
    adb_deploy_pkg "$pkg" || exit 1

    info "启动服务..."
    adb_start
}

# 首次部署（支持 ADB 和 SSH 两种模式）
# 用法:
#   provision adb [serial]   - ADB 模式（USB 连接的新板卡，无需网络/IP）
#   provision <当前IP>       - SSH 模式（板卡已有网络 IP）
cmd_provision() {
    local mode="$1"
    if [[ -z "$mode" ]]; then
        error "用法:"
        error "  $0 provision adb [serial]   - ADB 模式（USB 连接的新板卡）"
        error "  $0 provision <当前IP>       - SSH 模式（已有网络 IP 的板卡）"
        error "示例:"
        error "  $0 provision adb            - 通过 ADB 部署第一台 USB 连接的板卡"
        error "  $0 provision adb 0123456    - 通过 ADB 部署指定序列号的板卡"
        error "  $0 provision 192.168.1.50   - 通过 SSH 部署已有 IP 的板卡"
        exit 1
    fi

    local new_ip
    new_ip=$(get_next_ip)
    local new_id
    new_id=$(get_next_device_id)
    local dev_id
    dev_id=$(make_device_id "$new_id")
    local pkg
    pkg=$(find_runtime_pkg)
    if [[ -z "$pkg" ]]; then
        error "未找到运行时包，请先执行: ./scripts/pack_runtime.sh"
        exit 1
    fi

    # ==================== ADB 模式 ====================
    if [[ "$mode" == "adb" ]]; then
        check_adb
        # 可选：指定设备序列号
        local serial_arg="${2:-}"
        if [[ -n "$serial_arg" ]]; then
            ADB_DEVICE="$serial_arg"
        fi
        local serial
        serial=$(adb_current_device)
        if [[ -z "$serial" ]]; then
            error "未发现 ADB 设备，请检查 USB 连接"
            error "已连接设备列表: $0 adb-devices"
            exit 1
        fi

        title "首次部署板卡（ADB 模式）"
        info "ADB 设备:  $serial"
        info "分配 IP:   $new_ip"
        info "设备编号:  $new_id ($dev_id)"
        info "心跳端口:  $(heartbeat_port_for "$new_id")"
        info "USB端口:   $(usb_port_for "$new_id")"
        info "DVS端口:   $(dvs_port_for "$new_id")"
        info "运行时包:  $pkg ($(du -h "$pkg" | cut -f1))"

        # ---- 1. 设置静态IP ----
        title "[1/5] 设置静态IP"
        adb_set_static_ip "$new_ip" || exit 1
        info "静态IP已配置: $new_ip（netplan apply 生效中）"
        sleep 3
        info "ADB 走 USB 不受网络切换影响，继续部署..."

        # ---- 2. 部署运行时 ----
        title "[2/5] 部署运行时"
        adb_deploy_pkg "$pkg" || exit 1
        info "运行时部署完成"

        # ---- 3. 生成并下发定制 config.json ----
        title "[3/5] 生成定制 config.json"
        local tmp_cfg
        tmp_cfg=$(mktemp /tmp/board_config_XXXXX.json)
        if generate_board_config "$new_id" "$tmp_cfg"; then
            adb_push "$tmp_cfg" "${INSTALL_DIR}/config.json" || {
                rm -f "$tmp_cfg"
                error "下发 config.json 失败"
                exit 1
            }
            rm -f "$tmp_cfg"
            info "定制 config.json 已下发"
        else
            rm -f "$tmp_cfg"
            warn "生成 config.json 失败，使用运行时包内的默认配置"
        fi

        # ---- 4. 启动服务 ----
        title "[4/5] 启动服务"
        adb_start

        # ---- 5. 记录板卡 ----
        title "[5/5] 记录板卡信息"
        record_ip "$new_ip"
        record_id "$new_id" "$new_ip"
        info "板卡部署完成: $new_ip ($dev_id) (ADB: $serial)"
        echo ""
        info "后续操作（将板卡接入网络后可用 SSH）："
        info "  更新软件:  $0 deploy $new_ip"
        info "  下发配置:  $0 push-config $new_ip"
        info "  查看日志:  $0 logs $new_ip"
        info "  停止服务:  $0 stop $new_ip"
        echo ""
        info "仍通过 USB 连接时可用："
        info "  $0 adb-logs / adb-status / adb-stop / adb-start"
        return
    fi

    # ==================== SSH 模式 ====================
    # mode 即为当前板卡 IP
    local current_ip="$mode"
    # 校验是否为合法 IP 格式
    if ! [[ "$current_ip" =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
        error "无效参数: '$current_ip'"
        error "ADB 模式用法: $0 provision adb [serial]"
        error "SSH 模式用法: $0 provision <当前IP>"
        exit 1
    fi
    check_sshpass

    title "首次部署板卡（SSH 模式）"
    info "当前IP:   $current_ip"
    info "分配IP:   $new_ip"
    info "设备编号: $new_id ($dev_id)"
    info "心跳端口: $(heartbeat_port_for "$new_id")"
    info "USB端口:  $(usb_port_for "$new_id")"
    info "DVS端口:  $(dvs_port_for "$new_id")"
    info "运行时包: $pkg ($(du -h "$pkg" | cut -f1))"

    # ---- 1. 设置静态IP ----
    title "[1/5] 设置静态IP"
    if [[ "$current_ip" == "$new_ip" ]]; then
        info "当前IP已是目标IP，跳过IP设置"
    else
        ssh_set_static_ip "$current_ip" "$new_ip" || {
            error "无法连接到 $current_ip"
            exit 1
        }
        info "等待网络切换..."
        sleep 5
        if ! ssh_exec "$new_ip" "echo ok" &>/dev/null; then
            error "无法通过新IP $new_ip 连接板卡，请手动检查"
            exit 1
        fi
        info "新IP $new_ip 连接验证成功"
    fi

    # ---- 2. 部署运行时 ----
    title "[2/5] 部署运行时"
    ssh_deploy_pkg "$new_ip" "$pkg" || exit 1
    info "运行时部署完成"

    # ---- 3. 生成并下发定制 config.json ----
    title "[3/5] 生成定制 config.json"
    local tmp_cfg
    tmp_cfg=$(mktemp /tmp/board_config_XXXXX.json)
    if generate_board_config "$new_id" "$tmp_cfg"; then
        scp_to "$new_ip" "$tmp_cfg" "${INSTALL_DIR}/config.json" || {
            rm -f "$tmp_cfg"
            error "下发 config.json 失败"
            exit 1
        }
        rm -f "$tmp_cfg"
        info "定制 config.json 已下发"
    else
        rm -f "$tmp_cfg"
        warn "生成 config.json 失败，使用运行时包内的默认配置"
    fi

    # ---- 4. 启动服务 ----
    title "[4/5] 启动服务"
    ssh_start "$new_ip"

    # ---- 5. 记录板卡 ----
    title "[5/5] 记录板卡信息"
    record_ip "$new_ip"
    record_id "$new_id" "$new_ip"
    info "板卡部署完成: $new_ip ($dev_id)"
    echo ""
    info "后续操作："
    info "  更新软件:  $0 deploy $new_ip"
    info "  下发配置:  $0 push-config $new_ip"
    info "  查看日志:  $0 logs $new_ip"
    info "  停止服务:  $0 stop $new_ip"
}

# SSH：重新部署运行时到指定板卡（更新软件）
cmd_deploy() {
    local host="$1"
    [[ -z "$host" ]] && { error "用法: $0 deploy <host>"; exit 1; }
    check_sshpass

    local pkg
    pkg=$(find_runtime_pkg)
    [[ -z "$pkg" ]] && { error "未找到运行时包，请先执行: ./scripts/pack_runtime.sh"; exit 1; }

    title "部署运行时到 $host"
    info "运行时包: $pkg ($(du -h "$pkg" | cut -f1))"

    info "停止现有服务..."
    ssh_stop "$host"

    info "上传并解压..."
    ssh_deploy_pkg "$host" "$pkg" || exit 1

    info "启动服务..."
    ssh_start "$host"
}

cmd_deploy_all() {
    title "批量部署到所有板卡"
    local ips
    ips=$(get_all_ips)
    [[ -z "$ips" ]] && { error "没有已记录的板卡，请先执行 provision"; exit 1; }
    check_sshpass

    local count=0 fail=0
    for ip in $ips; do
        count=$((count + 1))
        echo ""
        info "[$count] 部署到 $ip ..."
        if cmd_deploy "$ip"; then
            info "[$count] $ip 部署成功"
        else
            error "[$count] $ip 部署失败"
            fail=$((fail + 1))
        fi
    done
    echo ""
    title "批量部署完成"
    info "成功: $((count - fail))  失败: $fail  总计: $count"
}

# 设置静态IP（支持 ADB 和 SSH）
# 用法: set-ip adb [新IP]    - ADB 模式
#       set-ip <当前IP> [新IP] - SSH 模式
cmd_set_ip() {
    local mode="$1"
    if [[ -z "$mode" ]]; then
        error "用法:"
        error "  $0 set-ip adb [新IP]      - ADB 模式"
        error "  $0 set-ip <当前IP> [新IP]  - SSH 模式"
        exit 1
    fi

    local new_ip="${2:-}"
    [[ -z "$new_ip" ]] && new_ip=$(get_next_ip)

    if [[ "$mode" == "adb" ]]; then
        check_adb
        title "设置静态IP（ADB 模式）: → $new_ip"
        adb_set_static_ip "$new_ip" || { error "ADB 设置失败"; exit 1; }
        info "静态IP已配置: $new_ip"
        record_ip "$new_ip"
    else
        local current_ip="$mode"
        check_sshpass
        title "设置静态IP: $current_ip → $new_ip"
        ssh_set_static_ip "$current_ip" "$new_ip" || { error "无法连接到 $current_ip"; exit 1; }
        info "等待网络切换..."
        sleep 5
        if ssh_exec "$new_ip" "echo ok" &>/dev/null; then
            info "新IP $new_ip 连接成功"
            record_ip "$new_ip"
        else
            error "无法通过新IP $new_ip 连接，请手动检查"
        fi
    fi
}

cmd_push_config() {
    local host="$1" local_file="${2:-${PROJECT_DIR}/build/config.json}"
    [[ -z "$host" ]] && { error "用法: $0 push-config <host> [本地文件]"; exit 1; }
    [[ ! -f "$local_file" ]] && { error "本地文件不存在: $local_file"; exit 1; }
    check_sshpass

    title "下发 config.json → $host"
    info "本地文件: $local_file ($(du -h "$local_file" | cut -f1))"
    scp_to "$host" "$local_file" "${INSTALL_DIR}/config.json" || { error "下发失败"; exit 1; }
    info "下发成功: ${INSTALL_DIR}/config.json"
    warn "如需生效，请重启服务: $0 restart $host"
}

cmd_pull_config() {
    local host="$1" local_file="${2:-./config_${host//./_}.json}"
    [[ -z "$host" ]] && { error "用法: $0 pull-config <host> [保存路径]"; exit 1; }
    check_sshpass

    title "读取 config.json ← $host"
    scp_from "$host" "${INSTALL_DIR}/config.json" "$local_file" || { error "读取失败"; exit 1; }
    info "已保存: $local_file ($(du -h "$local_file" | cut -f1))"
}

# SSH 直接打印板卡上的 config.json（不保存到本地）
cmd_show_config() {
    local host="$1"
    [[ -z "$host" ]] && { error "用法: $0 show-config <host>"; exit 1; }
    check_sshpass

    title "config.json @ $host"
    if ! ssh_exec "$host" "test -f ${INSTALL_DIR}/config.json" 2>/dev/null; then
        error "板卡上不存在 config.json: ${INSTALL_DIR}/config.json"
        error "请先下发配置: $0 push-config $host [本地文件]"
        exit 1
    fi
    echo ""
    # 优先用 python3 美化输出，失败则直接 cat
    ssh_exec "$host" "python3 -m json.tool ${INSTALL_DIR}/config.json 2>/dev/null || cat ${INSTALL_DIR}/config.json"
    echo ""
    local size
    size=$(ssh_exec "$host" "du -h ${INSTALL_DIR}/config.json 2>/dev/null" 2>/dev/null | cut -f1)
    info "文件大小: ${size:-未知}  路径: ${INSTALL_DIR}/config.json"
}

cmd_start() {
    local host="$1"
    [[ -z "$host" ]] && { error "用法: $0 start <host>"; exit 1; }
    check_sshpass
    title "启动服务: $host"
    if ssh_exec "$host" "kill -0 \$(cat ${INSTALL_DIR}/run.pid 2>/dev/null) 2>/dev/null" 2>/dev/null; then
        warn "服务已在运行"
        return
    fi
    ssh_start "$host"
}

cmd_stop() {
    local host="$1"
    [[ -z "$host" ]] && { error "用法: $0 stop <host>"; exit 1; }
    check_sshpass
    title "停止服务: $host"
    ssh_stop "$host"
    info "服务已停止"
}

cmd_restart() {
    local host="$1"
    [[ -z "$host" ]] && { error "用法: $0 restart <host>"; exit 1; }
    check_sshpass
    title "重启服务: $host"
    ssh_stop "$host"
    sleep 1
    ssh_start "$host"
}

cmd_status() {
    local host="$1"
    [[ -z "$host" ]] && { error "用法: $0 status <host>"; exit 1; }
    check_sshpass
    title "服务状态: $host"
    local pid
    pid=$(ssh_exec "$host" "cat ${INSTALL_DIR}/run.pid 2>/dev/null" 2>/dev/null)
    if [[ -n "$pid" ]] && ssh_exec "$host" "kill -0 $pid 2>/dev/null" 2>/dev/null; then
        info "运行中 (PID: $pid)"
        ssh_exec "$host" "ps -o etime= -p $pid 2>/dev/null" 2>/dev/null | sed 's/^/  运行时间: /'
    else
        warn "未运行"
    fi
    ssh_exec "$host" "du -sh ${INSTALL_DIR}/logs/ 2>/dev/null" 2>/dev/null | sed 's/^/  日志大小: /'
}

cmd_logs() {
    local host="$1"
    [[ -z "$host" ]] && { error "用法: $0 logs <host>"; exit 1; }
    check_sshpass
    title "实时日志: $host (Ctrl+C 退出)"
    ssh_exec "$host" "mkdir -p ${INSTALL_DIR}/logs; \
        if ls ${INSTALL_DIR}/logs/*.log &>/dev/null 2>&1; then \
            tail -f ${INSTALL_DIR}/logs/*.log; \
        elif [ -f ${INSTALL_DIR}/logs/stdout.log ]; then \
            tail -f ${INSTALL_DIR}/logs/stdout.log; \
        else echo '暂无日志文件，请先启动服务'; fi"
}

cmd_clear_logs() {
    local host="$1"
    [[ -z "$host" ]] && { error "用法: $0 clear-logs <host>"; exit 1; }
    check_sshpass
    title "清除日志: $host"
    local before
    before=$(ssh_exec "$host" "du -sh ${INSTALL_DIR}/logs/ 2>/dev/null" 2>/dev/null | cut -f1)
    info "清除前: ${before:-0}"
    ssh_exec "$host" "rm -f ${INSTALL_DIR}/logs/*" 2>/dev/null || true
    info "日志已清除"
}

cmd_list() {
    title "已部署板卡列表"
    local ips
    ips=$(get_all_ips)
    [[ -z "$ips" ]] && { warn "暂无已部署板卡"; return; }
    check_sshpass

    local count=0
    printf "  %-6s %-20s %-10s\n" "序号" "IP地址" "状态"
    printf "  %-6s %-20s %-10s\n" "------" "--------------------" "----------"
    for ip in $ips; do
        count=$((count + 1))
        local status="离线"
        if ssh_exec "$ip" "echo ok" &>/dev/null; then
            status="在线"
        fi
        printf "  %-6s %-20s %-10s\n" "$count" "$ip" "$status"
    done
    echo ""
    info "总计: $count 台板卡"
    info "下一个待分配IP: $(get_next_ip)"
}

# 查看IP分配进度（起始IP / 下一个待分配 / 已部署列表）
cmd_next_ip() {
    title "IP 分配进度"
    info "起始IP:       $START_IP"
    info "下一个待分配: $(get_next_ip)"
    local count=0
    [[ -f "$STATE_FILE" ]] && count=$(grep -c '.' "$STATE_FILE" 2>/dev/null || echo 0)
    info "已部署数量:   $count 台"
    echo ""
    echo "已分配IP列表:"
    if [[ -f "$STATE_FILE" ]] && [[ -s "$STATE_FILE" ]]; then
        get_all_ips | cat -n | sed 's/^/  /'
    else
        echo "  （暂无，请先执行 provision 部署板卡）"
    fi
}

# 查看设备编号分配进度
cmd_next_id() {
    title "设备编号分配进度"
    info "起始编号:     $DEVICE_ID_START ($(make_device_id "$DEVICE_ID_START"))"
    local next_id
    next_id=$(get_next_device_id)
    info "下一个待分配: $next_id ($(make_device_id "$next_id"))"
    info "对应端口:     heartbeat=$(heartbeat_port_for "$next_id") usb=$(usb_port_for "$next_id") dvs=$(dvs_port_for "$next_id")"
    echo ""
    echo "端口分配规则:"
    echo "  心跳端口 = $HEARTBEAT_PORT_BASE + (编号 - $DEVICE_ID_START) × $PORT_STEP"
    echo "  USB端口  = $USB_PORT_BASE  + (编号 - $DEVICE_ID_START) × $PORT_STEP"
    echo "  DVS端口  = $DVS_PORT_BASE  + (编号 - $DEVICE_ID_START) × $PORT_STEP"
    echo ""
    local count=0
    [[ -f "$IDS_FILE" ]] && count=$(grep -c '.' "$IDS_FILE" 2>/dev/null || echo 0)
    info "已分配数量:   $count 台"
    echo ""
    echo "已分配编号列表:"
    if [[ -f "$IDS_FILE" ]] && [[ -s "$IDS_FILE" ]]; then
        printf "  %-6s %-12s %-18s %-8s %-8s %-8s\n" "序号" "设备ID" "IP" "心跳" "USB" "DVS"
        printf "  %-6s %-12s %-18s %-8s %-8s %-8s\n" "------" "------------" "------------------" "--------" "--------" "--------"
        local idx=0
        while IFS=' ' read -r num ip; do
            [[ -z "$num" ]] && continue
            idx=$((idx + 1))
            printf "  %-6s %-12s %-18s %-8s %-8s %-8s\n" \
                "$idx" "$(make_device_id "$num")" "$ip" \
                "$(heartbeat_port_for "$num")" "$(usb_port_for "$num")" "$(dvs_port_for "$num")"
        done < "$IDS_FILE"
    else
        echo "  （暂无，请先执行 provision 部署板卡）"
    fi
}

cmd_start_all() {
    title "批量启动所有板卡"
    check_sshpass
    for ip in $(get_all_ips); do
        info "启动 $ip ..."
        cmd_start "$ip" 2>/dev/null
    done
    info "批量启动完成"
}

cmd_stop_all() {
    title "批量停止所有板卡"
    check_sshpass
    for ip in $(get_all_ips); do
        info "停止 $ip ..."
        cmd_stop "$ip" 2>/dev/null
    done
    info "批量停止完成"
}

cmd_help() {
    cat << 'HELP'
manage_boards.sh - RK3588 板卡批量部署与管理工具

用法: ./manage_boards.sh <命令> [参数]

连接方式：
  ADB - USB 连接，用于新板卡首次部署（无需网络/IP）
  SSH - 网络连接，用于已部署板卡的日常运维

【配置管理】（持久化到 .boards_config，无需修改脚本）
  config                          查看当前配置（起始IP / 网关 / 编号 / 运行时包 / 下一个待分配 等）
  set-start-ip <起始IP> [网关]    设置起始IP和网关（网关可省略，自动推导为前3段.1）
                                  示例: set-start-ip 10.0.0.100
                                        set-start-ip 10.0.0.100 10.0.0.254
  set-device-id <起始编号>        设置设备起始编号（自动生成 device_id 和端口递增）
                                  示例: set-device-id 1      # 第1台 SN0001, hb=5000, usb=6000, dvs=7000
                                        set-device-id 101    # 第1台 SN0101, hb=5000, usb=6000, dvs=7000
  set-server-ip <服务器IP>        设置流媒体服务器IP（写入 config.json 的 server_ip 字段，服务器IP一般固定不变）
                                  示例: set-server-ip 10.88.103.137
                                  set-server-ip auto       # 清除，使用 config.json 模板默认值
  set-runtime-pkg <运行时包路径>  指定运行时包路径（PC 上部署时，从 RK3588 拷贝的 tar.gz）
                                  示例: set-runtime-pkg /home/user/video_pipeline_runtime_aarch64.tar.gz
  set-runtime-pkg auto            清除指定，恢复自动查找 build/ 目录

【首次部署】
  init                           初始化状态文件（IP + 编号）
  provision adb [serial]         ADB 模式首次部署（USB 连接的新板卡，自动分配IP+编号+部署+启动）
  provision <当前IP>             SSH 模式首次部署（已有网络IP的板卡，自动分配IP+编号+部署+启动）
  set-ip adb [新IP]              ADB 模式：仅设置静态IP（不部署软件）
  set-ip <当前IP> [新IP]         SSH 模式：仅设置静态IP（不部署软件）
  next-ip                        查看IP分配进度（起始IP / 下一个待分配 / 已部署列表）
  next-id                        查看编号分配进度（起始编号 / 下一个待分配 / 端口分配 / 已部署列表）

【ADB 设备操作】（USB 连接时使用，无需网络）
  adb-devices                    列出已连接的 ADB 设备
  adb-shell                      进入 ADB 交互式 shell（输入 exit 退出）
  adb-deploy                     通过 ADB 重新部署运行时到当前板卡
  adb-start                      通过 ADB 启动服务
  adb-stop                       通过 ADB 停止服务
  adb-restart                    通过 ADB 重启服务
  adb-status                     通过 ADB 查看服务状态
  adb-logs                       通过 ADB 实时查看日志（Ctrl+C 退出）
  adb-clear-logs                 通过 ADB 清除日志文件
  adb-push-config [本地文件]     通过 ADB 下发 config.json
  adb-pull-config [保存路径]     通过 ADB 读取 config.json
  adb-show-config                通过 ADB 直接打印板卡上的 config.json

【软件部署】（SSH）
  deploy <host>                  重新部署运行时到指定板卡（更新软件）
  deploy-all                     批量重新部署到所有板卡

【配置管理】（SSH）
  push-config <host> [本地文件]  下发 config.json 到板卡
  pull-config <host> [保存路径]  读取板卡上的 config.json
  show-config <host>             直接打印板卡上的 config.json

【服务控制】（SSH）
  start <host>                   启动服务
  stop <host>                    停止服务
  restart <host>                 重启服务
  status <host>                  查看服务状态

【日志管理】（SSH）
  logs <host>                    实时查看日志（Ctrl+C 退出）
  clear-logs <host>              清除日志文件

【批量操作】（SSH）
  start-all                      批量启动所有板卡
  stop-all                       批量停止所有板卡
  list                           列出所有已部署板卡及在线状态

【典型流程：PC 通过 ADB 批量部署新板卡】
  # 前提：RK3588 开发板上已完成开发测试，并执行 pack_runtime.sh 生成运行时包
  #       将运行时包拷贝到 PC，同时把 scripts/manage_boards.sh 也拷到 PC

  # 0. PC 上一次性配置（持久化，无需改脚本）
  ./manage_boards.sh set-start-ip 192.168.1.100
  ./manage_boards.sh set-device-id 1                    # 编号从1开始 → SN0001
  ./manage_boards.sh set-server-ip 10.88.103.137         # 流媒体服务器IP（固定不变）
  ./manage_boards.sh set-runtime-pkg /home/user/video_pipeline_runtime_aarch64.tar.gz
  ./manage_boards.sh config                              # 确认配置

  # 1. 初始化
  ./manage_boards.sh init

  # 2. USB 连接第1台新板卡，确认设备已识别
  ./manage_boards.sh adb-devices

  # 3. ADB 首次部署（自动分配 IP + 编号 + 定制config + 启动服务）
  ./manage_boards.sh provision adb
  # → 自动分配 192.168.1.100 / SN0001 / hb=5000 / usb=6000 / dvs=7000

  # 4. 逐台 USB 连接并执行（IP和编号自动递增）
  ./manage_boards.sh provision adb   # → .101 / SN0002 / hb=5001 / usb=6001 / dvs=7001
  ./manage_boards.sh provision adb   # → .102 / SN0003 / hb=5002 / usb=6002 / dvs=7002

  # 5. 查看编号分配进度
  ./manage_boards.sh next-id

  # 6. 部署完成后，将板卡接入网络，后续用 SSH 运维
  ./manage_boards.sh deploy 192.168.1.100    # 更新软件
  ./manage_boards.sh logs 192.168.1.100      # 查看日志

【典型流程：已有IP的板卡重新部署】
  # 通过 SSH 首次部署（板卡已有网络IP）
  ./manage_boards.sh provision 192.168.1.50
  # → 自动分配新静态IP + 部署运行时 + 启动服务
HELP
}

# ==================== 主入口 ====================
case "${1:-help}" in
    init)               cmd_init ;;
    # 配置管理（持久化到 .boards_config）
    config)             cmd_config ;;
    set-start-ip)       shift; cmd_set_start_ip "$@" ;;
    set-device-id)      shift; cmd_set_device_id "$@" ;;
    set-server-ip)      shift; cmd_set_server_ip "$@" ;;
    set-runtime-pkg)    shift; cmd_set_runtime_pkg "$@" ;;
    # 首次部署（支持 ADB / SSH）
    provision)          shift; cmd_provision "$@" ;;
    set-ip)             shift; cmd_set_ip "$@" ;;
    next-ip)            cmd_next_ip ;;
    next-id)            cmd_next_id ;;
    # ADB 设备操作
    adb-devices)        cmd_adb_devices ;;
    adb-shell)          cmd_adb_shell ;;
    adb-deploy)         cmd_adb_deploy ;;
    adb-start)          cmd_adb_start ;;
    adb-stop)           cmd_adb_stop ;;
    adb-restart)        cmd_adb_restart ;;
    adb-status)         cmd_adb_status ;;
    adb-logs)           cmd_adb_logs ;;
    adb-clear-logs)     cmd_adb_clear_logs ;;
    adb-push-config)    shift; cmd_adb_push_config "$@" ;;
    adb-pull-config)    shift; cmd_adb_pull_config "$@" ;;
    adb-show-config)    cmd_adb_show_config ;;
    # SSH 设备操作
    deploy)             shift; cmd_deploy "$@" ;;
    deploy-all)         cmd_deploy_all ;;
    push-config)        shift; cmd_push_config "$@" ;;
    pull-config)        shift; cmd_pull_config "$@" ;;
    show-config)        shift; cmd_show_config "$@" ;;
    start)              shift; cmd_start "$@" ;;
    stop)               shift; cmd_stop "$@" ;;
    restart)            shift; cmd_restart "$@" ;;
    status)             shift; cmd_status "$@" ;;
    logs)               shift; cmd_logs "$@" ;;
    clear-logs)         shift; cmd_clear_logs "$@" ;;
    list)               cmd_list ;;
    start-all)          cmd_start_all ;;
    stop-all)           cmd_stop_all ;;
    help|--help|-h)     cmd_help ;;
    *)                  error "未知命令: $1"; echo ""; cmd_help; exit 1 ;;
esac
