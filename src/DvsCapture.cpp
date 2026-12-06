/*
 * DvsCapture.cpp - DVS 事件相机采集实现
 *
 * 零拷贝核心：事件渲染直接写入 dma-buf 的 mmap 地址，
 * fd 传给 RGA 硬件读取，无需 memcpy。
 */
#include "DvsCapture.h"
#include "Logger.h"
#include "WatchdogManager.h"

#include <cstdio>
#include <cstring>
#include <chrono>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <dirent.h>
#include <fstream>
#include <unistd.h>
#include <nlohmann/json.hpp>

// ==================== NEON 加速开关 ====================
// aarch64 默认开启 NEON 加速 DVS 渲染
// -DDVS_DISABLE_NEON 强制标量(对比验证或回退用)
#if defined(__ARM_NEON) && !defined(DVS_DISABLE_NEON)
#define DVS_HAS_NEON 1
#include <arm_neon.h>
#else
#define DVS_HAS_NEON 0
#endif

// ==================== 渲染辅助函数(NEON / 标量同名) ====================
// 匿名命名空间:内部链接,便于编译器内联
// 关键不变量:NEON 与标量路径用相同定点系数(Q8),输出逐字节一致
//   定点 coef:实际系数 = coefQ8 / 256
//   截断:(mag * coefQ8) >> 8,向零截断,与标量 (int)(mag * float) 语义一致
//   溢出安全:mag ≤ 255、coefQ8 ≤ 256,乘积 ≤ 65280 < 65535,uint16 不溢出
//   前提:w_ 始终是 16 倍数(Init 用 AlignUp(w,16)),NEON 16 像素块循环无尾部
namespace {

// ---- 清屏:三通道不等的背景色(BLUE_WHITE 38,33,28) ----
// 纯黑/纯灰底走 memset 已最优,不经过此函数
#if DVS_HAS_NEON
inline void ClearBgrBg(uint8_t* out, size_t total, uint8_t b, uint8_t g, uint8_t r) {
    // vst3q 批量写 48 字节/指令(16 像素 BGR 交织)
    uint8x16x3_t pat;
    pat.val[0] = vdupq_n_u8(b);
    pat.val[1] = vdupq_n_u8(g);
    pat.val[2] = vdupq_n_u8(r);
    size_t n = total / 48;  // w_*3 是 48 倍数 → total/48 整数
    uint8_t* p = out;
    for (size_t i = 0; i < n; ++i, p += 48) {
        vst3q_u8(p, pat);
    }
    // 防御尾(total 必为 48 倍数,理论 0 字节)
    for (size_t i = n * 48; i < total; i += 3) {
        out[i] = b; out[i+1] = g; out[i+2] = r;
    }
}
#else
inline void ClearBgrBg(uint8_t* out, size_t total, uint8_t b, uint8_t g, uint8_t r) {
    for (size_t p = 0; p < total; p += 3) {
        out[p] = b; out[p+1] = g; out[p+2] = r;
    }
}
#endif

// ---- NV12 单亮度通道:Y = min(255, |v|*8) ----
// 零像素 mag=0 与背景 Y=0 一致,无需掩码
#if DVS_HAS_NEON
inline void RenderRowNv12(const int8_t* acc, uint8_t* out, int w) {
    for (int x = 0; x < w; x += 16) {
        int8x16_t  v  = vld1q_s8(acc + x);
        uint8x16_t av = vreinterpretq_u8_s8(vabsq_s8(v));
        uint16x8_t mLo = vminq_u16(vmulq_n_u16(vmovl_u8(vget_low_u8(av)), 8),
                                  vdupq_n_u16(255));
        uint16x8_t mHi = vminq_u16(vmulq_n_u16(vmovl_u8(vget_high_u8(av)), 8),
                                  vdupq_n_u16(255));
        vst1q_u8(out + x, vcombine_u8(vqmovn_u16(mLo), vqmovn_u16(mHi)));
    }
}
#else
inline void RenderRowNv12(const int8_t* acc, uint8_t* out, int w) {
    for (int x = 0; x < w; ++x) {
        int8_t v = acc[x];
        if (v != 0) out[x] = (uint8_t)std::min(255, std::abs((int)v) * 8);
    }
}
#endif

// ---- GRAY:黑底,三通道 = mag ----
// 零像素 mag=0 与黑底一致,无需掩码
#if DVS_HAS_NEON
inline void RenderRowGray(const int8_t* acc, uint8_t* out, int w, int b) {
    for (int x = 0; x < w; x += 16) {
        int8x16_t  v  = vld1q_s8(acc + x);
        uint8x16_t av = vreinterpretq_u8_s8(vabsq_s8(v));
        uint16x8_t mLo = vminq_u16(vmulq_n_u16(vmovl_u8(vget_low_u8(av)), (uint16_t)b),
                                  vdupq_n_u16(255));
        uint16x8_t mHi = vminq_u16(vmulq_n_u16(vmovl_u8(vget_high_u8(av)), (uint16_t)b),
                                  vdupq_n_u16(255));
        uint8x16_t mag = vcombine_u8(vqmovn_u16(mLo), vqmovn_u16(mHi));
        uint8x16x3_t bgr = {{mag, mag, mag}};
        vst3q_u8(out + x*3, bgr);
    }
}
#else
inline void RenderRowGray(const int8_t* acc, uint8_t* out, int w, int b) {
    for (int x = 0; x < w; ++x) {
        int8_t v = acc[x];
        if (v != 0) {
            int mag = std::min(255, std::abs((int)v) * b);
            out[x*3] = out[x*3+1] = out[x*3+2] = (uint8_t)mag;
        }
    }
}
#endif

// ---- GRAY_REVERSE:中灰底(112),正→255,负→0 ----
// 纯掩码无算术
#if DVS_HAS_NEON
inline void RenderRowGrayReverse(const int8_t* acc, uint8_t* out, int w) {
    uint8x16_t bg = vdupq_n_u8(112);
    uint8x16_t wh  = vdupq_n_u8(255);
    uint8x16_t blk = vdupq_n_u8(0);
    int8x16_t  zero = vdupq_n_s8(0);
    for (int x = 0; x < w; x += 16) {
        int8x16_t  v = vld1q_s8(acc + x);
        uint8x16_t posM = vcgtq_s8(v, zero);
        uint8x16_t negM = vcltq_s8(v, zero);
        uint8x16_t fin = vbslq_u8(posM, wh, vbslq_u8(negM, blk, bg));
        uint8x16x3_t bgr = {{fin, fin, fin}};
        vst3q_u8(out + x*3, bgr);
    }
}
#else
inline void RenderRowGrayReverse(const int8_t* acc, uint8_t* out, int w) {
    for (int x = 0; x < w; ++x) {
        int8_t v = acc[x];
        if (v > 0) {
            out[x*3] = out[x*3+1] = out[x*3+2] = 255;
        } else if (v < 0) {
            out[x*3] = out[x*3+1] = out[x*3+2] = 0;
        }
    }
}
#endif

// ---- DARK:黑底,正→白(255),负→BGR=(mag, mag/2, mag*0.2) ----
// 定点:G=mag>>1(即 mag*0.5),R=(mag*51)>>8(即 mag*0.2, 0.2*256=51.2→51)
#if DVS_HAS_NEON
inline void RenderRowDark(const int8_t* acc, uint8_t* out, int w, int b) {
    uint8x16_t wh  = vdupq_n_u8(255);
    uint8x16_t blk = vdupq_n_u8(0);
    int8x16_t  zero = vdupq_n_s8(0);
    for (int x = 0; x < w; x += 16) {
        int8x16_t  v  = vld1q_s8(acc + x);
        uint8x16_t av = vreinterpretq_u8_s8(vabsq_s8(v));
        uint16x8_t mLo = vminq_u16(vmulq_n_u16(vmovl_u8(vget_low_u8(av)), (uint16_t)b),
                                  vdupq_n_u16(255));
        uint16x8_t mHi = vminq_u16(vmulq_n_u16(vmovl_u8(vget_high_u8(av)), (uint16_t)b),
                                  vdupq_n_u16(255));
        uint8x16_t mag = vcombine_u8(vqmovn_u16(mLo), vqmovn_u16(mHi));
        // R = mag*0.2 定点:(mag*51)>>8
        uint8x16_t rNeg = vcombine_u8(
            vqmovn_u16(vshrq_n_u16(vmulq_n_u16(mLo, 51), 8)),
            vqmovn_u16(vshrq_n_u16(vmulq_n_u16(mHi, 51), 8)));
        uint8x16_t posM = vcgtq_s8(v, zero);
        uint8x16_t negM = vcltq_s8(v, zero);
        uint8x16_t B = vbslq_u8(posM, wh, vbslq_u8(negM, mag, blk));
        uint8x16_t G = vbslq_u8(posM, wh, vbslq_u8(negM, vshrq_n_u8(mag, 1), blk));
        uint8x16_t R = vbslq_u8(posM, wh, vbslq_u8(negM, rNeg, blk));
        uint8x16x3_t bgr = {{B, G, R}};
        vst3q_u8(out + x*3, bgr);
    }
}
#else
inline void RenderRowDark(const int8_t* acc, uint8_t* out, int w, int b) {
    for (int x = 0; x < w; ++x) {
        int8_t v = acc[x];
        if (v > 0) {
            out[x*3] = out[x*3+1] = out[x*3+2] = 255;
        } else if (v < 0) {
            int mag = std::min(255, std::abs((int)v) * b);
            out[x*3]   = (uint8_t)mag;               // B = mag
            out[x*3+1] = (uint8_t)(mag >> 1);       // G = mag/2
            out[x*3+2] = (uint8_t)((mag * 51) >> 8); // R = mag*0.2
        }
    }
}
#endif

// ---- RED_GREEN:黑底,正→BGR=(mag*0.15, mag*0.25, mag),负→BGR=(mag*0.25, mag, mag*0.15) ----
// 定点:0.15→38, 0.25→64, 1.0→256(等价 mag)
#if DVS_HAS_NEON
inline void RenderRowRedGreen(const int8_t* acc, uint8_t* out, int w, int b) {
    uint8x16_t blk = vdupq_n_u8(0);
    int8x16_t  zero = vdupq_n_s8(0);
    for (int x = 0; x < w; x += 16) {
        int8x16_t  v  = vld1q_s8(acc + x);
        uint8x16_t av = vreinterpretq_u8_s8(vabsq_s8(v));
        uint16x8_t mLo = vminq_u16(vmulq_n_u16(vmovl_u8(vget_low_u8(av)), (uint16_t)b),
                                  vdupq_n_u16(255));
        uint16x8_t mHi = vminq_u16(vmulq_n_u16(vmovl_u8(vget_high_u8(av)), (uint16_t)b),
                                  vdupq_n_u16(255));
        uint8x16_t mag = vcombine_u8(vqmovn_u16(mLo), vqmovn_u16(mHi));
        // B: 正 mag*0.15→(mag*38)>>8, 负 mag*0.25→(mag*64)>>8
        uint8x16_t bPos = vcombine_u8(
            vqmovn_u16(vshrq_n_u16(vmulq_n_u16(mLo, 38), 8)),
            vqmovn_u16(vshrq_n_u16(vmulq_n_u16(mHi, 38), 8)));
        uint8x16_t bNeg = vcombine_u8(
            vqmovn_u16(vshrq_n_u16(vmulq_n_u16(mLo, 64), 8)),
            vqmovn_u16(vshrq_n_u16(vmulq_n_u16(mHi, 64), 8)));
        // G: 正 mag*0.25→bNeg(同64), 负 mag→mag
        // R: 正 mag→mag, 负 mag*0.15→bPos(同38)
        uint8x16_t posM = vcgtq_s8(v, zero);
        uint8x16_t negM = vcltq_s8(v, zero);
        uint8x16_t B = vbslq_u8(posM, bPos, vbslq_u8(negM, bNeg, blk));
        uint8x16_t G = vbslq_u8(posM, bNeg, vbslq_u8(negM, mag, blk));
        uint8x16_t R = vbslq_u8(posM, mag, vbslq_u8(negM, bPos, blk));
        uint8x16x3_t bgr = {{B, G, R}};
        vst3q_u8(out + x*3, bgr);
    }
}
#else
inline void RenderRowRedGreen(const int8_t* acc, uint8_t* out, int w, int b) {
    for (int x = 0; x < w; ++x) {
        int8_t v = acc[x];
        if (v != 0) {
            int mag = std::min(255, std::abs((int)v) * b);
            if (v > 0) {
                out[x*3]   = (uint8_t)((mag * 38) >> 8);  // B = mag*0.15
                out[x*3+1] = (uint8_t)((mag * 64) >> 8);  // G = mag*0.25
                out[x*3+2] = (uint8_t)mag;                // R = mag
            } else {
                out[x*3]   = (uint8_t)((mag * 64) >> 8);  // B = mag*0.25
                out[x*3+1] = (uint8_t)mag;                // G = mag
                out[x*3+2] = (uint8_t)((mag * 38) >> 8);  // R = mag*0.15
            }
        }
    }
}
#endif

// ---- BLUE_WHITE:石板灰蓝底(38,33,28) + 同色系叠加 ----
// 正→B=38+(mag*0.8), G=33+(mag*0.35), R=28+(mag*0.2)
// 负→B=38+(mag*0.85), G=33+(mag*0.82), R=28+(mag*0.78)
// 定点:0.8→205, 0.85→218, 0.35→90, 0.82→210, 0.2→51, 0.78→200
#if DVS_HAS_NEON
inline void RenderRowBlueWhite(const int8_t* acc, uint8_t* out, int w, int b) {
    uint8x16_t bgB = vdupq_n_u8(38);
    uint8x16_t bgG = vdupq_n_u8(33);
    uint8x16_t bgR = vdupq_n_u8(28);
    uint8x16_t zero8 = vdupq_n_u8(0);
    int8x16_t  zero  = vdupq_n_s8(0);
    for (int x = 0; x < w; x += 16) {
        int8x16_t  v  = vld1q_s8(acc + x);
        uint8x16_t av = vreinterpretq_u8_s8(vabsq_s8(v));
        uint16x8_t mLo = vminq_u16(vmulq_n_u16(vmovl_u8(vget_low_u8(av)), (uint16_t)b),
                                  vdupq_n_u16(255));
        uint16x8_t mHi = vminq_u16(vmulq_n_u16(vmovl_u8(vget_high_u8(av)), (uint16_t)b),
                                  vdupq_n_u16(255));
        // 各通道增量(定点 (mag*coefQ8)>>8)
        uint8x16_t bPosInc = vcombine_u8(
            vqmovn_u16(vshrq_n_u16(vmulq_n_u16(mLo, 205), 8)),
            vqmovn_u16(vshrq_n_u16(vmulq_n_u16(mHi, 205), 8)));
        uint8x16_t bNegInc = vcombine_u8(
            vqmovn_u16(vshrq_n_u16(vmulq_n_u16(mLo, 218), 8)),
            vqmovn_u16(vshrq_n_u16(vmulq_n_u16(mHi, 218), 8)));
        uint8x16_t gPosInc = vcombine_u8(
            vqmovn_u16(vshrq_n_u16(vmulq_n_u16(mLo, 90), 8)),
            vqmovn_u16(vshrq_n_u16(vmulq_n_u16(mHi, 90), 8)));
        uint8x16_t gNegInc = vcombine_u8(
            vqmovn_u16(vshrq_n_u16(vmulq_n_u16(mLo, 210), 8)),
            vqmovn_u16(vshrq_n_u16(vmulq_n_u16(mHi, 210), 8)));
        uint8x16_t rPosInc = vcombine_u8(
            vqmovn_u16(vshrq_n_u16(vmulq_n_u16(mLo, 51), 8)),
            vqmovn_u16(vshrq_n_u16(vmulq_n_u16(mHi, 51), 8)));
        uint8x16_t rNegInc = vcombine_u8(
            vqmovn_u16(vshrq_n_u16(vmulq_n_u16(mLo, 200), 8)),
            vqmovn_u16(vshrq_n_u16(vmulq_n_u16(mHi, 200), 8)));
        // 极性掩码
        uint8x16_t posM = vcgtq_s8(v, zero);
        uint8x16_t negM = vcltq_s8(v, zero);
        uint8x16_t nzM  = vorrq_u8(posM, negM);
        // 前景 = 底色 + 增量(饱和加),零像素位无意义将被底色覆盖
        uint8x16_t fgB = vqaddq_u8(bgB, vbslq_u8(posM, bPosInc, vbslq_u8(negM, bNegInc, zero8)));
        uint8x16_t fgG = vqaddq_u8(bgG, vbslq_u8(posM, gPosInc, vbslq_u8(negM, gNegInc, zero8)));
        uint8x16_t fgR = vqaddq_u8(bgR, vbslq_u8(posM, rPosInc, vbslq_u8(negM, rNegInc, zero8)));
        // 零像素保留底色
        uint8x16_t B = vbslq_u8(nzM, fgB, bgB);
        uint8x16_t G = vbslq_u8(nzM, fgG, bgG);
        uint8x16_t R = vbslq_u8(nzM, fgR, bgR);
        uint8x16x3_t bgr = {{B, G, R}};
        vst3q_u8(out + x*3, bgr);
    }
}
#else
inline void RenderRowBlueWhite(const int8_t* acc, uint8_t* out, int w, int b) {
    for (int x = 0; x < w; ++x) {
        int8_t v = acc[x];
        if (v != 0) {
            int mag = std::min(255, std::abs((int)v) * b);
            if (v > 0) {
                out[x*3]   = (uint8_t)std::min(255, 38 + ((mag * 205) >> 8));
                out[x*3+1] = (uint8_t)std::min(255, 33 + ((mag * 90) >> 8));
                out[x*3+2] = (uint8_t)std::min(255, 28 + ((mag * 51) >> 8));
            } else {
                out[x*3]   = (uint8_t)std::min(255, 38 + ((mag * 218) >> 8));
                out[x*3+1] = (uint8_t)std::min(255, 33 + ((mag * 210) >> 8));
                out[x*3+2] = (uint8_t)std::min(255, 28 + ((mag * 200) >> 8));
            }
        }
    }
}
#endif

} // anonymous namespace

