#!/bin/bash
# =====================================================================
# pull_logs.sh - 从多台板卡批量拉取 video_pipeline 日志到本地
#
# 功能：
#   从指定 IP 的板卡拉取 logs 目录下所有日志文件到本地，
#   按设备 IP + 拉取时间分目录存放，互不覆盖。
#   与 manage_boards.sh 配套（logs 命令是实时 tail，本脚本是归档拉取）。
#
# 依赖：sshpass、rsync（sudo apt install sshpass rsync）
#
# 用法：
#   ./pull_logs.sh                          # 拉取默认设备列表
#   ./pull_logs.sh 10.88.103.101 10.88.103.102   # 只拉指定 IP
#
# 本地目录结构：
#   ./device_logs/<IP>/<时间戳>/video_streamer.log ...
#
# 说明：
#   stdout.log 在板卡上由 root 产生（firefly 不可读），默认排除。
#   如需拉取，在板卡上执行: sudo chmod a+r /opt/video_pipeline/logs/stdout.log
# =====================================================================
set -u

# ==================== 可编辑配置 ====================
BOARD_USER="firefly"             # 板卡 SSH 用户名
BOARD_PASS="firefly"             # 板卡 SSH 密码
REMOTE_LOG_DIR="/home/firefly/dvsense/new_pipi/video_pipeline/video_pipeline/build/logs"   # 板卡上的日志目录
LOCAL_ROOT="./device_logs"       # 本地存放根目录
SSH_OPTS="-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=10 -o LogLevel=ERROR"

# 默认设备列表（命令行参数优先于该列表）
DEFAULT_DEVICES=(
    "10.88.103.101"
    "10.88.103.102"
)
# ===================================================

command -v sshpass >/dev/null || { echo "错误: 缺少 sshpass, 请执行 sudo apt install sshpass"; exit 1; }
command -v rsync   >/dev/null || { echo "错误: 缺少 rsync, 请执行 sudo apt install rsync"; exit 1; }

DEVICES=("$@")
[ ${#DEVICES[@]} -eq 0 ] && DEVICES=("${DEFAULT_DEVICES[@]}")

STAMP=$(date +%Y%m%d_%H%M%S)
OK=0; FAIL=0
FAILED_LIST=()

for ip in "${DEVICES[@]}"; do
    dest="${LOCAL_ROOT}/${ip}/${STAMP}"
    mkdir -p "$dest"
    echo "==> [${ip}] 拉取 ${REMOTE_LOG_DIR}/ -> ${dest}"
    if sshpass -p "$BOARD_PASS" rsync -az --timeout=20 \
        -e "ssh $SSH_OPTS" \
        --exclude='stdout.log' \
        "${BOARD_USER}@${ip}:${REMOTE_LOG_DIR}/" "$dest/"; then
        n=$(find "$dest" -type f | wc -l)
        echo "    [OK] ${n} 个文件"
        OK=$((OK+1))
    else
        echo "    [FAIL] 拉取失败（检查网络 / sshpass 密码 / 板卡路径 ${REMOTE_LOG_DIR}）"
        rmdir "$dest" 2>/dev/null
        FAIL=$((FAIL+1))
        FAILED_LIST+=("$ip")
    fi
done

echo
echo "----------------------------------------"
echo "完成: 成功 ${OK} 台, 失败 ${FAIL} 台"
[ ${FAIL} -gt 0 ] && echo "失败设备: ${FAILED_LIST[*]}"
echo "日志保存在: ${LOCAL_ROOT}/<设备IP>/${STAMP}/"
exit ${FAIL}
