#!/bin/bash
# save_multi_cameras.sh
# 多路 UDP RTP/H.264 视频流 JPEG 帧采集 / 显示
# 用法: ./xx.sh [-d <总目录>] [-f <帧率>] [-q <质量>] [-s] [-n]
# 无参数：默认只显示，不保存

set -u

# ============================================================
# 流配置（写死在这里）
# 格式: "设备名 流名 端口 是否显示(0/1)"
# ============================================================
STREAMS=(
   
    "dev1 DVS 6000 1"
    "dev1 IR  6001 1"

    "dev2 DVS 6002 1"
    "dev2 IR  6003 1"

    "dev3 DVS 6004 1"
    "dev3 IR  6005 1"

    "dev4 DVS 6006 1"
    "dev4 IR  6007 1"
)

# ---------------- 默认参数 ----------------
SAVE_FPS=20
JPEG_QUALITY=85
BASE_DIR=""
SHOW_DISPLAY=true
ENABLE_SAVE=false         # 默认不保存
EXPLICIT_NO_SAVE=false    # -n 显式关闭保存
VIDEO_SINK=""
GST_PID=""
STATS_PID=""

# ---------------- 帮助 ----------------
usage() {
    cat <<EOF
用法: $0 [选项]
选项:
  -d <目录>       指定保存目录（给出即开启保存模式）
  -f <帧率>       保存帧率，默认 20 fps（仅保存模式）
  -q <质量>       JPEG 质量 1-100，默认 85（仅保存模式）
  -s              静默模式（不显示任何视频窗口，覆盖内置配置里的 show）
  -n              强制不保存，只显示（与 -d 同时出现时 -n 优先）
  -h              显示帮助信息

说明:
  无参数时默认只显示视频，不保存。
  给出 -d 即切换到保存模式。

当前内置流配置（在脚本顶部 STREAMS 数组修改）:
$(for s in "${STREAMS[@]}"; do echo "  $s"; done)

示例:
  $0                          # 默认：只显示
  $0 -d ./capture             # 保存 + 显示
  $0 -d ./capture -s -f 15    # 只保存
  $0 -n -d ./capture          # 只显示（-n 优先）
EOF
}

# ---------------- 解析参数 ----------------
while getopts "d:f:q:snh" opt; do
    case $opt in
        d) BASE_DIR="$OPTARG" ;;
        f) SAVE_FPS="$OPTARG" ;;
        q) JPEG_QUALITY="$OPTARG" ;;
        s) SHOW_DISPLAY=false ;;
        n) EXPLICIT_NO_SAVE=true ;;
        h) usage; exit 0 ;;
        \?) echo "无效选项: -$OPTARG" >&2; usage >&2; exit 1 ;;
        :) echo "选项 -$OPTARG 需要参数" >&2; exit 1 ;;
    esac
done

# ---------------- 决定保存模式 ----------------
if [ "$EXPLICIT_NO_SAVE" = true ]; then
    ENABLE_SAVE=false            # -n 优先
elif [ -n "$BASE_DIR" ]; then
    ENABLE_SAVE=true             # 给了 -d 就保存
else
    ENABLE_SAVE=false            # 无参数默认只显示
fi

# ---------------- 参数校验 ----------------
if [ "$ENABLE_SAVE" = true ] && [ -z "$BASE_DIR" ]; then
    echo "错误：保存模式需要 -d 指定总目录" >&2; exit 1
fi
if [ "$ENABLE_SAVE" = false ] && [ "$SHOW_DISPLAY" = false ]; then
    echo "错误：既不保存也不显示（需 -d 开启保存，或不要 -s）" >&2; exit 1
fi
[[ "$SAVE_FPS" =~ ^[1-9][0-9]*$ ]] || { echo "错误：帧率必须是正整数" >&2; exit 1; }
[[ "$JPEG_QUALITY" =~ ^([1-9][0-9]?|100)$ ]] || { echo "错误：质量必须是 1-100" >&2; exit 1; }
command -v gst-launch-1.0 >/dev/null 2>&1 || { echo "错误：未找到 gst-launch-1.0" >&2; exit 1; }

# 无 DISPLAY：保存模式自动静默；只显示模式报错
if [ -z "${DISPLAY:-}" ]; then
    SHOW_DISPLAY=false
    if [ "$ENABLE_SAVE" = false ]; then
        echo "错误：无 DISPLAY，无法只显示；如需保存请用 -d <目录>" >&2
        exit 1
    fi
fi

# ---------------- 检测显示 sink ----------------
if [ "$SHOW_DISPLAY" = true ]; then
    if gst-inspect-1.0 xvimagesink &>/dev/null; then
        VIDEO_SINK="xvimagesink"
    elif gst-inspect-1.0 ximagesink &>/dev/null; then
        VIDEO_SINK="ximagesink"
    else
        VIDEO_SINK="autovideosink"
        echo "警告: 未检测到 xvimagesink/ximagesink，使用 autovideosink"
    fi
fi

if [ "$ENABLE_SAVE" = true ]; then
    mkdir -p "$BASE_DIR" || { echo "错误：无法创建 $BASE_DIR" >&2; exit 1; }