// ==================== DefaultBgrRenderer ====================
// 性能优化：脏行跟踪
//   - Accumulate 记录事件覆盖的行范围 [dirty_min_y_, dirty_max_y_]
//   - Render: memset 先清零整个画面，再只写入脏行的非零像素
//   - Reset: 只衰减脏行区域，非脏行保持零值跳过
//   - 低事件率时 Render/Reset 从遍历 92 万像素降至几千像素

void DefaultBgrRenderer::Init(int width, int height, PixelFmt fmt) {
    w_ = width;
    h_ = height;
    fmt_ = fmt;
    accum_.assign((size_t)width * height, 0);
    dirty_min_y_ = 0x7FFFFFFF;
    dirty_max_y_ = -1;
    lut_dirty_ = true;  // 分辨率变化不影响 LUT,但首帧需构建
}

// LUT 缓存重建:用定点系数(与 NEON/标量算术辅助函数一致)
// 注:当前 Render 走算术路径不查 LUT,LUT 保留供调试或自定义 renderer 复用
void DefaultBgrRenderer::RebuildLut() {
    int b = brightness_;
    for (int i = 0; i < 256; i++) {
        int v = i - 127;  // [-127, 127]
        int mag = std::min(255, std::abs(v) * b);
        b_lut_[i] = g_lut_[i] = r_lut_[i] = 0;
        switch (mode_) {
        case RenderMode::RED_GREEN:
            if (v > 0) {
                r_lut_[i] = (uint8_t)mag;
                g_lut_[i] = (uint8_t)((mag * 64) >> 8);   // 0.25
                b_lut_[i] = (uint8_t)((mag * 38) >> 8);   // 0.15
            } else if (v < 0) {
                g_lut_[i] = (uint8_t)mag;
                b_lut_[i] = (uint8_t)((mag * 64) >> 8);   // 0.25
                r_lut_[i] = (uint8_t)((mag * 38) >> 8);   // 0.15
            }
            break;
        case RenderMode::BLUE_WHITE:
            if (v > 0) {
                b_lut_[i] = (uint8_t)std::min(255, 38 + ((mag * 205) >> 8));  // 0.8
                g_lut_[i] = (uint8_t)std::min(255, 33 + ((mag * 90) >> 8));   // 0.35
                r_lut_[i] = (uint8_t)std::min(255, 28 + ((mag * 51) >> 8));   // 0.2
            } else if (v < 0) {
                b_lut_[i] = (uint8_t)std::min(255, 38 + ((mag * 218) >> 8));  // 0.85
                g_lut_[i] = (uint8_t)std::min(255, 33 + ((mag * 210) >> 8));  // 0.82
                r_lut_[i] = (uint8_t)std::min(255, 28 + ((mag * 200) >> 8));  // 0.78
            }
            break;
        case RenderMode::GRAY:
            if (v != 0) b_lut_[i] = g_lut_[i] = r_lut_[i] = (uint8_t)mag;
            break;
        case RenderMode::GRAY_REVERSE:
            if (v > 0)      b_lut_[i] = g_lut_[i] = r_lut_[i] = 255;
            else if (v < 0) b_lut_[i] = g_lut_[i] = r_lut_[i] = 0;
            break;
        case RenderMode::DARK:
            if (v > 0) {
                b_lut_[i] = g_lut_[i] = r_lut_[i] = 255;
            } else if (v < 0) {
                b_lut_[i] = (uint8_t)mag;                  // B = mag
                g_lut_[i] = (uint8_t)(mag >> 1);            // G = mag*0.5
                r_lut_[i] = (uint8_t)((mag * 51) >> 8);     // R = mag*0.2
            }
            break;
        }
    }
}

