# Video Pipeline — RK3568/RK3588 硬件加速实时视频处理工程

基于 Rockchip RGA + MPP 实现的零拷贝实时视频处理流水线，支持**多路通道并行**运行（如 USB 摄像头 + DVS 事件相机同时工作），每路通道独立配置采集、编码、网络参数，输出 H.264 码流传输到服务器端做算法处理。

## 目录

- [工程概述](#工程概述)
- [架构设计](#架构设计)
- [数据处理流程](#数据处理流程)
- [模块详解](#模块详解)
- [H.264 编码参数详解](#h264-编码参数详解)
- [看门狗功能](#看门狗功能)
- [接收端（Receiver）](#接收端receiver)
- [常见日志说明](#常见日志说明)
- [编译与运行](#编译与运行)
- [扩展指南](#扩展指南)

---

## 工程概述

### 设计目标

在 RK3568/RK3588 平台上实现**端到端零拷贝**的实时视频处理流水线：

```
视频采集 → RGA格式转换 → MPP H.264编码 → TCP网络传输
```

### 核心特性

| 特性 | 实现方式 |
|------|----------|
| **零拷贝** | dma-buf fd 全程传递，CPU 无数据搬移 |
| **硬件加速** | RGA2 做 2D 格式转换，MPP 做硬件编码 |
| **多线程流水线** | 4 级流水线并行，BlockingQueue 连接 |
| **多数据源** | V4L2 摄像头 + DVS 事件相机，抽象接口统一 |
| **低延迟** | 无 B 帧编码、TCP_NODELAY、队列容量可控 |
| **可配置日志** | spdlog 异步日志，JSON 配置，控制台+文件双输出 |

### 平台依赖

| 依赖 | 路径 | 说明 |
|------|------|------|
| librga | `rkrga/rkrga_build/librga.so.2.1.0` | RGA 2D 加速器用户空间驱动 |
| librockchip_mpp | `rkmpp/rkmpp_build/mpp/librockchip_mpp.so.0` | MPP 硬件编解码平台 |
| DvsenseDriver SDK | `dvsense_install_RK3568/` | DVS 事件相机 SDK（可选） |
| spdlog | `include/spdlog/` | 高性能日志库（已内置） |
| nlohmann/json | `include/nlohmann/` | JSON 解析库（已内置） |

---

## 架构设计

### 分层架构

```
┌─────────────────────────────────────────────────────┐
│                    应用层 (main.cpp)                  │
│              参数解析 / 日志初始化 / 流水线控制          │
├─────────────────────────────────────────────────────┤
│                   流水线层 (Pipeline)                  │
│         多线程编排 / 队列管理 / 生命周期控制             │
├──────────┬──────────┬──────────┬────────────────────┤
│  数据源层  │ RGA转换层 │ MPP编码层 │    网络传输层       │
│IVideoSource│RGAConverter│MPPEncoder│  StreamSender    │
│  ├V4L2    │  im2d API │  MPI API  │  TCP + 帧封装     │
│  └DVS     │           │           │                  │
├──────────┴──────────┴──────────┴────────────────────┤
│                   基础设施层                           │
│    DmaHeap (dma-buf分配) / Logger / BlockingQueue    │
├─────────────────────────────────────────────────────┤
│              Rockchip BSP 内核驱动层                   │
│    /dev/rga  /dev/mpp_service  /dev/dma_heap  /dev/video0 │
└─────────────────────────────────────────────────────┘
```

### 模块依赖关系

```
main.cpp
  └── Pipeline
        ├── IVideoSource (抽象接口)
        │     ├── VideoCapture    (V4L2 MMAP + EXPBUF)
        │     └── DvsCapture      (事件累积 + dma-buf渲染)
        │           └── IDvsSdk (抽象接口)
        │                 └── DvsenseSdkAdapter (DvsenseDriver SDK)
        │
        ├── RGAConverter  (im2d API, dma-buf池)
        ├── MPPEncoder    (MPI API, 异步编码)
        ├── StreamSender  (TCP, 帧封装协议)
        │
        └── BlockingQueue × 3  (cap_queue / nv12_queue / enc_queue)
```

### 关键设计原则

1. **接口抽象**：`IVideoSource` 和 `IDvsSdk` 隔离数据源差异，下游模块不感知采集方式
2. **零拷贝贯穿**：所有帧数据以 `dma-buf fd` 形式在模块间传递，`DmaBuffer` 结构统一管理
3. **线程隔离**：每个模块独立线程，通过有界 `BlockingQueue` 连接，避免共享状态
4. **资源池化**：RGA 目标 buffer 和 DVS 渲染 buffer 预分配循环复用，避免运行时分配
5. **优雅退出**：EOS 帧从 Pipeline 顶部逐级传递，确保所有模块有序停止

---

## 数据处理流程

### 整体数据流

工程支持**多路通道并行**，每路通道是独立的 {采集→RGA→MPP→网络} 流水线：

```
通道1: USB 摄像头                    通道2: DVS 事件相机
┌─────────────┐     ┌────────┐     ┌─────────────┐     ┌────────┐
│ VideoCapture│     │  RGA   │     │  DvsCapture │     │  RGA   │
│  V4L2 YUYV  │────▶│YUYV    │────▶│ 事件渲染BGR │────▶│BGR     │
│  /dev/video0│     │→NV12   │     │ dma-buf渲染 │     │→NV12   │
└─────────────┘     └────────┘     └─────────────┘     └────────┘
                         │                                   │
                    ┌────────┐                          ┌────────┐
                    │  MPP   │                          │  MPP   │
                    │ H.264  │                          │ H.264  │
                    └────────┘                          └────────┘
                         │                                   │
                    ┌────────┐                          ┌────────┐
                    │ Sender │                          │ Sender │
                    │TCP:8080│                          │TCP:8081│
                    └────────┘                          └────────┘
                         │                                   │
                         ▼                                   ▼
                    ┌──────────────────────────────────────────┐
                    │           服务器端算法处理                 │
                    └──────────────────────────────────────────┘
```

每路通道由独立的 `Pipeline` 实例管理，内部 4 个线程并行：

```
┌─────────────┐     ┌─────────────┐     ┌─────────────┐     ┌─────────────┐
│  采集线程    │     │  转换线程    │     │  编码线程    │     │  发送线程    │
│             │     │             │     │             │     │             │
│ V4L2 DQBUF  │     │ importbuffer│     │ buffer_import│    │  帧封装      │
│ → dma-buf   │────▶│ imcvtcolor  │────▶│ encode_put  │────▶│  TCP发送     │
│ DVS 渲染    │ cap │ → dst fd    │ nv12│ encode_get  │ enc │             │
│ → dma-buf   │queue│             │queue│ → H.264 NAL │queue│             │
└─────────────┘     └─────────────┘     └─────────────┘     └─────────────┘
```

### V4L2 模式零拷贝路径

```
1. V4L2 MMAP 采集         VIDIOC_DQBUF → buffers[i].start (mmap地址)
2. 导出 dma-buf fd         VIDIOC_EXPBUF → buffers[i].dma_fd
3. 构造 DmaBuffer(fd)      shared_ptr 析构时自动 QueueBuffer 归还V4L2
4. RGA importbuffer_fd     硬件通过 fd 读取源数据（零拷贝）
5. RGA imcvtcolor          硬件转换 YUYV→NV12，写入预分配的 dst dma-buf
6. MPP mpp_buffer_import   硬件通过 fd 读取 NV12 数据（零拷贝）
7. MPP encode              硬件编码输出 H.264 NAL 单元
8. TCP 发送                码流数据拷贝到网络缓冲区（唯一的 CPU 拷贝）
```

### DVS 事件相机模式零拷贝路径

```
1. DvsenseSdkAdapter       SDK异步回调 → Event2D* 事件流
2. 双缓冲收集              回调线程写入 write_buf_，PollEvents swap取出
3. 事件转换                Event2D{x,y,polarity,timestamp} → DvsEvent
4. 事件累积                IEventRenderer::Accumulate() 累积到像素图
5. dma-buf mmap 渲染       Render() 直接写入 dma-buf 的 mmap 虚拟地址
   ├── DmaHeap::Alloc      /dev/dma_heap 分配物理连续内存
   ├── DmaHeap::Map        mmap 映射到用户空间
   ├── CPU写入渲染结果      直接写 mmap 地址（零拷贝关键）
   └── SyncBegin/SyncEnd   DMA-BUF缓存同步
6. RGA importbuffer_fd     硬件通过 fd 读取渲染结果（零拷贝）
7. 后续同 V4L2 模式步骤 5-8
```

### 帧封装协议（网络传输）

```
| magic(4B) | size(4B) | pts(8B) | keyframe(1B) | data(size B) |
| "RKH2"    | 码流长度  | 时间戳   | 1=关键帧     | H.264 NAL    |

字节序：大端（网络字节序，htobe32/htobe64）
```

首个关键帧自带 SPS/PPS（MPP `HEADER_MODE_EACH_IDR`），客户端可随时接入解码。

### 线程模型

```
主线程
  ├── Pipeline::Start() 启动4个工作线程
  │
  ├── CaptureThread      采集/渲染 → cap_queue (容量3)
  ├── ConverterThread    RGA转换   → nv12_queue (容量3)
  ├── EncoderThread      MPP编码   → enc_queue (容量3)
  └── SenderThread       TCP发送

队列容量=3：控制端到端延迟（最多缓冲3帧），满则丢帧（实时性优先）
```

### EOS 优雅退出流程

```
Pipeline::Stop()
  1. src->Stop()              停止采集（不再产生新帧）
  2. cap_queue->Push(EOS)     推送 EOS 标志帧
  3. converter->Stop()        converter 处理到 EOS → 向 nv12_queue 传递 EOS → 退出
  4. cap_queue->Stop()        队列停止
  5. encoder->Stop()          encoder 处理到 EOS → 向 enc_queue 传递 EOS → 退出
  6. nv12_queue->Stop()
  7. sender->Stop()           sender 处理到 EOS → 退出
  8. enc_queue->Stop()
```

---

## 模块详解

### common.h — 公共数据结构

| 结构 | 说明 |
|------|------|
| `PixelFmt` | 像素格式枚举（YUYV/BGR888/RGB888/NV12） |
| `FrameInfo` | 帧信息（宽/高/stride/格式） |
| `DmaBuffer` | dma-buf 封装（fd/size/ptr），shared_ptr 管理生命周期 |
| `Frame` | 视频帧（DmaBuffer + pts + eos标志） |
| `EncPacket` | 编码码流包（data/size/pts/keyframe/eos） |
| `BlockingQueue<T>` | 线程安全有界阻塞队列（支持超时/停止/EOS） |

### IVideoSource — 视频源抽象接口

```cpp
class IVideoSource {
    virtual bool Open() = 0;
    virtual bool Start(BlockingQueue<Frame>* out_queue) = 0;
    virtual void Stop() = 0;
    virtual const FrameInfo& GetFrameInfo() const = 0;
};
```

下游模块通过此接口访问数据源，不感知具体采集方式。

### VideoCapture — V4L2 摄像头采集

- V4L2 MMAP 方式采集，`VIDIOC_EXPBUF` 导出 dma-buf fd
- 4 个 V4L2 buffer 循环复用，shared_ptr 析构时自动 `QueueBuffer`
- 支持 YUYV / BGR888 / RGB888 输入格式

### DvsCapture — DVS 事件相机采集

- 事件累积渲染：`IEventRenderer` 接口可替换渲染算法
- `DefaultBgrRenderer`：正极性→红色，负极性→蓝色，带时间衰减
- dma-buf 池预分配 + mmap，渲染直接写入物理连续内存
- 按目标帧率定时渲染输出

### DvsenseSdkAdapter — Dvsense SDK 适配器

- 实现 `IDvsSdk` 接口，封装 DvsenseDriver SDK
- 支持两种事件采集模式（通过 config.json 配置）：
  - **异步模式 (ASYNC)**：SDK 回调线程写入 `write_buf_`，PollEvents 用 swap 取出，mutex 持有时间 O(1)
  - **同步模式 (SYNC)**：PollEvents 调用 `getNextBatch` 阻塞获取，无内部缓冲，逻辑最简
- `Event2D` → `DvsEvent` 字段转换（polarity: 0/1 → -1/+1）
- 模式选择通过 `SetMode(DvsMode::ASYNC/SYNC)` 配置

### RGAConverter — RGA 硬件格式转换

- 使用 im2d API（`importbuffer_fd` + `imcvtcolor`）
- 源格式自适应（YUYV/BGR/RGB → NV12）
- 目标 dma-buf 池预分配循环复用
- stride 对齐（16 字节对齐，RGA 硬件要求）
- **USB fallback 路径**：USB 摄像头 V4L2 dma-buf 可能非物理连续（vmalloc），`importbuffer_fd` 失败时自动回退到 mmap+memcpy 到 CMA buffer 再 import，每帧仅增加一次 memcpy 开销

### MPPEncoder — MPP 硬件 H.264 编码

- 使用 MPI 接口（`mpp_create` + `mpp_init` + `encode_put_frame` + `encode_get_packet`）
- **异步编码**：`encode_put_frame` 非阻塞提交，`encode_get_packet` 循环获取结果
- `HEADER_MODE_EACH_IDR`：每个 IDR 帧自带 SPS/PPS，客户端可随时接入
- 低延迟配置：无 B 帧、CBR 码控、GOP 可配
- 支持 `ForceKeyFrame()` 强制 IDR 请求

### StreamSender — TCP 网络传输

- 自定义帧封装协议（magic + size + pts + keyframe + data）
- 大端字节序（`htobe32`/`htobe64`），跨平台兼容
- 自动重连机制，`TCP_NODELAY` 禁用 Nagle 降低延迟
- 帧丢弃策略：发送失败时重新入队或丢弃

### Pipeline — 流水线管理

- 4 级流水线编排：数据源 → RGA → MPP → 网络
- 有界队列连接（默认容量 3），控制延迟与内存
- EOS 逐级传递确保优雅退出
- 支持外部注入 `IVideoSource`（灵活扩展）
- **看门狗喂狗传递**：通过 `SetWatchdogFeed()` 将喂狗回调传递给数据源，每帧产出时自动调用

### DmaHeap — dma-buf 分配工具

- 通过 `/dev/dma_heap/linux,cma` 分配物理连续内存
- `MappedDmaBuffer`：分配 + mmap 一步到位，CPU 可直接写入
- `SyncBegin`/`SyncEnd`：DMA-BUF 缓存同步（CPU 写入后通知硬件读取）

### Logger — 日志系统

- spdlog 异步日志（独立日志线程，8192 条消息队列）
- 双输出：控制台（彩色）+ 文件（轮转，50MB×5）
- JSON 配置文件（`config.json`）
- 宏定义：`LOG_DEBUG` / `LOG_INFO` / `LOG_WARN` / `LOG_ERROR`

---

## H.264 编码参数详解

本节讲解 H.264 编码器的关键参数对画质、延迟、码率的影响，以及各字段值的设定依据。以下参数同时适用于软件编码（FFmpeg/x264）和硬件编码（Rockchip MPP），标注差异处。

### 参数总览

```json
{
    "bit_rate": 15000000,
    "gop_size": 30,
    "max_b_frames": 0,
    "profile": "high",
    "level": "4.0",
    "preset": "ultrafast",
    "tune": "zerolatency",
    "rc_mode": "cbr",
    "sw_pix_fmt": "nv12"
}
```

### 逐字段详解

#### `bit_rate`: 15000000 (15 Mbps)

| 项目 | 说明 |
|------|------|
| **含义** | 编码器目标输出码率，单位 bps（比特/秒） |
| **影响** | 值越高画质越好、占用带宽越大；值过低会出现块效应、模糊 |
| **设定依据** | 按分辨率×帧率估算：1080p@30fps 通常需 8-15Mbps 才能保证清晰度；720p@30fps 需 4-8Mbps。公式：`bitrate ≈ width × height × fps × 0.1`（经验系数，视内容复杂度调整） |
| **MPP 对应** | `mpp_enc_cfg_set_s32(cfg, "rc:bps_target", bitrate)`，同时设置 `bps_max = bitrate × 1.5`、`bps_min = bitrate / 2` |

**分辨率与码率参考表**：

| 分辨率 | 帧率 | 推荐码率 | 适用场景 |
|--------|------|---------|---------|
| 640×480 | 30 | 2-4 Mbps | USB 摄像头（本工程 usb_camera 通道） |
| 1280×720 | 30 | 4-8 Mbps | DVS 事件相机（本工程 dvs_camera 通道） |
| 1920×1080 | 30 | 8-15 Mbps | 高清监控 |
| 1920×1080 | 60 | 15-25 Mbps | 高帧率场景 |

#### `gop_size`: 30

| 项目 | 说明 |
|------|------|
| **含义** | GOP（Group of Pictures）长度，即两个 I 帧之间的间隔 |
| **影响** | 值越大压缩率越高（I 帧体积大，少了省码率），但随机接入延迟增大、抗丢包能力下降；值过小则码率浪费 |
| **设定依据** | 实时流通常设为帧率的 1-2 倍（30fps → GOP=30~60）。GOP=30 意味着每秒 1 个 I 帧，端到端延迟可控在 1 秒内。监控场景可用 60-120，直播用 30-60 |
| **MPP 对应** | `mpp_enc_cfg_set_s32(cfg, "rc:gop", gop_size)` |

**GOP 与延迟关系**：

```
GOP=30 (1秒1个I帧)   → 客户端接入最长等 1 秒 → 实时流推荐
GOP=60 (2秒1个I帧)   → 客户端接入最长等 2 秒 → 监控可接受
GOP=300 (10秒1个I帧) → 压缩率高但接入慢     → 点播/存储场景
```

#### `max_b_frames`: 0

| 项目 | 说明 |
|------|------|
| **含义** | 两个 P/I 帧之间最多插入的 B 帧数量 |
| **影响** | B 帧压缩率高（可参考前后帧），但引入编码延迟（需缓存后续帧才能编码当前帧）。`max_b_frames=0` 表示只用 I/P 帧，**零编码延迟** |
| **设定依据** | 实时流必须设为 0。B 帧需要"先收到未来帧再编码当前帧"，引入至少 1 帧延迟。对于算法处理场景，延迟比压缩率更重要 |
| **MPP 对应** | MPP 硬件编码器默认不支持 B 帧（RK3568 VENC 仅 I/P），无需配置 |

**B 帧对延迟的影响**：

```
max_b_frames=0:  I P P P P P  → 编码即时，0 帧延迟（实时推荐）
max_b_frames=1:  I B P B P B  → 编码 P 需等下一个 P，1 帧延迟
max_b_frames=2:  I B B P B B  → 2 帧延迟（点播可用）
```

#### `profile`: "high"

| 项目 | 说明 |
|------|------|
| **含义** | H.264 Profile 定义编码工具集的子集 |
| **影响** | High > Main > Baseline，Profile 越高压缩效率越好，但解码端要求也越高 |
| **设定依据** | `high` 支持 8x8 变换、CABAC 熵编码等高级工具，比 baseline 省约 10-15% 码率。现代解码器（包括移动端）均支持 High Profile，无需降级 |
| **MPP 对应** | `mpp_enc_cfg_set_s32(cfg, "h264:profile", 100)`，数值映射：66=Baseline, 77=Main, 100=High |

**Profile 对比**：

| Profile | 数值 | 特性 | 适用场景 |
|---------|------|------|---------|
| Baseline | 66 | 无 B 帧、无 CABAC、无 8x8 变换 | 老旧设备、低延迟移动端 |
| Main | 77 | 支持 CABAC、B 帧 | 标清电视广播 |
| **High** | **100** | **8x8 变换、量化矩阵** | **通用推荐（本工程）** |

#### `level`: "4.0"

| 项目 | 说明 |
|------|------|
| **含义** | H.264 Level 定义解码器的最大处理能力（分辨率、帧率、码率上限） |
| **影响** | Level 限制解码器所需 buffer 大小和处理速度。Level 过低解码器无法处理高分辨率/高帧率 |
| **设定依据** | Level 4.0 支持 1920×1080@30fps（Max 245760 macroblocks/s）。1080p@30fps 选 4.0，720p 选 3.1，4K@30fps 选 5.1 |
| **MPP 对应** | `mpp_enc_cfg_set_s32(cfg, "h264:level", 40)`，数值 ×10（4.0 → 40） |

**Level 与分辨率对照**：

| Level | 最大分辨率@帧率 | 最大码率 | 适用 |
|-------|----------------|---------|------|
| 3.1 | 1280×720@30 | 14 Mbps | 720p |
| **4.0** | **1920×1080@30** | **20 Mbps** | **1080p（本工程）** |
| 4.2 | 1920×1080@60 | 50 Mbps | 1080p 高帧率 |
| 5.1 | 3840×2160@30 | 240 Mbps | 4K |

#### `preset`: "ultrafast" (x264 专有)

| 项目 | 说明 |
|------|------|
| **含义** | x264 编码器的速度预设，控制编码速度与压缩效率的权衡 |
| **影响** | `ultrafast` → `superfast` → `veryfast` → `fast` → `medium` → `slow` → `slower` → `veryslow`。越快压缩率越低（同等画质码率更高），但 CPU 占用更低 |
| **设定依据** | `ultrafast` 禁用所有耗时的高级分析工具（运动估计搜索范围最小、无 RD 优化），保证编码速度 > 帧率要求。实时编码必须用 ultrafast/veryfast |
| **MPP 对应** | **MPP 硬件编码器无此概念**。硬件编码速度固定，不涉及软件预设。MPP 通过 `rc:mode` 和 QP 范围控制编码行为 |

> **注意**：本工程使用 MPP 硬件编码，`preset` 和 `tune` 参数仅在 FFmpeg 软编码模式下有效，MPP 模式忽略。

#### `tune`: "zerolatency" (x264 专有)

| 项目 | 说明 |
|------|------|
| **含义** | x264 调优选项，针对特定场景优化编码参数 |
| **影响** | `zerolatency` 禁用 lookahead（前向预判）、禁用 B 帧、禁用 mb-tree 率失真优化，实现**零编码缓冲延迟** |
| **设定依据** | 实时流场景必须用 `zerolatency`。默认 lookahead 会缓存 40 帧（约 1.3 秒延迟），zerolatency 降到 0 |
| **MPP 对应** | **MPP 硬件编码器无此概念**。MPP 默认就是逐帧编码（无 lookahead），通过 `max_b_frames=0` 已实现零延迟 |

**tune 选项对比**：

| Tune | 延迟 | 适用场景 |
|------|------|---------|
| **zerolatency** | **0 帧** | **实时流/视频会议/远程操控（本工程）** |
| fastdecode | 低 | 需要低解码 CPU 占用 |
| film | 高 | 电影存储（保留胶片质感） |
| animation | 中 | 动画内容 |

#### `rc_mode`: "cbr"

| 项目 | 说明 |
|------|------|
| **含义** | Rate Control 码率控制模式 |
| **影响** | CBR（恒定码率）输出稳定，适合网络传输；VBR（可变码率）画质更均衡，但码率波动大可能超出带宽 |
| **设定依据** | 实时流传输用 CBR，保证网络带宽可预测。算法处理场景需要稳定的帧间隔和码率，避免网络拥塞导致丢帧 |
| **MPP 对应** | `mpp_enc_cfg_set_s32(cfg, "rc:mode", 0)`，0=CBR, 1=VBR |

**CBR vs VBR**：

```
CBR (恒定码率):
  码率:  ████████████████████████████  ← 稳定，适合网络传输
  画质:  静态场景好，动态场景可能模糊

VBR (可变码率):
  码率:  ████████▓▓▓▓████████▓▓▓▓████  ← 波动，动态场景码率高
  画质:  始终均衡，但可能超出带宽限制
```

#### `sw_pix_fmt`: "nv12"

| 项目 | 说明 |
|------|------|
| **含义** | 编码器输入的像素格式 |
| **影响** | NV12 是 YUV 4:2:0 半平面格式，Y 分量与 UV 分量分别存储。是硬件编码器的原生格式，无需额外转换 |
| **设定依据** | RK3568 MPP 硬件编码器原生支持 NV12 输入。RGA 输出 NV12 后直接送入 MPP，零转换。若输入 YUYV/BGR 需先经 RGA 转为 NV12 |
| **MPP 对应** | `mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP)`，`MPP_FMT_YUV420SP` 即 NV12 |

**像素格式对比**：

| 格式 | 排列 | 每像素字节 | 硬件支持 |
|------|------|-----------|---------|
| YUYV | 打包式 YUYV YUYV | 2 | RGA 输入 |
| BGR888 | 打包式 BGR BGR | 3 | RGA 输入 |
| **NV12** | **半平面 Y + 交错 UV** | **1.5** | **RGA 输出 / MPP 输入** |
| I420 | 平面式 Y + U + V | 1.5 | 软编码常用 |

### 参数联动关系

```
实时性要求
  ├── max_b_frames=0     ← 无 B 帧，零编码延迟
  ├── tune=zerolatency   ← 无 lookahead（x264 软编码）
  ├── gop_size=30        ← 1 秒 1 个 I 帧，快速接入
  └── rc_mode=cbr        ← 稳定码率，网络传输可预测

画质要求
  ├── profile=high       ← CABAC + 8x8 变换，压缩效率最优
  ├── level=4.0          ← 支持 1080p@30fps
  └── bit_rate=15M       ← 充足码率保证动态场景清晰度

硬件路径
  └── sw_pix_fmt=nv12    ← RGA 输出 → MPP 输入，零转换
```

### 本工程 MPP 编码器配置对照

本工程使用 Rockchip MPP 硬件编码器，对应配置在 [config.json](file:///home/cyf/rk3588/ffmpeg_rk/video_pipeline/config.json) 和 [MPPEncoder.cpp](file:///home/cyf/rk3588/ffmpeg_rk/video_pipeline/src/MPPEncoder.cpp) 中：

| 参数 | config.json | MPP API | 默认值 |
|------|------------|---------|--------|
| bit_rate | `encoder.bitrate` | `rc:bps_target` | 4000000 |
| gop_size | `encoder.gop` | `rc:gop` | 60 |
| max_b_frames | — | MPP 默认 0（不支持 B 帧） | 0 |
| profile | `encoder.profile` | `h264:profile` | 100 (High) |
| level | `encoder.level` | `h264:level` | 41 (4.1) |
| rc_mode | `encoder.rc_mode` | `rc:mode` | 0 (CBR) |
| sw_pix_fmt | — | `MPP_FMT_YUV420SP` | NV12 |
| preset/tune | — | MPP 无此概念 | — |

> **preset** 和 **tune** 是 x264 软件编码器专有参数。MPP 硬件编码器的速度由硬件固定，无需预设。本工程通过 `max_b_frames=0`（MPP 天然支持）和逐帧编码实现零延迟，等效于 x264 的 `zerolatency`。

---

## 编译与运行

### 编译

```bash
cd /home/cyf/rk3588/ffmpeg_rk/video_pipeline
mkdir build && cd build

# 默认编译（启用 Dvsense 支持）
cmake .. && make -j4

# 禁用 Dvsense（仅 V4L2 模式）
cmake .. -DENABLE_DVSENSE=OFF && make -j4

# 自定义 Dvsense SDK 路径
cmake .. -DDVSENSE_ROOT=/path/to/dvsense_install
```

### 运行

```bash
# 双路并行运行（USB 摄像头 + DVS 事件相机，配置在 config.json 中）
./video_pipeline

# 指定配置文件
./video_pipeline -c /path/to/config.json

# 覆盖所有通道的服务器地址
./video_pipeline -s 192.168.1.200:9090
```

### 命令行参数

| 参数 | 说明 | 默认值 |
|------|------|--------|
| `-c` | 配置文件路径 | ../config.json |
| `-s` | 覆盖所有通道服务器地址 ip:port | config.json 中的值 |
| `-h` | 帮助 | - |

### 设备权限

运行时需确保以下设备节点可访问（root 或 video 组权限）：

```
/dev/video0       V4L2 摄像头
/dev/rga          RGA 2D 加速器
/dev/mpp_service   MPP 编解码服务
/dev/dma_heap      dma-buf 内存分配
```

### 配置文件

`config.json` 包含日志配置和 `channels` 数组，每个数组元素定义一路通道的完整配置。由 [ConfigLoader](file:///home/cyf/rk3588/ffmpeg_rk/video_pipeline/include/ConfigLoader.h) 类统一加载。

```json
{
    "log": { ... },
    "watchdog": {
        "enabled": true,
        "timeout_seconds": 10,
        "device_path": "/dev/watchdog0",
        "use_hw_watchdog": false
    },
    "channels": [
        {
            "name": "usb_camera",
            "type": "v4l2",
            "v4l2":    { "device": "/dev/video0", "width": 640, "height": 480, "fps": 30, "format": "yuyv" },
            "encoder": { "bitrate": 2000000, "gop": 60, "rc_mode": "cbr", "profile": "high", "level": 3.0 },
            "network": { "server_ip": "192.168.1.100", "server_port": 8080 }
        },
        {
            "name": "dvs_camera",
            "type": "dvs",
            "dvs":     { "mode": "async", "serial": "", "width": 1280, "height": 720, ... },
            "encoder": { "bitrate": 3000000, "gop": 60, "rc_mode": "cbr", "profile": "high", "level": 4.0 },
            "network": { "server_ip": "192.168.1.100", "server_port": 8081 }
        }
    ]
}
```

每路通道独立配置：不同的采集设备、编码参数、服务器端口。通道数量不限（受硬件资源约束）。

#### 通道配置项

| 段 | 参数 | 默认值 | 说明 |
|------|------|--------|------|
| - | name | - | 通道名称（日志标识） |
| - | type | v4l2 | `v4l2` / `dvs` |
| **v4l2** | device | /dev/video0 | V4L2 设备节点 |
| | width/height | 1920/1080 | 采集分辨率 |
| | fps | 30 | 采集帧率 |
| | format | yuyv | yuyv/bgr/rgb |
| **dvs** | mode | async | async(异步) / sync(同步) |
| | serial | "" | 相机序列号，空=第一个 |
| | sync_batch_time_us | 1000 | 同步模式事件间隔(μs) |
| | width/height | 1280/720 | 传感器分辨率 |
| | fps | 30 | 渲染输出帧率 |
| | output_format | bgr | bgr/nv12 |
| | pool_size | 4 | dma-buf 池大小 |
| | event_batch | 16384 | 单次轮询最大事件数 |
| **encoder** | bitrate | 4000000 | 编码码率(bps) |
| | gop | 60 | GOP 长度（I 帧间隔） |
| | rc_mode | cbr | 码率控制: cbr(恒定) / vbr(可变) |
| | profile | high | H.264 Profile: baseline / main / high |
| | level | 4.1 | H.264 Level (3.1, 4.0, 4.1, 5.1...) |
| | qp_init | 26 | 初始 QP (10-51) |
| | low_latency | true | 低延迟模式（无 B 帧） |
| **network** | server_ip | 192.168.1.100 | 服务器地址 |
| | server_ip2 | （空） | 第二服务器地址（可选；空=只推一路，端口同 server_port） |
| | server_port | 8080 | 服务器端口 |

> 命令行 `-s ip:port` 可覆盖所有通道的服务器地址，其余参数通过 config.json 配置。

#### DVS 事件缓冲参数详解

`event_batch` 和 `max_buffer_events` 是 DVS 事件处理的两个关键参数，理解它们需要先了解异步模式的数据流：

```
DVS 硬件 (9M events/s)
    │
    ▼  SDK 回调线程
┌─────────────────────┐
│  write_buf_          │  ← max_buffer_events 限制此缓冲区容量
│  (环形缓冲区)         │     超限丢弃最旧事件
└─────────┬───────────┘
          │ swap（O(1) 互斥锁）
          ▼
┌─────────────────────┐
│  read_buf_           │
└─────────┬───────────┘
          │ PollEvents(events, event_batch)
          ▼
┌─────────────────────┐
│  event_batch 个事件  │  ← event_batch 限制单次取出的数量
└─────────┬───────────┘
          │ Accumulate → Render → dma-buf
          ▼
       30fps 输出
```

**`event_batch` — "每次取多少"**

| 比喻 | 含义 |
|------|------|
| 超市结账每次最多扫多少件商品 | `PollEvents` 一次调用最多返回的事件数 |

- DVS 每秒产生 900 万事件，但程序不可能逐个处理
- `event_batch=131072` 表示一次取 13 万事件批量处理
- 取完后立刻再取下一批，直到取空
- **值大**：单次 syscall 获取多，减少系统调用开销，CPU 占用低
- **值小**：频繁调用 `PollEvents`，高事件率时 CPU 开销大

```
event_batch=65536:  9M/s → 每秒需 137 次 PollEvents → CPU 开销大
event_batch=131072: 9M/s → 每秒需 69 次 PollEvents  → 平衡（推荐）
event_batch=262144: 9M/s → 每秒需 35 次 PollEvents  → 内存占用翻倍
```

**`max_buffer_events` — "缓冲区最多存多少"**

| 比喻 | 含义 |
|------|------|
| 水桶最多装多少升水 | 异步模式内部 `write_buf_` 的最大容量 |

- DVS 硬件持续产生事件，但渲染线程（30fps）可能暂时处理不过来
- 缓冲区暂时存放"来不及处理"的事件
- 缓冲区满后，**丢弃最旧的事件**（环形覆盖），保证不 OOM
- 内存占用：`max_buffer_events × 16 字节`（每个 DvsEvent 16 字节）

```
max_buffer_events=500000:  缓冲 55ms 的事件（9M/s），内存 8 MB  ← 高事件率时易丢事件
max_buffer_events=2000000: 缓冲 222ms 的事件（9M/s），内存 32 MB ← 推荐，丢事件极少
max_buffer_events=5000000: 缓冲 555ms 的事件（9M/s），内存 80 MB ← 浪费内存
```

**两者关系**

| 参数 | 作用层面 | 影响什么 |
|------|---------|---------|
| `event_batch` | 取事件的速度 | CPU 开销（syscall 频率） |
| `max_buffer_events` | 存事件的容量 | 丢事件率（缓冲时长） |

> 类比：`event_batch` 是"水龙头每次放多少水"，`max_buffer_events` 是"水桶多大"。水龙头放得快（batch 大），桶就不容易满；桶越大（buffer 大），就越不容易溢出（丢事件）。

**调优建议**

| 场景 | event_batch | max_buffer_events | 理由 |
|------|-------------|-------------------|------|
| 低事件率 (<1M/s) | 65536 | 500000 | 事件少，小批量小缓冲足够 |
| 中事件率 (1-5M/s) | 131072 | 1000000 | 平衡 CPU 与丢事件 |
| **高事件率 (>5M/s)** | **131072** | **2000000** | **推荐配置** |
| 极高事件率 (>15M/s) | 262144 | 3000000 | 减少 syscall，增大缓冲 |

> 注意：`max_buffer_events` 仅在 `mode="async"` 时生效；`mode="sync"` 时无内部缓冲区，事件直接从 SDK 取出。

---

## 扩展指南

### 添加新的视频源

1. 继承 `IVideoSource`，实现 `Open`/`Start`/`Stop`/`GetFrameInfo`
2. 输出 `Frame`（携带 `DmaBuffer` 的 dma-buf fd）到 `BlockingQueue<Frame>`
3. 在 `Pipeline::Start` 中添加新数据源分支

```cpp
class MyVideoSource : public IVideoSource {
    bool Open() override { /* 初始化设备 */ }
    bool Start(BlockingQueue<Frame>* q) override { /* 启动采集线程 */ }
    void Stop() override { /* 停止采集 */ }
    const FrameInfo& GetFrameInfo() const override { return info_; }
};
```

### 添加新的 DVS SDK 适配

1. 继承 `IDvsSdk`，实现 `Open`/`PollEvents`/`Close`
2. `PollEvents` 将 SDK 事件转换为通用 `DvsEvent` 结构
3. 注入到 `DvsCapture`

```cpp
class MyDvsSdk : public IDvsSdk {
    bool Open(int& w, int& h) override { /* 初始化SDK */ }
    size_t PollEvents(DvsEvent* events, size_t max) override { /* 读取事件 */ }
    void Close() override { /* 关闭SDK */ }
};

dvs->SetSdk(std::make_unique<MyDvsSdk>());
```

### 自定义事件渲染算法

继承 `IEventRenderer`，实现 `Init`/`Reset`/`Accumulate`/`Render`：

```cpp
class MotionTrailRenderer : public IEventRenderer {
    void Init(int w, int h, PixelFmt fmt) override { /* ... */ }
    void Reset() override { /* 衰减 */ }
    void Accumulate(const DvsEvent* events, size_t count) override { /* 累积 */ }
    void Render(void* dst) override { /* 渲染到dma-buf mmap地址 */ }
};

dvs->SetRenderer(std::make_unique<MotionTrailRenderer>());
```

### 服务器端接收

帧封装协议解析（Python 示例）：

```python
import socket, struct

sock = socket.socket()
sock.connect(('192.168.1.x', 8080))

while True:
    magic = sock.recv(4)
    if magic != b'RKH2': break
    size, pts = struct.unpack('>IQ', sock.recv(12))
    keyframe = sock.recv(1)[0]
    data = sock.recv(size)
    # data 为 H.264 NAL 单元，送入解码器
```

---

## 看门狗功能

### 功能说明

WatchdogManager 监控所有摄像头数据流，**任一路超时无数据即触发系统复位**，避免摄像头卡死导致的无人值守场景。

### 工作原理

```
VideoCapture::CaptureLoop  ──┐
                              ├─→ feed callback ──→ WatchdogManager::Feed(name)
DvsCapture::CaptureLoop   ──┘                            │
                                                        ↓
                                          MonitorThread: 每秒检查
                                          任一路超时 → 投递恢复队列
                                                        ↓
                                          RecoverThread: Stop → Prepare → StartSources
                                          连续失败 soft_reboot_limit 次 → reboot()
```

1. 每路摄像头注册到 WatchdogManager，获得独立时间戳
2. 每产出一帧调用 `Feed()` 更新该路时间戳
3. 监控线程每秒检查所有注册的流，只负责发现超时并投递任务，不阻塞其它通道
4. 恢复线程重建超时通道（不同通道可并行，同名通道不重复入队）
5. 单通道连续恢复失败达到 `soft_reboot_limit` 次 → 触发系统 `reboot()`

### 配置

```json
"watchdog": {
    "enabled": true,           // 总开关
    "timeout_seconds": 10,     // 任一路无数据超时（秒）
    "device_path": "/dev/watchdog0",  // 硬件看门狗设备路径
    "use_hw_watchdog": false   // 是否启用硬件看门狗（需 root 权限）
}
```

| 参数 | 说明 | 默认值 |
|------|------|--------|
| enabled | 看门狗总开关 | true |
| timeout_seconds | 任一路无数据触发复位的超时时间 | 10 |
| device_path | 硬件看门狗设备节点 | /dev/watchdog0 |
| use_hw_watchdog | 是否同时启用硬件看门狗 | false |

**硬件看门狗**：打开 `/dev/watchdog0`，定期写入 `'V'` 喂狗。如果进程崩溃，硬件看门狗超时后自动复位系统。需以 root 权限运行。

### 日志标识

正常运行时无看门狗日志输出。触发恢复时依次可见：

```
[warn] [watchdog] stream 'usb_camera' timeout, attempting soft recover (1/3)
[info] [watchdog] stream 'usb_camera' soft recover succeeded
```

连续恢复失败后才会升级为整机重启：

```
[error] [watchdog] stream 'usb_camera' timeout, soft recover exhausted (3/3), triggering system reboot!
```

---

## 接收端（Receiver）

接收端位于 `receiver/` 目录，Python 实现，用于在 PC 端接收和显示视频流。

### 功能

- 固定监听 8080（USB 摄像头）和 8081（DVS 事件相机）
- 支持显示画面（OpenCV 窗口）和/或保存图片到指定目录
- 保存帧率可配置，默认 25fps
- 文件名格式：`YYYYMMDD_HHMMSS_毫秒.png`
- 支持硬件解码（vaapi / cuda / qsv）

### 用法

```bash
# 仅显示两路画面
python main.py

# 仅保存图片（无界面）
python main.py --save ./output

# 同时显示和保存
python main.py --display --save ./output

# 指定保存帧率
python main.py --save ./output --save-fps 5

# 硬件解码
python main.py --hwaccel vaapi
```

### 保存目录结构

```
output/
├── usb_camera/
│   ├── 20260802_160210_000.png
│   ├── 20260802_160210_040.png
│   └── ...
└── dvs_camera/
    ├── 20260802_160210_000.png
    └── ...
```

### 依赖

```bash
pip install -r receiver/requirements.txt
# requirements.txt: av (PyAV), numpy, opencv-python
```

---

## 常见日志说明

### `importbuffer_fd failed (count=N), using fallback memcpy`

**含义**：USB 摄像头的 V4L2 dma-buf 底层内存非物理连续（vmalloc 分配），RGA 硬件要求 CMA 物理连续内存，因此零拷贝路径失败，自动回退到 memcpy 路径。

**是否影响**：不影响功能。代码已实现完整的 fallback 机制：mmap 源 dma-buf → memcpy 到预分配的 CMA buffer → 重新 import。日志中 `RGA stats ... [fallback]` 标签确认 fallback 生效。

**性能影响**：每帧增加一次 memcpy（640×480 分辨率约 600KB），性能影响极小。

**消除方法**：修改 USB 摄像头 V4L2 驱动使用 CMA 分配缓冲区（需内核级修改，通常不值得）。

### `MPP_ENC_GET_HDR_SYNC failed, fallback to each-idr`

**含义**：编码器初始化时尝试单独索取 SPS/PPS 头失败，回退到每个 IDR 帧自带 SPS/PPS。

**是否影响**：完全无害。每个关键帧都会携带 SPS/PPS，客户端在收到第一个 IDR 后即可正常解码。

### `DVS: no free buffer, skip frame`

**含义**：DVS 渲染 buffer 池已满（`pool_size` 个 buffer 全部被下游占用），新帧被跳过。

**原因**：下游（RGA/MPP/网络）处理速度跟不上 DVS 30fps 输出速度，导致 buffer 积压。

**解决**：增大 `pool_size`，或降低 DVS `fps`，或检查 RGA/MPP 耗时（日志中 `convert`/`encode` 字段）。

### `CMA free: X MB (consumed: Y MB) | process dma-buf: Z MB`

**含义**：系统 CMA 剩余内存、已消耗 CMA、进程 dma-buf 总占用。

**异常情况**：`consumed` 为负值表示 CMA 统计异常；`free` 接近 0 时可能无法分配新的 dma-buf，导致采集失败。

---

## 文件结构

```
video_pipeline/
├── CMakeLists.txt                  构建配置
├── config.json                     统一配置文件（日志 + watchdog + channels）
├── toolchain.cmake                 交叉编译工具链配置
├── include/
│   ├── common.h                    公共数据结构与 BlockingQueue
│   ├── IVideoSource.h              视频源抽象接口
│   ├── ConfigLoader.h              统一配置加载器（channels + watchdog）
│   ├── Application.h               应用主类
│   ├── VideoCapture.h              V4L2 采集类
│   ├── DvsCapture.h                DVS 事件相机采集类
│   ├── DvsenseSdkAdapter.h         Dvsense SDK 适配器
│   ├── DmaHeap.h                   dma-buf 分配工具
│   ├── RGAConverter.h              RGA 格式转换类
│   ├── MPPEncoder.h                MPP H.264 编码类
│   ├── StreamSender.h              TCP 网络传输类
│   ├── Pipeline.h                  流水线管理类
│   ├── WatchdogManager.h           看门狗管理器
│   ├── Logger.h                    日志系统
│   ├── spdlog/                     spdlog 日志库
│   └── nlohmann/                   JSON 解析库
├── src/
│   ├── ConfigLoader.cpp            配置加载器实现
│   ├── Application.cpp             应用主类实现
│   ├── VideoCapture.cpp
│   ├── DmaHeap.cpp
│   ├── DvsCapture.cpp
│   ├── DvsenseSdkAdapter.cpp
│   ├── RGAConverter.cpp
│   ├── MPPEncoder.cpp
│   ├── StreamSender.cpp
│   ├── Pipeline.cpp
│   ├── WatchdogManager.cpp         看门狗管理器实现
│   ├── Logger.cpp
│   └── main.cpp                    程序入口
└── receiver/                       接收端（Python）
    ├── main.py                     接收端入口（显示 + 保存）
    ├── stream_server.py            TCP 流服务器（H.264 解码 + 帧缓冲）
    ├── h264_decoder.py             H.264 解码器（PyAV + 硬件加速）
    └── requirements.txt            Python 依赖
```