fi

TIMESTAMP=$(date +%Y%m%d_%H%M%S)

# ---------------- 全局数组 ----------------
declare -a GST_PIDS=()
declare -a REN_PIDS=()
declare -a TEMP_DIRS=()
declare -a OUT_DIRS=()
declare -a PREFIXES=()
declare -A SEEN_PORTS=()

# ---------------- 启动单路 pipeline ----------------
# 参数: port temp_dir show save sink
start_one() {
    local port="$1"
    local temp_dir="$2"
    local show="$3"
    local save="$4"
    local sink="$5"
    local caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H264"

    if [ "$save" = "1" ] && [ "$show" = "1" ]; then
        gst-launch-1.0 -e udpsrc port="$port" caps="$caps" \
            ! rtpjitterbuffer latency=200 \
            ! rtph264depay ! h264parse ! avdec_h264 ! videoconvert \
            ! tee name=t \
            t. ! queue ! "$sink" sync=false \
            t. ! queue ! videorate drop-only=true \
                ! video/x-raw,framerate=${SAVE_FPS}/1 \
                ! jpegenc quality=${JPEG_QUALITY} \
                ! multifilesink location="${temp_dir}/frame_%06d.jpg" &
    elif [ "$save" = "1" ]; then
        gst-launch-1.0 -e udpsrc port="$port" caps="$caps" \
            ! rtpjitterbuffer latency=200 \
            ! rtph264depay ! h264parse ! avdec_h264 ! videoconvert \
            ! videorate drop-only=true \
            ! video/x-raw,framerate=${SAVE_FPS}/1 \
            ! jpegenc quality=${JPEG_QUALITY} \
            ! multifilesink location="${temp_dir}/frame_%06d.jpg" &
    else
        # 只显示：不解码落盘链路
        #gst-launch-1.0 -e udpsrc port="$port" caps="$caps" \
        #    ! rtpjitterbuffer latency=200 \
        #    ! rtph264depay ! h264parse ! avdec_h264 ! videoconvert \
        #    ! "$sink" sync=false &
        gst-launch-1.0 -e \
  		udpsrc port="$port" caps="$caps" \
  		! rtpjitterbuffer latency=30 drop-on-latency=true max-dropout-time=100 max-misorder-time=100 \
  		! rtph264depay ! h264parse \
  		! avdec_h264 thread-type=slice max-threads=2 \
  		! videoconvert ! "$sink" sync=false &
    fi
    GST_PID=$!
}

