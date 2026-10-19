/*
 * RknnDetector.cpp - RKNN NPU 目标检测器实现
 *
 * 使用 RKNN V1 API 在 RK3588 NPU 上推理。
 * 流程:加载模型 → 查询输入输出属性 → 每帧 resize+RGB → 推理 → 后处理
 */
#include "RknnDetector.h"
#include "Logger.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <algorithm>

RknnDetector::RknnDetector() {}

RknnDetector::~RknnDetector() {
    if (ready_) {
        rknn_destroy(ctx_);
        ready_ = false;
    }
}

bool RknnDetector::Init(const std::string& model_path) {
    if (model_path.empty()) {
        LOG_ERROR("RknnDetector: model_path is empty");
        return false;
    }

    // 1. rknn_init(size=0 表示 model 是文件路径)
    int ret = rknn_init(&ctx_, (void*)model_path.c_str(), 0, 0, nullptr);
    if (ret < 0) {
        LOG_ERROR("RknnDetector: rknn_init failed ret={} model={}", ret, model_path);
        return false;
    }

    // 2. 查询 SDK 版本(日志确认)
    rknn_sdk_version ver{};
    ret = rknn_query(ctx_, RKNN_QUERY_SDK_VERSION, &ver, sizeof(ver));
    if (ret >= 0) {
        LOG_INFO("RknnDetector: SDK version={}", ver.api_version);
    }

    // 3. 查询输入输出数量
    rknn_input_output_num io_num{};
    ret = rknn_query(ctx_, RKNN_QUERY_IN_OUT_NUM, &io_num, sizeof(io_num));
    if (ret < 0) {
        LOG_ERROR("RknnDetector: query IO num failed ret={}", ret);
        rknn_destroy(ctx_);
        return false;
    }
    n_input_  = io_num.n_input;
    n_output_ = io_num.n_output;
    LOG_INFO("RknnDetector: model inputs={} outputs={}", n_input_, n_output_);

    // 4. 查询第一个输入属性(获取模型期望的输入尺寸)
    memset(&in_attr_, 0, sizeof(in_attr_));
    in_attr_.index = 0;
    ret = rknn_query(ctx_, RKNN_QUERY_INPUT_ATTR, &in_attr_, sizeof(in_attr_));
    if (ret < 0) {
        LOG_ERROR("RknnDetector: query input attr failed ret={}", ret);
        rknn_destroy(ctx_);
        return false;
    }
    // dims[0]=N, dims[1]=H, dims[2]=W, dims[3]=C (NHWC) 或 dims[1]=C,dims[2]=H,dims[3]=W (NCHW)
    if (in_attr_.fmt == RKNN_TENSOR_NHWC) {
        in_h_  = (int)in_attr_.dims[1];
        in_w_  = (int)in_attr_.dims[2];
        in_ch_ = (int)in_attr_.dims[3];
    } else {  // NCHW
        in_ch_ = (int)in_attr_.dims[1];
        in_h_  = (int)in_attr_.dims[2];
        in_w_  = (int)in_attr_.dims[3];
    }
    LOG_INFO("RknnDetector: input {}x{}x{} fmt={} type={}",
             in_w_, in_h_, in_ch_,
             get_format_string(in_attr_.fmt), get_type_string(in_attr_.type));

    // 5. 预分配输入缓冲(resize 后的 RGB 数据)
    input_buf_.resize((size_t)in_w_ * in_h_ * in_ch_);

    // 6. 预分配输出结构
    outputs_.resize(n_output_);
    memset(outputs_.data(), 0, sizeof(rknn_output) * n_output_);

    // 查询输出属性(日志)
    for (uint32_t i = 0; i < n_output_; ++i) {
        rknn_tensor_attr attr{};
        attr.index = i;
        rknn_query(ctx_, RKNN_QUERY_OUTPUT_ATTR, &attr, sizeof(attr));
        LOG_INFO("RknnDetector: output[{}] name={} n_elems={} type={}",
                 i, attr.name, attr.n_elems, get_type_string(attr.type));
    }

    ready_ = true;
    LOG_INFO("RknnDetector: initialized, conf_thresh={}", conf_thresh_);
    return true;
}