void DefaultBgrRenderer::Accumulate(const DvsEvent* events, size_t count) {
    // 指针遍历 + 减少分支
    const DvsEvent* end = events + count;
    const DvsEvent* ev = events;
    int8_t* acc = accum_.data();
    int w = w_;
    int h = h_;
    const bool direct_mode = (mode_ == RenderMode::GRAY_REVERSE || mode_ == RenderMode::DARK);

    int min_y = 0x7FFFFFFF;
    int max_y = -1;

    while (ev < end) {
        int x = ev->x;
        int y = ev->y;
        if (x < w && y < h) {
            // if (y < min_y) min_y = y;
            // if (y > max_y) max_y = y;

            (y < min_y) ? min_y = y : 0;
            (y > max_y) ? max_y = y : 0;

            int idx = y * w + x;
            if (direct_mode) {
                // 直接覆盖模式：
                // GRAY_REVERSE: 正事件白，负事件黑
                // DARK: 正事件白，负事件浅蓝
                acc[idx] = ev->polarity ? 127 : -127;
            } else {
                // 累积模式：delta = ±32
                // 用 int 计算：int8_t 累加到 96 再加 32 会溢出回绕成负数，
                // 导致 clamp 失效并把像素极性翻转
                int delta = (int)ev->polarity * 64 - 32;  // 0→-32，1→32
                int val = acc[idx] + delta;
                // clamp 到 [-127, 127]；ARM64 上编译为 CSEL，无分支
                val = (val > 127) ? 127 : val;
                val = (val < -127) ? -127 : val;
                acc[idx] = (int8_t)val;
            }
        }
        ++ev;
    }

    if (min_y < dirty_min_y_) dirty_min_y_ = min_y;
    if (max_y > dirty_max_y_) dirty_max_y_ = max_y;
}

