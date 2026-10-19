/*
 * RknnDetector.h - 基于 RKNN NPU 的目标检测器
 *
 * 使用 RK3588 NPU 加速推理,适配 RKNN V1 API。
 * 模型格式:YOLOv5 导出的 .rknn(输入 NHWC UINT8,输出 [1,N,5+nc] 或类似)
 *
 * 后处理:遍历输出 tensor 寻找最高置信度检测框,
 *   conf > threshold → has_target=true
 * 若模型输出格式不同,修改 PostProcess 即可。
 */
#ifndef VIDEO_PIPELINE_RKNN_DETECTOR_H
#define VIDEO_PIPELINE_RKNN_DETECTOR_H

#include "IDetector.h"
#include "rknn_api.h"
#include <vector>
#include <string>

class RknnDetector : public IDetector {
public:
    RknnDetector();
    ~RknnDetector() override;

    bool Init(const std::string& model_path) override;
    DetResult Detect(const void* bgr, int w, int h, int stride) override;

    // 设置置信度阈值
    void SetConfidenceThreshold(float thresh) { conf_thresh_ = thresh; }

private:
    // 将任意尺寸 BGR 帧 resize 到模型输入尺寸,同时 BGR→RGB
    void ResizeBgrToRgb(const uint8_t* src, int src_w, int src_h, int src_stride,
                       uint8_t* dst, int dst_w, int dst_h);
    // YOLOv5 风格后处理:从输出找最高置信度
    DetResult PostProcess();

    rknn_context        ctx_        = 0;
    bool                ready_      = false;

    // 模型输入输出属性
    rknn_tensor_attr    in_attr_{};
    rknn_tensor_attr    out_attr_{};
    uint32_t            n_input_    = 0;
    uint32_t            n_output_   = 0;

    // 预分配的 resize 后 RGB 输入缓冲
    std::vector<uint8_t> input_buf_;
    int                 in_w_       = 0;
    int                 in_h_       = 0;
    int                 in_ch_      = 3;

    // 输出缓冲
    std::vector<rknn_output> outputs_;
    float               conf_thresh_ = 0.5f;
};

#endif // VIDEO_PIPELINE_RKNN_DETECTOR_H
