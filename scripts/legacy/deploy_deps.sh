#!/bin/bash
# =====================================================================
# deploy_deps.sh - 在目标 RK3588 板卡上部署 video_pipeline 依赖
#
# 前置条件：已执行
#   tar -xzf video_pipeline_deps_aarch64.tar.gz -C /
#
# 本脚本完成：
#   1. 校验依赖完整性
#   2. 补建缺失的 .so 开发链接符（libpthread.so / librt.so 等）
#   3. 刷新动态链接器缓存（ldconfig）
#   4. 校验 pkg-config / cmake 能否找到依赖
#   5. 尝试编译 video_pipeline 工程
#
# 用法：
#   sudo ./deploy_deps.sh             # 仅部署 + 校验
#   sudo ./deploy_deps.sh --build     # 部署 + 校验 + 编译
# =====================================================================
set -uo pipefail

BUILD_MODE=0
[[ "${1:-}" == "--build" ]] && BUILD_MODE=1

PASS=0
FAIL=0
ok()   { echo "  ✅ $1"; PASS=$((PASS+1)); }
fail() { echo "  ❌ $1"; FAIL=$((FAIL+1)); }
warn() { echo "  ⚠️  $1"; }

echo "================================================"
echo " video_pipeline 依赖部署校验"
echo " 主机: $(hostname) ($(uname -m))"
echo " 时间: $(date '+%Y-%m-%d %H:%M:%S')"
echo "================================================"

# ---------- 1. 校验库文件 ----------
echo ""
echo "[1/5] 校验动态库文件存在性"
check_lib() {
    local name="$1"
    # 在多个常见路径下查找
    for dir in /usr/lib /usr/lib/aarch64-linux-gnu /lib /lib/aarch64-linux-gnu; do
        if ls "${dir}/${name}".so* >/dev/null 2>&1; then
            ok "${name} ($(ls ${dir}/${name}.so* 2>/dev/null | head -1))"
            return 0
        fi
    done
    fail "${name} 未找到"
}
check_lib librga
check_lib librockchip_mpp
check_lib libDvsenseDriver
check_lib libDvsenseHal
check_lib libDvsenseBase
# DvsenseDriver 运行时依赖（dpkg 安装 libDvsenseDriver-dev 时必需）
check_lib libfmt
check_lib libspdlog
check_lib libyuv
check_lib libgstreamer-1.0
check_lib libgstapp-1.0
check_lib libgstbase-1.0
check_lib libavcodec
check_lib libavformat
check_lib libavutil

# ---------- 2. 补建缺失的开发链接符 ----------
echo ""
echo "[2/5] 补建缺失的 .so 开发链接符"
# 在多路径下补链接：找到 .so.N 主版本，创建 .so -> .so.N
ensure_dev_link() {
    local name="$1"
    local found=0
    for dir in /usr/lib /usr/lib/aarch64-linux-gnu; do
        # 已存在 .so 即跳过
        [[ -e "${dir}/${name}.so" ]] && { found=1; break; }
        # 查找 .so.N（优先取最大版本号）
        local target=$(ls "${dir}/${name}.so."* 2>/dev/null | sort -V | tail -1)
        if [[ -n "${target}" ]]; then
            ln -sf "$(basename ${target})" "${dir}/${name}.so"
            ok "创建链接 ${dir}/${name}.so -> $(basename ${target})"
            found=1
            break
        fi
    done
    [[ ${found} -eq 0 ]] && warn "${name}.so 开发链接未建立（可能静态链接或非必要）"
}
ensure_dev_link libpthread
ensure_dev_link librt
ensure_dev_link librga
ensure_dev_link librockchip_mpp
ensure_dev_link libDvsenseDriver
ensure_dev_link libDvsenseHal
ensure_dev_link libDvsenseBase
ensure_dev_link libfmt
ensure_dev_link libspdlog
ensure_dev_link libyuv
ensure_dev_link libgstreamer-1.0
ensure_dev_link libgstapp-1.0

