#!/bin/bash
# =====================================================================
# run.sh - video_pipeline 启动脚本
# 设置 LD_LIBRARY_PATH 隔离加载依赖库，不污染系统
# =====================================================================
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# 优先使用本地 lib 目录的依赖库
export LD_LIBRARY_PATH="${SCRIPT_DIR}/lib:${LD_LIBRARY_PATH}"

# SDK 资源路径（供 DvsenseDriver 运行时读取配置）
export DVSENSE_SHARE="${SCRIPT_DIR}/share/DvsenseDriver"

# 切换到工作目录（配置文件中相对路径基于此）
cd "${SCRIPT_DIR}"

# 传入所有参数
exec "${SCRIPT_DIR}/video_pipeline" "$@"
