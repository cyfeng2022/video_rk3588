/*
 * IVideoSource.h - 视频数据源抽象接口
 * 统一不同视频源（V4L2 摄像头、DVS 事件相机、网络流等）的输出接口，
 * 使下游 RGA/MPP/网络发送模块无需感知数据来源差异。
 *
 * 每个具体数据源只需实现此接口，输出统一的 Frame（携带 dma-buf fd）。
 */
#ifndef VIDEO_PIPELINE_IVIDEO_SOURCE_H
#define VIDEO_PIPELINE_IVIDEO_SOURCE_H

#include "common.h"
#include <functional>

class IVideoSource {
public:
    virtual ~IVideoSource() = default;

    // 初始化数据源
    virtual bool Open() = 0;

    // 启动采集线程，帧推送到 out_queue
    virtual bool Start(BlockingQueue<Frame>* out_queue) = 0;

    // 停止采集
    virtual void Stop() = 0;

    // 获取输出帧信息（宽高/stride/格式）
    virtual const FrameInfo& GetFrameInfo() const = 0;

    // 设置看门狗喂狗回调（每产出一帧时调用）
    virtual void SetWatchdogFeed(std::function<void()> cb) { (void)cb; }
};

#endif // VIDEO_PIPELINE_IVIDEO_SOURCE_H