void DefaultBgrRenderer::Render(void* dst) {
    // LUT 仅在 mode_/brightness_ 变化时重建(运行期基本不变,首帧后零成本)
    // 注:当前 Render 走算术路径不查 LUT,重建仅供调试/自定义 renderer 复用
    if (lut_dirty_) { RebuildLut(); lut_dirty_ = false; }

    uint8_t* out = (uint8_t*)dst;

    if (fmt_ == PixelFmt::BGR888) {
        // 1. 清屏:按模式选背景色
        //    BLUE_WHITE  : 石板灰蓝底 (38,33,28),三通道不等 → ClearBgrBg 交织写
        //    GRAY_REVERSE: 中灰底 (112,112,112),三通道相等 → memset 短路
        //    其他        : 纯黑底 → memset(0)
        size_t total = (size_t)w_ * h_ * 3;
        switch (mode_) {
        case RenderMode::BLUE_WHITE:
            ClearBgrBg(out, total, 38, 33, 28);
            break;
        case RenderMode::GRAY_REVERSE:
            std::memset(out, 112, total);  // 三通道相等,memset 比 BGR 交织写快约 3 倍
            break;
        default:  // RED_GREEN / GRAY / DARK 纯黑底
            std::memset(out, 0, total);
            break;
        }

        // 2. 脏行渲染:按模式调用 NEON/标量同名行渲染函数
        //    NEON 一次处理 16 像素,vst3q 交织存储 BGR
        if (dirty_max_y_ >= 0) {
            int w = w_;
            for (int y = dirty_min_y_; y <= dirty_max_y_; ++y) {
                const int8_t* acc_row = accum_.data() + (size_t)y * w;
                uint8_t* out_row = out + (size_t)y * w * 3;
                switch (mode_) {
                case RenderMode::RED_GREEN:
                    RenderRowRedGreen(acc_row, out_row, w, brightness_); break;
                case RenderMode::BLUE_WHITE:
                    RenderRowBlueWhite(acc_row, out_row, w, brightness_); break;
                case RenderMode::GRAY:
                    RenderRowGray(acc_row, out_row, w, brightness_); break;
                case RenderMode::GRAY_REVERSE:
                    RenderRowGrayReverse(acc_row, out_row, w); break;
                case RenderMode::DARK:
                    RenderRowDark(acc_row, out_row, w, brightness_); break;
                }
            }
        }
    } else if (fmt_ == PixelFmt::NV12) {
        // NV12 单亮度通道,render_mode 不影响(恒为 |v|*8)
        size_t y_size = (size_t)w_ * h_;
        std::memset(out + y_size, 128, y_size / 2);  // UV 中性灰
        std::memset(out, 0, y_size);                // Y 清零(背景黑)

        if (dirty_max_y_ >= 0) {
            int w = w_;
            for (int y = dirty_min_y_; y <= dirty_max_y_; ++y) {
                const int8_t* acc_row = accum_.data() + (size_t)y * w;
                uint8_t* out_row = out + (size_t)y * w;
                RenderRowNv12(acc_row, out_row, w);
            }
        }
    }
}

void DefaultBgrRenderer::Reset() {
    // 只清上一帧真正写过的行：未脏行始终为 0，无需清空整个累积器
    // 高事件率时整帧都脏，开销与全量清空相当；低事件率时大幅减少写入
    if (dirty_max_y_ >= dirty_min_y_) {
        size_t off = (size_t)dirty_min_y_ * (size_t)w_;
        size_t len = (size_t)(dirty_max_y_ - dirty_min_y_ + 1) * (size_t)w_;
        std::memset(accum_.data() + off, 0, len);
    }
    dirty_min_y_ = 0x7FFFFFFF;
    dirty_max_y_ = -1;
}

// ==================== DvsCapture ====================

DvsCapture::DvsCapture() {}

DvsCapture::~DvsCapture() {
    Stop();
}

void DvsCapture::SetSdk(std::unique_ptr<IDvsSdk> sdk) {
    sdk_ = std::move(sdk);
}

void DvsCapture::SetRenderer(std::unique_ptr<IEventRenderer> renderer) {
    renderer_ = std::move(renderer);
}

void DvsCapture::SetConfig(const DvsConfig& cfg) {
    cfg_ = cfg;
}

// 加载标定 JSON（格式同 dvs_transform_cpp）
// 字段: direction="dvs_to_ir", matrix=3x3, dvs_size=[w,h], ir_size=[w,h]
bool DvsCapture::LoadTransform(const std::string& path) {
    std::ifstream f(path);
    if (!f) {
        LOG_ERROR("[{}] transform: cannot open calibration: {}", log_tag_, path);
        return false;
    }
    nlohmann::json j;
    try {
        f >> j;
    } catch (const std::exception& e) {
        LOG_ERROR("[{}] transform: invalid JSON: {} ({})", log_tag_, path, e.what());
        return false;
    }
    if (j.value("direction", std::string()) != "dvs_to_ir") {
        LOG_ERROR("[{}] transform: direction must be dvs_to_ir", log_tag_);
        return false;
    }
    auto& mat = j["matrix"];
    if (!mat.is_array() || mat.size() != 3) {
        LOG_ERROR("[{}] transform: matrix must be 3x3", log_tag_);
        return false;
    }
    for (int r = 0; r < 3; ++r) {
        auto& row = mat[r];
        if (!row.is_array() || row.size() != 3) {
            LOG_ERROR("[{}] transform: matrix must be 3x3", log_tag_);
            return false;
        }
        for (int c = 0; c < 3; ++c)
            transform_.m[r][c] = row[c].get<double>();
    }
    auto& dvs = j["dvs_size"];
    auto& ir  = j["ir_size"];
    if (!dvs.is_array() || dvs.size() != 2 || !ir.is_array() || ir.size() != 2) {
        LOG_ERROR("[{}] transform: dvs_size/ir_size must be [w,h]", log_tag_);
        return false;
    }
    transform_.dvs_w = dvs[0].get<int>();
    transform_.dvs_h = dvs[1].get<int>();
    transform_.out_w = ir[0].get<int>();
    transform_.out_h = ir[1].get<int>();
    if (transform_.dvs_w <= 0 || transform_.dvs_h <= 0 ||
        transform_.out_w <= 0 || transform_.out_h <= 0) {
        LOG_ERROR("[{}] transform: sizes must be positive", log_tag_);
        return false;
    }
    LOG_INFO("[{}] transform loaded: {}x{} -> {}x{}, matrix=[{},{},{},{},{},{},{},{}]",
             log_tag_, transform_.dvs_w, transform_.dvs_h, transform_.out_w, transform_.out_h,
             transform_.m[0][0], transform_.m[0][1], transform_.m[0][2],
             transform_.m[1][0], transform_.m[1][1], transform_.m[1][2],
             transform_.m[2][0], transform_.m[2][1], transform_.m[2][2]);
    return true;
}

