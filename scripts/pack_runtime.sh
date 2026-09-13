#!/bin/bash
# =====================================================================
# pack_runtime.sh - 仅打包运行时（可执行文件 + 依赖库 + 配置）
#
# 与 pack_deps.sh 的区别：
#   pack_deps.sh   - 打包源码+头文件+CMake+依赖，需在目标板重新编译
#   pack_runtime.sh - 打包已测试的可执行文件+运行时依赖，直接运行
#
# 用 ldd 自动提取完整依赖树，排除 glibc/gcc 核心库后全部打包。
# 部署到 /opt/video_pipeline/，用 LD_LIBRARY_PATH 隔离运行，不污染系统。
#
# 用法：
#   ./scripts/pack_runtime.sh            # 打包到 ./build/
#   ./scripts/pack_runtime.sh /tmp      # 打包到指定目录
# =====================================================================
set -uo pipefail

# ---------- 参数 ----------
SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
PROJECT_DIR=$(cd "${SCRIPT_DIR}/.." && pwd)
BUILD_DIR="${PROJECT_DIR}/build"
EXEC="${BUILD_DIR}/video_pipeline"
OUT_DIR=${1:-${BUILD_DIR}}
ARCH=$(uname -m)
PKG_NAME="video_pipeline_runtime_${ARCH}"
STAGE_DIR=$(mktemp -d)/${PKG_NAME}

echo "================================================"
echo " 打包运行时（可执行文件 + 依赖库 + 配置）"
echo " 架构      : ${ARCH}"
echo " 可执行    : ${EXEC}"
echo " 输出目录  : ${OUT_DIR}"
echo "================================================"

# ---------- 前置检查 ----------
if [[ ! -x "${EXEC}" ]]; then
    echo "ERROR: 可执行文件不存在: ${EXEC}"
    echo "   请先编译工程: cd build && cmake .. && make -j8"
    exit 1
fi

# ---------- 目录结构 ----------
INSTALL_PREFIX=/opt/video_pipeline
LIB_DIR=${STAGE_DIR}${INSTALL_PREFIX}/lib
SHARE_DIR=${STAGE_DIR}${INSTALL_PREFIX}/share
BIN_DIR=${STAGE_DIR}${INSTALL_PREFIX}
mkdir -p "${LIB_DIR}" "${BIN_DIR}"

# ---------- 1. 拷贝可执行文件 ----------
echo ""
echo "[1/5] 拷贝可执行文件"
cp -a "${EXEC}" "${BIN_DIR}/"
EXEC_SIZE=$(du -h "${EXEC}" | cut -f1)
echo "  OK: video_pipeline (${EXEC_SIZE})"

# ---------- 2. ldd 自动提取依赖库 ----------
echo ""
echo "[2/5] 用 ldd 自动提取依赖库"

# glibc / gcc 核心运行时，绝对不能覆盖目标板卡的
SYSTEM_CORE_PATTERN='libc\.so\.6|libm\.so\.6|libdl\.so\.2|libpthread\.so\.0|librt\.so\.1|libstdc\+\+\.so\.6|libgcc_s\.so\.1|libresolv\.so\.2|linux-vdso|ld-linux'

# 提取 ldd 输出中 "=> /path/to/lib.so.N" 的路径
LIB_PATHS=$(ldd "${EXEC}" 2>/dev/null | grep '=>' | awk '{print $3}' | grep -v '^$' | sort -u)

PACKAGED_COUNT=0
SKIPPED_COUNT=0
for lib in ${LIB_PATHS}; do
    # 跳过不存在的（如 linux-vdso）
    [[ -e "${lib}" ]] || continue
    libname=$(basename "${lib}")
    # 跳过 glibc/gcc 核心库
    if echo "${libname}" | grep -qE "${SYSTEM_CORE_PATTERN}"; then
        SKIPPED_COUNT=$((SKIPPED_COUNT+1))
        continue
    fi
    # cp -L 解引用符号链接，拷贝实际 .so.N 文件
    cp -L "${lib}" "${LIB_DIR}/" 2>/dev/null && PACKAGED_COUNT=$((PACKAGED_COUNT+1))
done
LIB_SIZE=$(du -sh "${LIB_DIR}" | cut -f1)
echo "  OK: 打包 ${PACKAGED_COUNT} 个依赖库（跳过 ${SKIPPED_COUNT} 个系统核心库）"
echo "  lib/ 大小: ${LIB_SIZE}"

# ---------- 3. 拷贝配置文件 ----------
echo ""
echo "[3/5] 拷贝配置文件"
for f in "${BUILD_DIR}"/*.json; do
    [[ -e "${f}" ]] || continue
    cp -a "${f}" "${BIN_DIR}/"
    fname=$(basename "${f}")
    echo "  OK: ${fname}"
done

# ---------- 4. 拷贝 DvsenseDriver 运行时资源 ----------
echo ""
echo "[4/5] 拷贝 DvsenseDriver 运行时资源"
SDK_SHARE=/usr/share/DvsenseDriver
if [[ -d "${SDK_SHARE}" ]]; then
    mkdir -p "${SHARE_DIR}/DvsenseDriver"
    # 排除 Samples 子目录（开发示例，运行时不需要，体积大）
    rsync -a --exclude=Samples/ "${SDK_SHARE}/" "${SHARE_DIR}/DvsenseDriver/" 2>/dev/null || true
    SHARE_SIZE=$(du -sh "${SHARE_DIR}" | cut -f1)
    echo "  OK: DvsenseDriver 资源（不含 Samples）"
    echo "  share/ 大小: ${SHARE_SIZE}"
else
    echo "  WARN: ${SDK_SHARE} 不存在（跳过）"
fi

# ---------- 5. 生成启动脚本和 service ----------
echo ""
echo "[5/5] 生成启动脚本和 service"
cp -a "${SCRIPT_DIR}/run.sh" "${BIN_DIR}/run.sh"
chmod +x "${BIN_DIR}/run.sh"
echo "  OK: run.sh"
cp -a "${SCRIPT_DIR}/video_pipeline.service" "${BIN_DIR}/video_pipeline.service"
echo "  OK: video_pipeline.service"
cp -a "${SCRIPT_DIR}/99-usb-authorized.rules" "${BIN_DIR}/99-usb-authorized.rules"
echo "  OK: 99-usb-authorized.rules"

# ---------- 打包 ----------
echo ""
echo "================================================"
echo " 打包目录结构："
du -sh "${BIN_DIR}"/* 2>/dev/null | sed 's/^/  /'
TOTAL_SIZE=$(du -sh "${BIN_DIR}" | cut -f1)
echo "  总计: ${TOTAL_SIZE}"
echo "================================================"

TARBALL="${OUT_DIR}/${PKG_NAME}.tar.gz"
mkdir -p "${OUT_DIR}"
echo "正在压缩到 ${TARBALL} ..."
tar -czf "${TARBALL}" -C "$(dirname "${STAGE_DIR}")" "${PKG_NAME}"

# 清理暂存目录
rm -rf "$(dirname "${STAGE_DIR}")"

echo ""
echo "OK: 打包完成"
echo "   产物: ${TARBALL}"
TARBALL_SIZE=$(du -h "${TARBALL}" | cut -f1)
echo "   大小: ${TARBALL_SIZE}"
echo ""
echo "部署步骤："
echo "   1. scp ${TARBALL} 目标板卡:/tmp/"
echo "   2. sudo tar -xzf /tmp/${PKG_NAME}.tar.gz -C /"
echo "   3. 运行: /opt/video_pipeline/run.sh"
echo ""
echo "   （无需编译，无需 apt install，解压即用）"