# ---------------- 重命名进程 ----------------
rename_with_timestamp() {
    local src_dir="$1"
    local dst_dir="$2"
    local prefix="$3"
    local seq=0
    local file ts new_file

    shopt -s nullglob

    while true; do
        for file in "$src_dir"/*.jpg; do
            [ -s "$file" ] || continue

            ts=$(date +%Y%m%d_%H%M%S_%3N)
            new_file="${dst_dir}/${prefix}_${ts}_$(printf '%06d' "$seq").jpg"

            if mv -n "$file" "$new_file" 2>/dev/null; then
                seq=$((seq + 1))
            fi
        done
        sleep 0.05
    done
}

# ---------------- 清理 ----------------
cleanup() {
    trap - INT TERM
    echo ""
    echo "正在停止..."

    local pid
    for pid in "${GST_PIDS[@]:-}"; do
        kill -INT "$pid" 2>/dev/null
    done
    for pid in "${GST_PIDS[@]:-}"; do
        wait "$pid" 2>/dev/null
    done

    for pid in "${REN_PIDS[@]:-}"; do
        kill "$pid" 2>/dev/null
    done
    [ -n "$STATS_PID" ] && kill "$STATS_PID" 2>/dev/null

    if [ "$ENABLE_SAVE" = true ] && [ ${#TEMP_DIRS[@]} -gt 0 ]; then
        local i src dst prefix f ts n
        for i in "${!TEMP_DIRS[@]}"; do
            src="${TEMP_DIRS[$i]}"
            dst="${OUT_DIRS[$i]}"
            prefix="${PREFIXES[$i]}"
            n=0
            for f in "$src"/*.jpg; do
                [ -f "$f" ] || continue
                ts=$(date +%Y%m%d_%H%M%S_%3N)
                mv -n "$f" "$dst/${prefix}_${ts}_final_$(printf '%06d' "$n").jpg" 2>/dev/null
                n=$((n + 1))
            done
            rm -rf "$src"
        done
    fi

    echo "========================================="
    if [ "$ENABLE_SAVE" = true ]; then
        echo "录制已停止"
        local total=0 c
        for i in "${!OUT_DIRS[@]}"; do
            c=$(find "${OUT_DIRS[$i]}" -maxdepth 1 -name '*.jpg' 2>/dev/null | wc -l)
            total=$((total + c))
            echo "  $(basename "${OUT_DIRS[$i]}"): $c 张"
        done
        echo "合计: $total 张"
        echo "图片保存在: $BASE_DIR"
    else
        echo "显示已停止（未开启保存功能）"
    fi
    echo "========================================="
    exit 0
}

trap cleanup INT TERM

# ---------------- 配置总览 ----------------
echo "========================================="
if [ "$ENABLE_SAVE" = true ]; then
    echo "多路摄像头录制配置"
else
    echo "多路摄像头显示配置"
fi
echo "========================================="
echo "保存功能:   $( [ "$ENABLE_SAVE" = true ] && echo "开启" || echo "关闭" )"
if [ "$ENABLE_SAVE" = true ]; then
    echo "总目录:     $BASE_DIR"
    echo "保存帧率:   ${SAVE_FPS} fps"
    echo "JPEG质量:   ${JPEG_QUALITY}%"
fi
echo "显示视频:   $([ "$SHOW_DISPLAY" = true ] && echo "开启(按内置配置)" || echo "关闭")"
echo "流数量:     ${#STREAMS[@]}"
echo "========================================="
echo ""

# ---------------- 启动所有流 ----------------
STREAM_COUNT=0

for entry in "${STREAMS[@]}"; do
    entry="${entry#"${entry%%[![:space:]]*}"}"
    entry="${entry%"${entry##*[![:space:]]}"}"
    [ -z "$entry" ] && continue

    read -r dev stream port cfg_show _ <<< "$entry"

    if [ -z "$dev" ] || [ -z "$stream" ] || [ -z "$port" ]; then
        echo "警告: 跳过无效配置项: $entry" >&2
        continue
    fi
    if ! [[ "$port" =~ ^[0-9]+$ ]]; then
        echo "警告: 端口无效: $entry" >&2
        continue
    fi
    if [ -n "${SEEN_PORTS[$port]:-}" ]; then
        echo "错误: 端口重复 $port ($dev/$stream 与 ${SEEN_PORTS[$port]})" >&2
        cleanup
    fi
    SEEN_PORTS[$port]="$dev/$stream"

    cfg_show="${cfg_show:-0}"

    save=0
    [ "$ENABLE_SAVE" = true ] && save=1

    show=0
    if [ "$SHOW_DISPLAY" = true ] && [ "$cfg_show" = "1" ]; then
        show=1
    fi

    if [ "$save" = "0" ] && [ "$show" = "0" ]; then
        echo "警告: 跳过 $dev/$stream —— 既不保存也未开启显示（cfg_show=0）" >&2
        continue
    fi

    if [ "$save" = "1" ]; then
        temp_dir="${BASE_DIR}/.tmp_${dev}_${stream}_$$"
        out_dir="${BASE_DIR}/${dev}_${stream}_${TIMESTAMP}_$$"
        prefix="${dev}_${stream}"

        mkdir -p "$temp_dir" "$out_dir" || {
            echo "错误: 无法创建 $temp_dir 或 $out_dir" >&2
            cleanup
        }

        TEMP_DIRS+=("$temp_dir")
        OUT_DIRS+=("$out_dir")
        PREFIXES+=("$prefix")
    else
        temp_dir=""
    fi

    start_one "$port" "$temp_dir" "$show" "$save" "$VIDEO_SINK"

    sleep 0.2
    if ! kill -0 "$GST_PID" 2>/dev/null; then
        echo "错误: gst-launch 启动失败 port=$port ($dev/$stream)" >&2
        cleanup
    fi
    GST_PIDS+=("$GST_PID")

    if [ "$save" = "1" ]; then
        rename_with_timestamp "$temp_dir" "$out_dir" "$prefix" &
        REN_PIDS+=("$!")
        echo "已启动: $dev/$stream port=$port show=$show save=1 -> $out_dir"
    else
        echo "已启动: $dev/$stream port=$port show=$show save=0"
    fi
    STREAM_COUNT=$((STREAM_COUNT + 1))
done

if [ "$STREAM_COUNT" -eq 0 ]; then
    echo "错误: 没有有效流被启动" >&2
    exit 1
fi

echo ""
echo "共启动 $STREAM_COUNT 路"
if [ "$ENABLE_SAVE" = true ]; then
    echo "按 Ctrl+C 停止录制..."
else
    echo "按 Ctrl+C 停止显示..."
fi
echo ""

# ---------------- 统计（仅保存模式） ----------------
show_stats() {
    while true; do
        sleep 30
        [ ${#OUT_DIRS[@]} -eq 0 ] && continue
        local total=0 i c
        for i in "${!OUT_DIRS[@]}"; do
            c=$(find "${OUT_DIRS[$i]}" -maxdepth 1 -name '*.jpg' 2>/dev/null | wc -l)
            total=$((total + c))
        done
        echo "[$(date +%H:%M:%S)] 统计 - 已保存 $total 张"
    done
}

if [ "$ENABLE_SAVE" = true ]; then
    show_stats &
    STATS_PID=$!
fi

# ---------------- 监控 gst 进程 ----------------
while true; do
    sleep 1
    alive=0
    for pid in "${GST_PIDS[@]}"; do
        kill -0 "$pid" 2>/dev/null && alive=$((alive + 1))
    done
    if [ "$alive" -eq 0 ]; then
        echo "警告: 所有 gst 进程已退出，停止" >&2
        cleanup
    fi
done
