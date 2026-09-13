#!/bin/bash
# =====================================================================
# pack_deps.sh - 打包 video_pipeline 工程的全部依赖
#
# 在已配置好的 RK3588 主机上运行，生成 video_pipeline_deps_<arch>.tar.gz
# 包含：librga / librockchip_mpp / DvsenseDriver SDK / GStreamer /
#       libyuv / ffmpeg / glib 等运行时依赖
#
# 用法：
#   ./scripts/pack_deps.sh            # 打包到 ./build/
#   ./scripts/pack_deps.sh /tmp       # 打包到指定目录
# =====================================================================
set -uo pipefail
# 注意：不使用 set -e，避免单个文件缺失导致整个打包中断

# ---------- 参数 ----------
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
OUT_DIR="${1:-${PROJECT_DIR}/build}"
ARCH="$(uname -m)"
PKG_NAME="video_pipeline_deps_${ARCH}"
STAGE_DIR="$(mktemp -d)/${PKG_NAME}"
mkdir -p "${STAGE_DIR}"

echo "================================================"
echo " 打包 video_pipeline 依赖"
echo " 架构      : ${ARCH}"
echo " 暂存目录  : ${STAGE_DIR}"
echo " 输出目录  : ${OUT_DIR}"
echo "================================================"

# ---------- 工具函数 ----------
# copy_file <src> <dst_dir> ：拷贝文件，保留符号链接关系
copy_file() {
    local src="$1" dst_dir="$2"
    [[ -e "${src}" ]] || { echo "  [WARN] 缺失: ${src}"; return 0; }
    mkdir -p "${dst_dir}"
    cp -aL "${src}" "${dst_dir}/" 2>/dev/null || cp -a "${src}" "${dst_dir}/" || true
    return 0
}

# copy_so_all <name> <dst_dir> ：拷贝 .so 全部版本（.so / .so.N / .so.N.M / .so.N.M.K）
# 使用 nullglob 兼容无匹配情况
copy_so_all() {
    local name="$1" dst_dir="$2"
    local found=0
    # 临时启用 nullglob，无匹配时返回空而非字面量
    local old_glob=$(shopt -p nullglob || true)
    shopt -s nullglob
    for dir in /usr/lib/aarch64-linux-gnu /usr/lib /lib/aarch64-linux-gnu /lib; do
        for f in "${dir}/${name}.so" "${dir}/${name}.so".* ; do
            [[ -e "${f}" ]] || continue
            mkdir -p "${dst_dir}"
            cp -aL "${f}" "${dst_dir}/" 2>/dev/null || cp -a "${f}" "${dst_dir}/"
            found=1
        done
    done
    eval "${old_glob}"
    [[ ${found} -eq 0 ]] && echo "  [WARN] 未找到库: ${name}"
    return 0
}

# copy_dir <src_dir> <dst_dir> ：递归拷贝目录
copy_dir() {
    local src_dir="$1" dst_dir="$2"
    [[ -d "${src_dir}" ]] || { echo "  [WARN] 缺失目录: ${src_dir}"; return 0; }
    mkdir -p "${dst_dir}"
    cp -a "${src_dir}/." "${dst_dir}/" 2>/dev/null || true
    return 0
}

echo ""
echo "[1/7] librga（库 + 头文件 + pkgconfig）"
copy_so_all librga "${STAGE_DIR}/usr/lib"
copy_dir /usr/include/rga "${STAGE_DIR}/usr/include/rga"
for pc in /usr/lib/pkgconfig/librga.pc /usr/lib/aarch64-linux-gnu/pkgconfig/librga.pc; do
    [[ -e "${pc}" ]] && { mkdir -p "${STAGE_DIR}/$(dirname ${pc})"; cp -a "${pc}" "${STAGE_DIR}${pc}"; }
done

echo "[2/7] librockchip_mpp（库 + 头文件 + pkgconfig）"
copy_so_all librockchip_mpp "${STAGE_DIR}/usr/lib"
copy_so_all librockchip_vpu "${STAGE_DIR}/usr/lib"  # 可选依赖
copy_dir /usr/include/rockchip "${STAGE_DIR}/usr/include/rockchip"
for pc in rockchip_mpp.pc rockchip_vpu.pc; do
    for dir in /usr/lib/aarch64-linux-gnu/pkgconfig /usr/lib/pkgconfig; do
        [[ -e "${dir}/${pc}" ]] && { mkdir -p "${STAGE_DIR}${dir}"; cp -a "${dir}/${pc}" "${STAGE_DIR}${dir}/"; }
    done
done

echo "[3/7] DvsenseDriver SDK（库 + 头文件 + CMake 配置 + 资源）"
# 库：3 个组件 + 全部版本（Driver / Hal / Base 三者都必需打包）
for name in libDvsenseDriver libDvsenseHal libDvsenseBase; do
    copy_so_all "${name}" "${STAGE_DIR}/usr/lib"
done
# 头文件：3 个组件目录（DvsenseDriver / DvsenseHal / DvsenseBase）
#   DvsenseDriver 头文件被工程直接包含
#   DvsenseHal / DvsenseBase 头文件被 DvsenseDriver 头文件递归包含，也必须打包
for dir in /usr/include/DvsenseDriver /usr/include/DvsenseHal /usr/include/DvsenseBase; do
    [[ -d "${dir}" ]] && copy_dir "${dir}" "${STAGE_DIR}${dir}"
done
# CMake 配置
copy_dir /usr/share/cmake/DvsenseDriver "${STAGE_DIR}/usr/share/cmake/DvsenseDriver"
# 资源数据
copy_dir /usr/share/DvsenseDriver "${STAGE_DIR}/usr/share/DvsenseDriver"

