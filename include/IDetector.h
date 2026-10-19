/*
 * IDetector.h - 目标检测器抽象接口
 *
 * 解耦检测算法实现(RKNN/OpenCV/自定义)与流水线逻辑。
 * 检测器零拷贝读取 dma-buf mmap 的 BGR 数据,输出是否有目标。
 */
#ifndef VIDEO_PIPELINE_IDETECTOR_H
#define VIDEO_PIPELINE_IDETECTOR_H

#include <string>

// 检测结果
struct DetResult {
    bool  has_target  = false;  // 是否检测到目标
    float confidence  = 0;      // 最高置信度
};

class IDetector {
public:
    virtual ~IDetector() = default;

    // 初始化检测器(加载模型等)
    virtual bool Init(const std::string& model_path) = 0;

    // 检测一帧 BGR 数据(零拷贝:直接读 dma-buf mmap 地址)
    //   bgr    : BGR888 数据指针
    //   w,h    : 有效宽高
    //   stride : 行步长(像素数,通常 AlignUp(w,16))
    virtual DetResult Detect(const void* bgr, int w, int h, int stride) = 0;
};

#endif // VIDEO_PIPELINE_IDETECTOR_H