// 对事件批次做正向坐标变换（原位压缩，valid<=i 安全）
// 对每个事件 (x,y): w'=m20*x+m21*y+m22; nx=(m00*x+m01*y+m02)/w'; ny=(m10*x+m11*y+m12)/w'
// 越界/退化(w'<=0)丢弃；返回压缩后有效事件数
size_t DvsCapture::ApplyTransform(DvsEvent* events, size_t count) {
    const auto& m = transform_.m;
    const int ow = transform_.out_w, oh = transform_.out_h;
    size_t valid = 0;
    for (size_t i = 0; i < count; ++i) {
        const double x = events[i].x;
        const double y = events[i].y;
        const double w = m[2][0]*x + m[2][1]*y + m[2][2];
        if (!(w > 0.0)) continue;  // 退化/NaN，丢弃
        const double inv_w = 1.0 / w;  // 只除一次，nx/ny 复用倒数
        const double nx = (m[0][0]*x + m[0][1]*y + m[0][2]) * inv_w;
        const double ny = (m[1][0]*x + m[1][1]*y + m[1][2]) * inv_w;
        // 先做浮点范围判断（同时排除 NaN/Inf），再取整，避免 lround 溢出 UB
        if (!(nx > -0.5 && nx < ow - 0.5 && ny > -0.5 && ny < oh - 0.5)) continue;
        events[valid].x = (uint16_t)std::lround(nx);
        events[valid].y = (uint16_t)std::lround(ny);
        events[valid].polarity = events[i].polarity;
        events[valid].timestamp = events[i].timestamp;
        ++valid;
    }
    return valid;
}

bool DvsCapture::Open() {
    if (!sdk_) {
        LOG_ERROR("DVS SDK not set, call SetSdk() first");
        return false;
    }

    // 1. 打开厂商 SDK 设备，获取实际传感器分辨率
    int sens_w = cfg_.width, sens_h = cfg_.height;
    if (!sdk_->Open(sens_w, sens_h)) {
        LOG_ERROR("DVS SDK open failed");
        return false;
    }
    cfg_.width = sens_w;
    cfg_.height = sens_h;

    // 1a. 矩阵变换（可选）：加载标定，输出尺寸切换为 IR
    //     启用后画布/dma-buf/下游 RGA/Encoder 全部使用 IR 尺寸，保持零拷贝
    if (cfg_.enable_transform) {
        if (!LoadTransform(cfg_.calib_path)) return false;
        if (transform_.dvs_w != sens_w || transform_.dvs_h != sens_h) {
            LOG_ERROR("[{}] transform: calibration dvs_size {}x{} != sensor {}x{}",
                     log_tag_, transform_.dvs_w, transform_.dvs_h, sens_w, sens_h);
            return false;
        }
        transform_enabled_ = true;
        sens_w = transform_.out_w;
        sens_h = transform_.out_h;
        cfg_.width = sens_w;
        cfg_.height = sens_h;
    }

    // 2. 设置输出帧信息
    info_.width = sens_w;
    info_.height = sens_h;
    info_.stride_w = AlignUp(sens_w, 16);
    info_.stride_h = AlignUp(sens_h, 16);
    info_.format = cfg_.out_format;

    // 3. 初始化事件渲染器
    if (!renderer_) {
        // 双累积器：采集线程累积到 active 槽，渲染线程渲染冻结槽
        renderers_[0] = std::make_unique<DefaultBgrRenderer>();
        renderers_[1] = std::make_unique<DefaultBgrRenderer>();
        double_buffer_ = true;
    } else {
        // 注入的自定义渲染器无法复制实例，退回单线程渲染路径
        renderers_[0] = std::move(renderer_);
        double_buffer_ = false;
        LOG_INFO("[{}] custom renderer injected, double-buffer disabled", log_tag_);
    }
    for (int i = 0; i < (double_buffer_ ? 2 : 1); ++i) {
        // 应用配色模式与亮度（仅 BGR888 生效；NV12 为单亮度通道恒为灰度）
        renderers_[i]->SetRenderMode(cfg_.render_mode);
        renderers_[i]->SetBrightness(cfg_.render_brightness);
        renderers_[i]->Init(info_.stride_w, info_.stride_h, cfg_.out_format);
    }

    // 4. 预分配 dma-buf 池（mmap 到用户空间，供 CPU 渲染写入）
    size_t buf_size = FrameSize(info_);
    pool_.resize(cfg_.pool_size);
    releasers_.resize(cfg_.pool_size);
    for (int i = 0; i < cfg_.pool_size; ++i) {
        pool_[i].buf = std::make_unique<MappedDmaBuffer>();
        if (!pool_[i].buf->AllocAndMap(buf_size)) {
            LOG_ERROR("alloc dma-buf {} failed", i);
            return false;
        }
        // 初始化引用计数化归还器
        releasers_[i] = std::make_shared<PoolReleaser>();
        releasers_[i]->owner = this;
        releasers_[i]->fd = pool_[i].buf->fd;
        releasers_[i]->alive.store(true, std::memory_order_release);
    }

    LOG_INFO("DVS capture opened: {}x{} -> {}, pool={}",
             sens_w, sens_h,
             cfg_.out_format == PixelFmt::BGR888 ? "BGR" : "NV12",
             cfg_.pool_size);
    return true;
}

std::shared_ptr<DmaBuffer> DvsCapture::AcquireBuffer() {
    std::lock_guard<std::mutex> lk(pool_mtx_);
    for (size_t i = 0; i < pool_.size(); ++i) {
        if (!pool_[i].in_use) {
            pool_[i].in_use = true;
            // 一次性返回 fd、size 和 mmap 指针，避免下游二次加锁查找
            int fd = pool_[i].buf->fd;
            size_t sz = pool_[i].buf->size;
            void* ptr = pool_[i].buf->ptr;
            // 用 shared_ptr<PoolReleaser> 捕获，避免 this 生命周期问题
            auto rel = releasers_[i];
            return std::shared_ptr<DmaBuffer>(
                new DmaBuffer(fd, sz, ptr),
                [rel](DmaBuffer* p) {
                    if (rel->alive.load(std::memory_order_acquire) && rel->owner) {
                        rel->owner->ReleaseBuffer(rel->fd);
                    }
                    delete p;
                });
        }
    }
    return nullptr;
}

void DvsCapture::ReleaseBuffer(int fd) {
    std::lock_guard<std::mutex> lk(pool_mtx_);
    for (auto& e : pool_) {
        if (e.buf->fd == fd) {
            e.in_use = false;
            break;
        }
    }
}

bool DvsCapture::Start(BlockingQueue<Frame>* out_queue) {
    out_queue_ = out_queue;
    running_ = true;
    downstream_stopped_.store(false, std::memory_order_release);
    if (double_buffer_) {
        render_stop_ = false;
        slot_free_[0] = slot_free_[1] = true;
        render_thread_ = std::thread(&DvsCapture::RenderLoop, this);
    }
    thread_ = std::thread(&DvsCapture::CaptureLoop, this);
    return true;
}

void DvsCapture::Stop() {
    if (!running_.exchange(false)) return;
    // 唤醒可能正等待空闲渲染槽的采集线程
    { std::lock_guard<std::mutex> lk(render_mtx_); }
    render_free_cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    if (render_thread_.joinable()) {
        { std::lock_guard<std::mutex> lk(render_mtx_); render_stop_ = true; }
        render_cv_.notify_all();
        render_thread_.join();
    }
    // 先让 releasers 失效，避免后续 DmaBuffer 析构访问已释放的 this
    {
        std::lock_guard<std::mutex> lk(pool_mtx_);
        for (auto& r : releasers_) {
            if (r) r->alive.store(false, std::memory_order_release);
        }
    }
    if (sdk_) sdk_->Close();
}