echo "[4/7] GStreamer（库 + 头文件 + pkgconfig）"
# 核心 .so 库
for name in libgstreamer-1.0 libgstapp-1.0 libgstbase-1.0 \
            libgstvideo-1.0 libgstrtp-1.0 libgstsdp-1.0 libgstnet-1.0 \
            libgobject-2.0 libglib-2.0 libgmodule-2.0 libgio-2.0; do
    copy_so_all "${name}" "${STAGE_DIR}/usr/lib"
done
# 头文件
copy_dir /usr/include/gstreamer-1.0 "${STAGE_DIR}/usr/include/gstreamer-1.0"
copy_dir /usr/include/glib-2.0 "${STAGE_DIR}/usr/include/glib-2.0"
[[ -d /usr/lib/aarch64-linux-gnu/glib-2.0 ]] && \
    copy_dir /usr/lib/aarch64-linux-gnu/glib-2.0 "${STAGE_DIR}/usr/lib/aarch64-linux-gnu/glib-2.0"
# pkgconfig
mkdir -p "${STAGE_DIR}/usr/lib/aarch64-linux-gnu/pkgconfig"
for pc in /usr/lib/aarch64-linux-gnu/pkgconfig/gstreamer-1.0.pc \
          /usr/lib/aarch64-linux-gnu/pkgconfig/gstreamer-app-1.0.pc \
          /usr/lib/aarch64-linux-gnu/pkgconfig/gstreamer-base-1.0.pc \
          /usr/lib/aarch64-linux-gnu/pkgconfig/glib-2.0.pc \
          /usr/lib/aarch64-linux-gnu/pkgconfig/gobject-2.0.pc; do
    [[ -e "${pc}" ]] && cp -a "${pc}" "${STAGE_DIR}/usr/lib/aarch64-linux-gnu/pkgconfig/"
done

echo "[5/7] DvsenseDriver 运行时依赖（libfmt + libspdlog + libyuv + ffmpeg + glib）"
# DvsenseDriver SDK 链接的运行时依赖：
#   libfmt8 (≥8.1.1)      - {fmt} 格式化库
#   libspdlog1-fmt8       - spdlog 日志库（fmt8 变体，实际为 libspdlog.so.1）
#   libyuv0               - YUV 图像处理
# 缺失会导致 dpkg 安装 libDvsenseDriver-dev 时报 unmet dependencies
for name in libfmt libspdlog; do
    copy_so_all "${name}" "${STAGE_DIR}/usr/lib"
done
# libyuv
copy_so_all libyuv "${STAGE_DIR}/usr/lib"
# ffmpeg（video_pipeline 通过 libyuv 间接依赖）
for name in libavcodec libavformat libavutil libswscale libswresample; do
    copy_so_all "${name}" "${STAGE_DIR}/usr/lib"
done
# glib 补充运行时
for name in libgthread-2.0 libpcre; do
    copy_so_all "${name}" "${STAGE_DIR}/usr/lib"
done

# 补充头文件：spdlog / fmt / libyuv（开发用）
# spdlog 是 header-only，libyuv 头文件供工程包含
for dir in /usr/include/spdlog /usr/include/fmt /usr/include/libyuv; do
    [[ -d "${dir}" ]] && copy_dir "${dir}" "${STAGE_DIR}${dir}"
done

echo "[6/7] 系统库（pthread + rt，运行时）"
copy_so_all libpthread "${STAGE_DIR}/usr/lib"
copy_so_all librt "${STAGE_DIR}/usr/lib"

echo "[7/7] 工程源码与构建脚本"
# 拷贝工程源码（排除 build 产物与 git 记录）
mkdir -p "${STAGE_DIR}/opt/video_pipeline"
rsync -a --exclude='build/' --exclude='.git/' --exclude='*.o' \
         --exclude='dvs_recording/' --exclude='*.raw' \
         "${PROJECT_DIR}/" "${STAGE_DIR}/opt/video_pipeline/"

# 拷贝部署脚本
mkdir -p "${STAGE_DIR}/opt/video_pipeline/scripts"
cp -a "${SCRIPT_DIR}/deploy_deps.sh" "${STAGE_DIR}/opt/video_pipeline/scripts/" 2>/dev/null || true

# ---------- 打包 ----------
echo ""
echo "================================================"
echo " 打包目录结构："
du -sh "${STAGE_DIR}"/* 2>/dev/null | sed 's/^/   /'
echo "================================================"

TARBALL="${OUT_DIR}/${PKG_NAME}.tar.gz"
mkdir -p "${OUT_DIR}"
echo "正在压缩到 ${TARBALL} ..."
tar -czf "${TARBALL}" -C "$(dirname "${STAGE_DIR}")" "${PKG_NAME}"

# 清理暂存目录
rm -rf "$(dirname "${STAGE_DIR}")"

echo ""
echo "✅ 打包完成"
echo "   产物: ${TARBALL}"
echo "   大小: $(du -h "${TARBALL}" | cut -f1)"
echo ""
echo "部署步骤："
echo "   1. scp ${TARBALL} <目标板卡>:/tmp/"
echo "   2. 在目标板卡执行: tar -xzf /tmp/${PKG_NAME}.tar.gz -C /"
echo "   3. 执行部署脚本:   /opt/video_pipeline/scripts/deploy_deps.sh"
echo "   4. 编译工程:        cd /opt/video_pipeline/build && cmake .. && make -j8"