# ---------- 3. 校验头文件 ----------
echo ""
echo "[3/5] 校验头文件目录"
check_header() {
    local path="$1"
    [[ -d "${path}" ]] && ok "${path}" || fail "${path} 缺失"
}
check_header /usr/include/rga
check_header /usr/include/rockchip
check_header /usr/include/DvsenseDriver
check_header /usr/include/DvsenseHal
check_header /usr/include/DvsenseBase
check_header /usr/include/gstreamer-1.0
check_header /usr/include/glib-2.0

# ---------- 4. 刷新动态链接器缓存 ----------
echo ""
echo "[4/5] 刷新动态链接器缓存 (ldconfig)"
if command -v ldconfig >/dev/null 2>&1; then
    ldconfig
    ok "ldconfig 完成"
else
    warn "ldconfig 命令不可用，可能需要手动设置 LD_LIBRARY_PATH"
fi

# 校验关键库可被 dlopen 加载
check_ld() {
    local name="$1"
    if ldconfig -p 2>/dev/null | grep -q "${name}.so"; then
        ok "${name} 已注册到 ld 缓存"
    else
        warn "${name} 未在 ld 缓存中（运行时可能需 LD_LIBRARY_PATH）"
    fi
}
check_ld librga
check_ld librockchip_mpp
check_ld libDvsenseDriver

# ---------- 5. 校验 pkg-config / cmake ----------
echo ""
echo "[5/5] 校验 pkg-config 与 CMake 配置"
if command -v pkg-config >/dev/null 2>&1; then
    if pkg-config --exists librga 2>/dev/null; then
        ok "pkg-config: librga"
    else
        warn "pkg-config 找不到 librga（可能 .pc 文件路径不在 PKG_CONFIG_PATH）"
        echo "     尝试: export PKG_CONFIG_PATH=/usr/lib/pkgconfig:/usr/lib/aarch64-linux-gnu/pkgconfig"
    fi
    if pkg-config --exists gstreamer-1.0 2>/dev/null; then
        ok "pkg-config: gstreamer-1.0"
    else
        warn "pkg-config 找不到 gstreamer-1.0"
    fi
else
    warn "pkg-config 未安装"
fi

# CMake 配置校验
if [[ -d /usr/share/cmake/DvsenseDriver ]]; then
    ok "CMake: DvsenseDriver 配置存在"
else
    fail "CMake: DvsenseDriver 配置缺失 (/usr/share/cmake/DvsenseDriver)"
fi

# ---------- 编译测试 ----------
if [[ ${BUILD_MODE} -eq 1 ]]; then
    echo ""
    echo "[编译] 尝试编译 video_pipeline 工程"
    PROJECT_DIR="/opt/video_pipeline"
    if [[ ! -d "${PROJECT_DIR}" ]]; then
        PROJECT_DIR="/home/firefly/dvsense/video_pipeline"
    fi
    if [[ -f "${PROJECT_DIR}/CMakeLists.txt" ]]; then
        mkdir -p "${PROJECT_DIR}/build"
        cd "${PROJECT_DIR}/build"
        echo "  执行 cmake .."
        if cmake .. 2>&1 | tee /tmp/cmake.log | grep -E "DvsenseDriver SDK found|GStreamer.*found|error"; then
            ok "cmake 配置成功"
        else
            warn "cmake 输出见 /tmp/cmake.log"
        fi
        echo "  执行 make -j$(nproc)"
        if make -j$(nproc) 2>&1 | tee /tmp/make.log | tail -3; then
            ok "make 编译成功"
            ls -lh video_pipeline 2>/dev/null
        else
            fail "make 编译失败，见 /tmp/make.log"
        fi
    else
        fail "未找到工程目录 ${PROJECT_DIR}"
    fi
fi

# ---------- 总结 ----------
echo ""
echo "================================================"
echo " 部署校验总结"
echo "   通过: ${PASS}"
echo "   失败: ${FAIL}"
echo "   警告: (见上方 ⚠️  项)"
echo "================================================"
if [[ ${FAIL} -gt 0 ]]; then
    echo "❌ 存在失败项，请根据上方提示修复"
    exit 1
fi
echo "✅ 依赖部署完成"
if [[ ${BUILD_MODE} -eq 0 ]]; then
    echo ""
    echo "如需编译工程，执行："
    echo "   sudo ./deploy_deps.sh --build"
fi
