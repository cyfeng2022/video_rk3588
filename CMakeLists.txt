cmake_minimum_required(VERSION 3.10)
project(video_pipeline CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

set(CMAKE_CXX_FLAGS_RELEASE "-O2 -DNDEBUG")

# =====================================================================
# 依赖库查找（系统标准路径）
# =====================================================================

# 查找 RGA 库（librga）
find_library(RKRGA_LIB NAMES rga rga2 REQUIRED)
if(NOT RKRGA_LIB)
    message(FATAL_ERROR "librga not found")
endif()

# 查找 MPP 库（librockchip_mpp）
find_library(RKMPP_LIB NAMES rockchip_mpp mpp REQUIRED)
if(NOT RKMPP_LIB)
    message(FATAL_ERROR "librockchip_mpp not found")
endif()

# 查找 RKNN 库（librknnrt）- RK3588 NPU 推理运行时
find_library(RKNN_LIB NAMES rknnrt REQUIRED)
if(NOT RKNN_LIB)
    message(FATAL_ERROR "librknnrt not found (required for detection)")
endif()

# DvsenseDriver SDK（可选）
# 如果安装在自定义路径，可通过 -DDVSENSE_ROOT=/path/to/sdk 指定
if(NOT DVSENSE_ROOT)
    set(DVSENSE_ROOT "/usr")
endif()

# === 头文件搜索路径 ===
include_directories(
    ${CMAKE_SOURCE_DIR}/include
    /usr/include/rga        # im2d.h, rga.h, RgaApi.h
    /usr/include/rockchip   # rk_mpi.h, mpp_*.h
)

# === DvsenseDriver SDK 自动检测 ===
# SDK 提供 CMake 配置文件（DvsenseDriverConfig.cmake），声明了
#   DvsenseDriver::Driver -> 依赖 DvsenseDriver::Hal -> 依赖 DvsenseDriver::Base
# 的传递依赖关系。使用 find_package 可自动处理链接顺序与依赖。
find_package(DvsenseDriver COMPONENTS Driver QUIET)
if(DvsenseDriver_FOUND)
    set(HAVE_DVSENSE ON)
    add_definitions(-DHAVE_DVSENSE)
    message(STATUS "DvsenseDriver SDK found, DVS support enabled")
else()
    set(HAVE_DVSENSE OFF)
    message(WARNING "DvsenseDriver SDK not found, using DummyDvsSdk fallback")
endif()

# === 源文件 ===
set(SOURCES
    src/VideoCapture.cpp
    src/DmaHeap.cpp
    src/DvsCapture.cpp
    src/RGAConverter.cpp
    src/MPPEncoder.cpp
    src/StreamSender.cpp
    src/GstSender.cpp
    src/Pipeline.cpp
    src/Logger.cpp
    src/ConfigLoader.cpp
    src/SourceFactory.cpp
    src/Application.cpp
    src/WatchdogManager.cpp
    src/RknnDetector.cpp
    src/DetectorScheduler.cpp
    src/main.cpp
)

if(HAVE_DVSENSE)
    list(APPEND SOURCES src/DvsenseSdkAdapter.cpp)
endif()

# === spdlog：必须使用系统 libspdlog（与 DVS SDK 共用同一 registry）===
# DVS 动态库内部用 libspdlog.so 的 registry；若本程序用 header-only 自带的
# spdlog，会出现两份互不相通的 registry，DVS 日志无法写入我们的日志文件。
find_package(PkgConfig REQUIRED)
pkg_check_modules(SPDLOG REQUIRED IMPORTED_TARGET spdlog)
message(STATUS "spdlog: system libspdlog (shared with DVS SDK)")

# === GStreamer 可选依赖（用于 GstSender 后端）===
# 检测到 gstreamer-1.0 + gstreamer-app-1.0 时启用 -DHAVE_GSTREAMER
# 未安装时 GstSender.cpp 退化为 stub，仍可编译，仅 gst 后端不可用
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(GST IMPORTED_TARGET
        gstreamer-1.0 gstreamer-app-1.0)
    if(GST_FOUND)
        set(HAVE_GSTREAMER ON)
        add_definitions(-DHAVE_GSTREAMER)
        message(STATUS "GStreamer ${GST_gstreamer-1.0_VERSION} found, "
                       "gst backend enabled")
    else()
        message(WARNING "GStreamer not found, gst backend disabled "
                       "(socket backend still available)")
    endif()
endif()

# === NEON 加速开关 ===
# RK3588 (aarch64) 默认开启 NEON 加速 DVS 渲染
# 出问题或需对比验证时:cmake -DDVS_DISABLE_NEON=1 .. 一键回退标量
option(DVS_DISABLE_NEON "Force scalar fallback for DVS renderer" OFF)
if(DVS_DISABLE_NEON)
    add_definitions(-DDVS_DISABLE_NEON)
    message(STATUS "DVS NEON disabled, using scalar fallback")
endif()

add_executable(video_pipeline ${SOURCES})

# === 链接库 ===
target_link_libraries(video_pipeline
    PkgConfig::SPDLOG
    ${RKRGA_LIB}
    ${RKMPP_LIB}
    ${RKNN_LIB}
    pthread
    rt
)

if(HAVE_DVSENSE)
    target_link_libraries(video_pipeline DvsenseDriver::Driver)
endif()

if(HAVE_GSTREAMER)
    target_link_libraries(video_pipeline PkgConfig::GST)
endif()

# === 运行时库路径（rpath） ===
# 库在系统标准路径,通常不需要设置 rpath
# 如果有自定义库路径，可通过 -DRPATH_DIRS=/path1;/path2 指定
if(RPATH_DIRS)
    set_target_properties(video_pipeline PROPERTIES
        BUILD_RPATH "${RPATH_DIRS}"
        INSTALL_RPATH "${RPATH_DIRS}"
    )
endif()