// 简单双线性 resize + BGR→RGB
void RknnDetector::ResizeBgrToRgb(const uint8_t* src, int src_w, int src_h, int src_stride,
                                  uint8_t* dst, int dst_w, int dst_h) {
    // 按 row 填充:对每个 dst 像素双线性采样 src
    // src stride 单位是像素(BGR888),每个像素 3 字节
    for (int y = 0; y < dst_h; ++y) {
        // 源 y 坐标(浮点)
        float sy = (float)y * src_h / dst_h;
        int   sy0 = (int)sy;
        int   sy1 = (sy0 + 1 < src_h) ? sy0 + 1 : sy0;
        float fy = sy - sy0;
        const uint8_t* row0 = src + (size_t)sy0 * src_stride * 3;
        const uint8_t* row1 = src + (size_t)sy1 * src_stride * 3;
        uint8_t* d = dst + (size_t)y * dst_w * 3;
        for (int x = 0; x < dst_w; ++x) {
            float sx = (float)x * src_w / dst_w;
            int   sx0 = (int)sx;
            int   sx1 = (sx0 + 1 < src_w) ? sx0 + 1 : sx0;
            float fx = sx - sx0;
            for (int c = 0; c < 3; ++c) {
                // BGR→RGB: src channel 0(B)→dst 2(R), 1(G)→1(G), 2(R)→0(B)
                // 简化:直接 swap B/R
                int dc = (c == 0) ? 2 : (c == 2) ? 0 : 1;
                float v00 = row0[sx0 * 3 + c];
                float v01 = row0[sx1 * 3 + c];
                float v10 = row1[sx0 * 3 + c];
                float v11 = row1[sx1 * 3 + c];
                float v = v00 * (1 - fx) * (1 - fy) + v01 * fx * (1 - fy) +
                          v10 * (1 - fx) * fy + v11 * fx * fy;
                d[x * 3 + dc] = (uint8_t)(v + 0.5f);
            }
        }
    }
}

DetResult RknnDetector::Detect(const void* bgr, int w, int h, int stride) {
    DetResult result;
    if (!ready_) return result;

    // 1. resize BGR → RGB 到模型输入尺寸
    ResizeBgrToRgb((const uint8_t*)bgr, w, h, stride,
                   input_buf_.data(), in_w_, in_h_);

    // 2. 设置输入
    rknn_input input{};
    input.index = 0;
    input.buf   = input_buf_.data();
    input.size  = input_buf_.size();
    input.pass_through = 0;  // 让 RKNN 做格式转换
    input.type  = RKNN_TENSOR_UINT8;
    input.fmt   = RKNN_TENSOR_NHWC;

    int ret = rknn_inputs_set(ctx_, 1, &input);
    if (ret < 0) {
        LOG_ERROR("RknnDetector: inputs_set failed ret={}", ret);
        return result;
    }

    // 3. 推理
    ret = rknn_run(ctx_, nullptr);
    if (ret < 0) {
        LOG_ERROR("RknnDetector: run failed ret={}", ret);
        return result;
    }

    // 4. 获取输出(want_float=1,RKNN 自动转 float)
    for (uint32_t i = 0; i < n_output_; ++i) {
        outputs_[i].want_float  = 1;
        outputs_[i].is_prealloc = 0;
        outputs_[i].index       = i;
    }
    ret = rknn_outputs_get(ctx_, n_output_, outputs_.data(), nullptr);
    if (ret < 0) {
        LOG_ERROR("RknnDetector: outputs_get failed ret={}", ret);
        return result;
    }

    // 5. 后处理
    result = PostProcess();

    // 6. 释放输出
    rknn_outputs_release(ctx_, n_output_, outputs_.data());

    return result;
}

// YOLOv5 风格后处理:
//   典型输出 output[0]: [1, N, 5+nc](float)
//   每行:[cx, cy, w, h, obj_conf, cls0_score, cls1_score, ...]
//   找 max(obj_conf * max(cls_score)) > threshold → has_target
DetResult RknnDetector::PostProcess() {
    DetResult result;
    if (n_output_ == 0) return result;

    // 使用第一个输出(最常见的 YOLO 检测头)
    rknn_output& out = outputs_[0];
    if (!out.buf || out.size == 0) return result;

    float* data = (float*)out.buf;
    // 推断每行元素数:典型 YOLOv5 = 5 + 80(COCO) = 85
    // 从 out_attr 获取更可靠,这里用 size / sizeof(float) 估算
    uint32_t total_floats = out.size / sizeof(float);

    // YOLOv5 输出通常是 [1, num_boxes, 5+nc]
    // 尝试常见行宽:85(COCO 80类), 6(单类), 25(20类)
    int row_len = 85;  // 默认 COCO
    if (total_floats % 6 == 0)       row_len = 6;   // 单类检测
    else if (total_floats % 85 == 0)  row_len = 85;  // COCO 80类
    else if (total_floats % 25 == 0) row_len = 25;  // 20类
    else {
        // 未知格式:简单遍历找最大值作为置信度
        float max_val = 0;
        for (uint32_t i = 0; i < total_floats; ++i) {
            if (data[i] > max_val) max_val = data[i];
        }
        result.has_target = (max_val > conf_thresh_);
        result.confidence = max_val;
        return result;
    }

    int num_boxes = total_floats / row_len;
    float best_conf = 0;

    for (int i = 0; i < num_boxes; ++i) {
        float* row = data + i * row_len;
        float obj_conf = row[4];
        if (obj_conf < 0.001f) continue;  // 跳过低置信度框

        // 找最高类别分数
        float best_cls = 0;
        for (int c = 5; c < row_len; ++c) {
            if (row[c] > best_cls) best_cls = row[c];
        }
        float conf = obj_conf * best_cls;
        if (conf > best_conf) best_conf = conf;
    }

    result.has_target = (best_conf > conf_thresh_);
    result.confidence = best_conf;
    return result;
}