void DvsCapture::CaptureLoop() {
    // 按目标帧率控制渲染节奏
    auto frame_dur = std::chrono::microseconds(1000000 / std::max(1, cfg_.fps));
    // 首帧 deadline 设为 now + frame_dur，让首帧有完整时间窗累积事件
    // 旧实现初始化为 now 会导致首帧内层轮询循环立刻退出，渲染出空画面
    auto next_frame = std::chrono::steady_clock::now() + frame_dur;

    // 事件统计（每秒输出一次）
    uint64_t stat_events = 0;
    uint64_t stat_frames = 0;
    auto last_stat = std::chrono::steady_clock::now();

    // 各环节耗时统计（微秒）
    uint64_t t_poll = 0, t_render = 0, t_sync = 0;

    while (running_ && !downstream_stopped_.load(std::memory_order_acquire)) {
        // 0. 每帧开始前重置累积器
        //    关键修复：Reset() 前置到帧开始，确保每帧独立
        //    即使上一帧因 buffer 耗尽被跳过，累积器也不会残留事件
        //    双缓冲模式下 active 槽已由渲染线程 Reset，此行是幂等操作
        IEventRenderer* active = (double_buffer_ ? renderers_[active_slot_] : renderers_[0]).get();
        active->Reset();

        // 1. 持续轮询事件并累积，直到本帧时间窗结束
        auto t0 = std::chrono::steady_clock::now();
        if (next_frame < t0) {
            next_frame = t0;  // 追赶帧节律
        }
        auto deadline = next_frame;
        bool frame_has_events = false;
        while (std::chrono::steady_clock::now() < deadline && running_ &&
               !downstream_stopped_.load(std::memory_order_acquire)) {
            // PollEvents 返回 SDK 内部缓冲区视图，不再拷到本地 event_buf_
            DvsEvent* events = nullptr;
            size_t n = sdk_->PollEvents(&events);
            if (n > 0 && events) {
                // 有事件：矩阵变换（可选）→ 累积
                // frame_has_events/stat_events 基于原始事件数，
                // 变换越界不影响 USB 断连判定与事件率统计
                stat_events += n;
                frame_has_events = true;
                if (transform_enabled_) {
                    n = ApplyTransform(events, n);
                }
                if (n > 0) active->Accumulate(events, n);
            } else {
                // 无事件：让出 CPU，等待新事件到来
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        }

        // 拉取一次 SDK 统计，供 USB 断连判定与 frame.event_count 共用
        // - events_count 单位为 events/sec，/1e6 → MEv/s
        IDvsSdk::StatInfo sdk_stat;
        bool has_stat = sdk_->GetStatistic(sdk_stat);
        double event_rate_mev_s = has_stat ? sdk_stat.events_count / 1000000.0 : 0.0;

        // USB 断连检测：
        //   (a) 连续无事件帧数超阈值 → 视为断连（慢路径）
        //   (c) SDK 统计值停滞：断连后 GetStatistic 返回陈旧缓存，计数不再增长；
        //       停滞按"连续时长(秒)"判定，任何有事件的帧都会清零，保证停滞必须连续
        // 注：(b) 事件率阈值路径已移除：断连时 SDK 返回陈旧高值会使其永远失效
        bool stat_stalled = false;
        if (has_stat) {
            if (sdk_stat.events_count == last_events_count_ && sdk_stat.events_count > 0) {
                // 统计值未变 → 累计停滞时长（按秒计，帧率变化不影响判定）
                if (!stat_stall_active_) {
                    stat_stall_active_ = true;
                    stat_stall_begin_  = std::chrono::steady_clock::now();
                }
                stat_stall_s_ = std::chrono::duration<double>(
                                    std::chrono::steady_clock::now() - stat_stall_begin_).count();
                stat_stalled = (stat_stall_s_ >= stat_stall_timeout_s_);
            } else {
                stat_stall_active_ = false;
                stat_stall_s_      = 0.0;
            }
            last_events_count_ = sdk_stat.events_count;
        } else {
            // 统计不可用：停滞前提无法验证，复位计时避免以陈旧起点直接触发
            stat_stall_active_ = false;
            stat_stall_s_      = 0.0;
        }

        // USB 断连检测：核心信号是 frame_has_events=false（PollEvents 返回0事件）
        //   (a) 连续无事件帧数超阈值 → 断连（慢路径）
        //   (c) 统计值停滞超过 stat_stall_timeout_s_（默认 2s）+ 无事件 → 快速触发
        // 不用 low_event_rate 触发：断连时 SDK 返回陈旧高值（如 6.35M）它永远 false；
        // 而正常低活动稳定场景事件率偏低会被误触。断连只信赖 frame_has_events + 统计停滞
        if (!frame_has_events) {
            bool trigger = false;
            // (c) 统计停滞确证断连：跳过阈值等待，立即触发
            if (stat_stalled) {
                LOG_ERROR("[{}] SDK statistic stalled at {:.3f} MEv/s for {:.1f}s "
                         "(stale cache after USB disconnect), fast-triggering recovery",
                         log_tag_, event_rate_mev_s, stat_stall_s_);
                trigger = true;
            } else if (++no_event_frames_ >= no_event_threshold_) {
                // (a) 连续无事件帧数超阈值
                LOG_ERROR("[{}] no events for {} frames (USB may be disconnected, "
                         "rate={:.3f} MEv/s), triggering recovery",
                         log_tag_, no_event_frames_, event_rate_mev_s);
                trigger = true;
            }
            if (trigger) {
                no_event_frames_ = 0;
                stat_stall_active_ = false;
                stat_stall_s_      = 0.0;
                if (strategy_ == Strategy::kReboot) {
                    LOG_ERROR("[{}] DVS disconnect detected, strategy=reboot, rebooting system", log_tag_);
                    WatchdogManager::HardRebootNow();  // 不返回
                }
                if (!ReconnectSdk()) break;
                continue;
            }
        } else {
            no_event_frames_ = 0;
            // 有事件 → 停滞必须连续：计时从零重新开始
            stat_stall_active_ = false;
            stat_stall_s_      = 0.0;
        }
        auto t1 = std::chrono::steady_clock::now();
        next_frame += frame_dur;

        if (double_buffer_) {
            // 双累积器：冻结当前槽交给渲染线程，采集线程立即返回下一帧轮询
            int frozen = active_slot_;
            int next   = frozen ^ 1;

            // 等待目标槽空闲（渲染线程已完成渲染并 Reset）
            {
                std::unique_lock<std::mutex> lk(render_mtx_);
                render_free_cv_.wait(lk, [&] {
                    return slot_free_[next] || !running_ ||
                           downstream_stopped_.load(std::memory_order_acquire);
                });
            }
            if (!running_ || downstream_stopped_.load(std::memory_order_acquire)) break;

            auto dma_buf = AcquireBuffer();
            if (!dma_buf) {
                // 无输出缓冲：丢弃本帧，清空冻结槽后继续
                renderers_[frozen]->Reset();
            } else {
                RenderJob job;
                job.slot        = frozen;
                job.buf         = std::move(dma_buf);
                job.pts         = NowUs();
                job.has_stat    = has_stat;
                job.event_count = has_stat ? (uint32_t)sdk_stat.events_count : 0;
                {
                    std::lock_guard<std::mutex> lk(render_mtx_);
                    slot_free_[frozen] = false;
                    render_jobs_.push_back(std::move(job));
                }
                active_slot_ = next;
                render_cv_.notify_one();
            }
            t_poll += std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
        } else {
            // 单线程渲染路径（自定义渲染器）
            auto dma_buf = AcquireBuffer();
            if (dma_buf && dma_buf->ptr) {
                DmaHeap::SyncBegin(dma_buf->fd, false);
                auto t2 = std::chrono::steady_clock::now();
                renderers_[0]->Render(dma_buf->ptr);
                auto t3 = std::chrono::steady_clock::now();
                DmaHeap::SyncEnd(dma_buf->fd, false);
                auto t4 = std::chrono::steady_clock::now();

                if (!EmitFrame(dma_buf, NowUs(), has_stat,
                               has_stat ? (uint32_t)sdk_stat.events_count : 0)) {
                    break;
                }
                stat_frames++;
                t_render += std::chrono::duration_cast<std::chrono::microseconds>(t3 - t2).count();
                t_sync   += std::chrono::duration_cast<std::chrono::microseconds>(t4 - t3).count() +
                            std::chrono::duration_cast<std::chrono::microseconds>(t2 - t1).count();
            }
            t_poll += std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
        }

        // 6. 每3秒输出统计
        auto now = std::chrono::steady_clock::now();
        if (now - last_stat >= std::chrono::seconds(3)) {
            // SDK 原生统计（带宽、事件率）
            IDvsSdk::StatInfo sdk_stat;
            bool has_stat = sdk_->GetStatistic(sdk_stat);
            // 按真实耗时换算帧率（stat_frames 是窗口内帧数）
            double elapsed_s = std::chrono::duration<double>(now - last_stat).count();
            if (elapsed_s <= 0.0) elapsed_s = 3.0;

            // 双缓冲模式下帧数与渲染/同步耗时由渲染线程统计
            uint64_t win_frames = double_buffer_
                ? stat_render_frames_.exchange(0, std::memory_order_relaxed)
                : stat_frames;
            uint64_t win_render = double_buffer_
                ? stat_render_us_.exchange(0, std::memory_order_relaxed) : t_render;
            uint64_t win_sync   = double_buffer_
                ? stat_sync_us_.exchange(0, std::memory_order_relaxed) : t_sync;

            // 累计丢弃事件数
            uint64_t dropped = 0;
            sdk_->GetDroppedCount(dropped);

            // SDK 异步缓冲区 backlog：上次 PollEvents 交换后新到、尚未取走的事件数
            size_t available = 0;
            bool has_avail = sdk_->GetAvailableEvents(available);
            double backlog_ms = 0.0;
            if (has_avail && has_stat && sdk_stat.events_count > 0) {
                backlog_ms = (double)available * 1000.0 / (double)sdk_stat.events_count;
            }

            if (has_stat) {
                double bw_mbs = sdk_stat.bandwidth_byte / 1048576.0;
                LOG_INFO("[{}] DVS stats: {:.2f} MEv/s, {:.1f} fps, bw={:.2f} MB/s | "
                         "dropped={} | backlog={} ev ({:.1f}ms) | poll={}ms render={}ms sync={}ms",
                         log_tag_,
                         sdk_stat.events_count / 1000000.0, win_frames / elapsed_s,
                         bw_mbs,
                         dropped,
                         has_avail ? available : (size_t)-1, backlog_ms,
                         t_poll / 1000.0, win_render / 1000.0,
                         win_sync / 1000.0);
                // 带宽过低检测: < 0.05 MB/s 持续 15s(5次×3s) 视为连接异常
                // 仅 strategy="reboot" 时生效;单次低带宽可能是静止场景,持续15s才确证异常
                if (strategy_ == Strategy::kReboot && bw_mbs < 0.05) {
                    if (++low_bw_count_ >= 5) {
                        LOG_ERROR("[{}] bandwidth too low: {:.2f} MB/s (< 0.05) for {}s, rebooting system",
                                 log_tag_, bw_mbs, low_bw_count_ * 3);
                        WatchdogManager::HardRebootNow();
                    }
                } else {
                    low_bw_count_ = 0;
                }
            } else {
                LOG_INFO("[{}] DVS stats: {} events/s, {:.1f} fps | "
                         "dropped={} | backlog={} ev | poll={}ms render={}ms sync={}ms",
                         log_tag_,
                         stat_events, win_frames / elapsed_s,
                         dropped,
                         has_avail ? available : (size_t)-1,
                         t_poll / 1000.0, win_render / 1000.0,
                         win_sync / 1000.0);
            }
            stat_events = 0;
            stat_frames = 0;
            t_poll = t_render = t_sync = 0;
            last_stat = now;
        }
    }
}

// === 渲染线程：渲染冻结槽并输出帧 ===
void DvsCapture::RenderLoop() {
    for (;;) {
        RenderJob job;
        {
            std::unique_lock<std::mutex> lk(render_mtx_);
            render_cv_.wait(lk, [&] { return render_stop_ || !render_jobs_.empty(); });
            if (render_jobs_.empty()) {
                if (render_stop_) break;
                continue;
            }
            job = std::move(render_jobs_.front());
            render_jobs_.pop_front();
        }

        auto t1 = std::chrono::steady_clock::now();
        DmaHeap::SyncBegin(job.buf->fd, false);
        auto t2 = std::chrono::steady_clock::now();
        renderers_[job.slot]->Render(job.buf->ptr);
        auto t3 = std::chrono::steady_clock::now();
        DmaHeap::SyncEnd(job.buf->fd, false);
        auto t4 = std::chrono::steady_clock::now();

        stat_render_us_.fetch_add(
            std::chrono::duration_cast<std::chrono::microseconds>(t3 - t2).count(),
            std::memory_order_relaxed);
        stat_sync_us_.fetch_add(
            std::chrono::duration_cast<std::chrono::microseconds>(t4 - t3).count() +
            std::chrono::duration_cast<std::chrono::microseconds>(t2 - t1).count(),
            std::memory_order_relaxed);

        bool ok = EmitFrame(job.buf, job.pts, job.has_stat, job.event_count);
        stat_render_frames_.fetch_add(1, std::memory_order_relaxed);

        // 渲染完成 → 清空该槽并归还给采集线程
        renderers_[job.slot]->Reset();
        {
            std::lock_guard<std::mutex> lk(render_mtx_);
            slot_free_[job.slot] = true;
        }
        render_free_cv_.notify_all();

        if (!ok) {
            // 下游已停止：通知采集线程退出
            downstream_stopped_.store(true, std::memory_order_release);
            render_free_cv_.notify_all();
            break;
        }
    }
}

bool DvsCapture::EmitFrame(const std::shared_ptr<DmaBuffer>& buf, uint64_t pts,
                           bool has_stat, uint32_t event_count) {
    Frame frame;
    frame.info = info_;
    frame.buf = buf;
    frame.pts = pts;
    // 携带 SDK 统计的事件率(events/sec),供 event_count 检测模式使用
    if (has_stat) {
        frame.event_count = event_count;
    }

    // 始终喂检测队列(非阻塞,满则丢;shared_ptr 共享 buf 生命周期)
    if (det_queue_) {
        det_queue_->Push(Frame(frame), 0);
    }

    // 推流门控:开→Push 到 cap_queue(推流);关→跳过(下游 idle)
    if (!stream_gate_ || stream_gate_->load(std::memory_order_acquire)) {
        if (!out_queue_->Push(std::move(frame), 0)) {
            // Push 返回 false 有两种情况：
            //   1) 队列满（超时）：丢帧继续，buffer 由 shared_ptr 析构自动归还
            //   2) 队列已停止（下游关闭）：应停止采集
            if (out_queue_->IsStopped()) {
                LOG_INFO("[{}] downstream queue stopped, exiting render loop", log_tag_);
                return false;
            }
        }
    }
    if (watchdog_feed_) watchdog_feed_();
    return true;
}

// === SDK 重连：USB 软件重置 → Close → 等待 → 重新 Open ===
bool DvsCapture::ReconnectSdk() {
    // 与应用层通道重建互斥：两者都会对同一台 DVS 做 Close / USB 复位 / Open。
    // 拿不到恢复权说明 Application::RestartChannel 正在重建本通道，
    // 这里直接结束采集线程（返回 false → CaptureLoop break），把设备交给重建流程，
    // 避免两套 5s 等待、两次 USB 复位互相打断。
    if (!WatchdogManager::TryBeginDeviceRecovery()) {
        LOG_WARN("[{}] device recovery owned by another owner (pipeline rebuild), "
                 "stop capture thread and let rebuild take over", log_tag_);
        return false;
    }
    struct RecoveryGuard {
        ~RecoveryGuard() { WatchdogManager::EndDeviceRecovery(); }
    } recovery_guard;

    LOG_WARN("[{}] DVS SDK reconnect attempt {}/{}", log_tag_, reconnect_count_ + 1, max_reconnect_);

    // === 关键：先关闭 SDK，停止 async 后台轮询线程并释放 libusb 句柄 ===
    // 必须在 USB 软件重置之前完成：否则 authorized 0→1 会从底层重置设备，
    // 使 SDK 后台线程持有的 libusb 句柄失效，提交 URB 到未 claim 的接口 → 进程崩溃
    sdk_->Close();

    // === USB 软件重置（接近物理拔插效果，此时 SDK 已不持有句柄）===
    // DVS 相机无标准 V4L2 设备节点，通过配置的 VID/PID 反查 USB sysfs 路径
    ResetUsbDevice();

    // 等待 USB 重新枚举（递增延迟：base + 已重试次数）
    int delay_s = reconnect_delay_s_ + reconnect_count_;
    LOG_INFO("[{}] waiting {}s for USB re-enumeration...", log_tag_, delay_s);
    for (int i = 0; i < delay_s * 10 && running_; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!running_) return false;

    // 重新打开 SDK
    int w = 0, h = 0;
    if (!sdk_->Open(w, h)) {
        LOG_ERROR("[{}] DVS SDK reopen failed", log_tag_);
        if (++reconnect_count_ >= max_reconnect_) {
            LOG_ERROR("[{}] max SDK reconnect attempts reached, giving up", log_tag_);
            return false;
        }
        return false;
    }

    // 重连成功：重置计数
    LOG_INFO("[{}] DVS SDK reconnect successful (attempt {}/{})", log_tag_,
             reconnect_count_ + 1, max_reconnect_);
    reconnect_count_ = 0;
    no_event_frames_ = 0;
    return true;
}

// === DVS 相机 USB 软件重置 ===
// DVS 相机通过厂商 SDK 访问，无 /dev/videoN 设备节点
// 通过配置的 VID/PID 反查 USB sysfs 路径，再写 authorized 0→1
bool DvsCapture::ResetUsbDevice() {
    LOG_INFO("[{}] attempting DVS USB software reset...", log_tag_);

    // 通过 VID/PID 定位（固定标识，无需第三方 API 获取序列号）
    std::string target_vid = cfg_.vid;
    std::string target_pid = cfg_.pid;
    if (target_vid.empty() || target_pid.empty()) {
        LOG_WARN("[{}] no vid/pid configured, cannot locate DVS USB device precisely", log_tag_);
        LOG_WARN("[{}] hint: set 'vid' and 'pid' in config.json dvs section for USB reset", log_tag_);
        LOG_WARN("[{}]        e.g. \"vid\":\"046d\", \"pid\":\"0825\"", log_tag_);
        return false;
    }

    LOG_INFO("[{}] locating DVS USB device by VID:PID = {}:{}", log_tag_, target_vid, target_pid);

    // 通过 VID/PID 反查 USB sysfs 路径
    std::string usb_sys_path = FindUsbSysPathByVidPid(target_vid, target_pid);
    if (usb_sys_path.empty()) {
        LOG_WARN("[{}] DVS USB device not found by VID:PID = {}:{}", log_tag_, target_vid, target_pid);
        LOG_WARN("[{}] hint: check 'ls /sys/bus/usb/devices/*/idVendor' on board", log_tag_);
        return false;
    }

    // 打印设备信息，便于确认操作的是 DVS 相机而非其他 USB 设备
    std::string serial_val = ReadSysFile(usb_sys_path + "/serial");
    std::string product    = ReadSysFile(usb_sys_path + "/product");
    std::string busnum     = ReadSysFile(usb_sys_path + "/busnum");
    std::string devnum     = ReadSysFile(usb_sys_path + "/devnum");
    LOG_INFO("[{}] target DVS USB: path={} serial={} name={} bus={} dev={}",
             log_tag_, usb_sys_path, serial_val, product, busnum, devnum);

    // === authorized 控制（最接近物理拔插）===
    std::string sys_authorized = usb_sys_path + "/authorized";
    LOG_INFO("[{}] DVS USB reset via /sys authorized: {}", log_tag_, sys_authorized);
    std::ofstream auth_file(sys_authorized);
    if (auth_file.is_open()) {
        auth_file << "0";
        auth_file.flush();
        auth_file.close();
        LOG_INFO("[{}] DVS USB device deauthorized (simulated unplug)", log_tag_);

        // 等待设备断开稳定（分段等待，期间响应 Stop 请求）
        for (int i = 0; i < 5 && running_; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));

        auth_file.open(sys_authorized);
        if (auth_file.is_open()) {
            auth_file << "1";
            auth_file.flush();
            auth_file.close();
            LOG_INFO("[{}] DVS USB device reauthorized (simulated re-plug)", log_tag_);
            // 等待内核重新枚举完成（分段等待，期间响应 Stop 请求）
            for (int i = 0; i < 10 && running_; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            return true;
        }
    }
    LOG_WARN("[{}] failed to control /sys authorized for DVS (need udev rules for permission)",
             log_tag_);
    return false;
}

// 通过 VID/PID 查找 USB sysfs 路径
// 遍历 /sys/bus/usb/devices/*/idVendor 和 idProduct，匹配目标 VID:PID
// sysfs 中 idVendor/idProduct 为小写16进制字符串（如 "046d"、"0825"）
std::string DvsCapture::FindUsbSysPathByVidPid(const std::string& target_vid,
                                                 const std::string& target_pid) {
    if (target_vid.empty() || target_pid.empty()) return "";

    DIR* dir = ::opendir("/sys/bus/usb/devices");
    if (!dir) {
        LOG_WARN("[{}] cannot open /sys/bus/usb/devices: {}", log_tag_, strerror(errno));
        return "";
    }

    // 统一转小写比较（sysfs 中为小写）
    std::string vid_lower = target_vid;
    std::string pid_lower = target_pid;
    for (auto& c : vid_lower) c = std::tolower(c);
    for (auto& c : pid_lower) c = std::tolower(c);

    std::string found_path;
    struct dirent* ent;
    while ((ent = readdir(dir)) != nullptr) {
        // 跳过 . 和 .. 和含 : 的子接口（如 1-1.2:1.0）
        if (ent->d_name[0] == '.' || strchr(ent->d_name, ':')) continue;

        std::string dev_path = "/sys/bus/usb/devices/" + std::string(ent->d_name);
        std::string vid_val = ReadSysFile(dev_path + "/idVendor");
        std::string pid_val = ReadSysFile(dev_path + "/idProduct");

        if (vid_val == vid_lower && pid_val == pid_lower) {
            found_path = dev_path;
            LOG_INFO("[{}] matched USB device: {} (VID={} PID={})", log_tag_, dev_path, vid_val, pid_val);
            break;
        }
    }
    closedir(dir);
    return found_path;
}

// 读取 sysfs 文件内容（单行，去尾部空白）
std::string DvsCapture::ReadSysFile(const std::string& path) {
    std::ifstream f(path);
    std::string val;
    if (f.is_open()) {
        std::getline(f, val);
        while (!val.empty() && (val.back() == '\n' || val.back() == '\r' ||
               val.back() == ' ' || val.back() == '\t')) {
            val.pop_back();
        }
    }
    return val;
}
