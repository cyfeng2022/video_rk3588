# NEON SIMD 加速 Render 实施计划

## Context

`DvsCapture.cpp` 的 `DefaultBgrRenderer::Render` 是 DVS 渲染管线的主要 CPU 热点,当前全程标量实现,在高事件率(10M ev/s)+ 多脏行场景下 `t_render` 约 5ms,逼近 50fps 帧预算(20ms)的 1/4。

两个具体瓶颈:
1. **清屏循环** ([DvsCapture.cpp:82-99](file:///home/firefly/dvsense/video_pipeline/src/DvsCapture.cpp#L82-L99)):纯黑底走 `memset`(已 NEON),但 `BLUE_WHITE`(38,33,28)与 `GRAY_REVERSE`(112,112,112)用标量逐字节三通道交织写,2.76MB 约 2.7ms
2. **脏行渲染循环** ([DvsCapture.cpp:177-189](file:///home/firefly/dvsense/video_pipeline/src/DvsCapture.cpp#L177-L189)):每像素分支判断 + 查 256 字节 LUT×3 + 交织存储,约 2ms

附带问题:LUT ([DvsCapture.cpp:110-171](file:///home/firefly/dvsense/video_pipeline/src/DvsCapture.cpp#L110-L171)) 每帧重建,但只依赖 `mode_`/`brightness_`,运行期基本不变,属冗余计算。

目标:用 aarch64 NEON 把 `t_render` 从 ~5ms 降到 ~1ms,同时保持像素级输出完全一致(可逐字节比对验证)。

## 关键前提(已验证)

- `info_.stride_w = AlignUp(sens_w, 16)` ([DvsCapture.cpp:262](file:///home/firefly/dvsense/video_pipeline/src/DvsCapture.cpp#L262)),渲染器 `w_ = stride_w` **始终是 16 倍数**,行字节跨度 `w_*3` 是 48 倍数,NEON 16 像素块循环无尾部收尾(保留防御性标量尾循环)
- RK3588 aarch64 NEON 默认开启,CMake `-O2` 无需改架构选项
- `accum_` 是 `std::vector<int8_t>`,值域 [-127,127],`vld1q_s8` 加载
- `Render` 是 virtual,但 `DefaultBgrRenderer` 是具体类,可加私有 NEON 辅助方法

## 实施方案

### 代码组织

NEON 辅助函数放在 `src/DvsCapture.cpp` 顶部匿名命名空间内(内部链接,便于内联,与工程单文件风格一致),用 `#if DVS_HAS_NEON` 守卫,`#else` 提供同名标量 fallback。`Render` 调用点用普通函数名,编译期自动选路,运行期无分支。

回退宏定义(文件顶部):
```cpp
#if defined(__ARM_NEON) && !defined(DVS_DISABLE_NEON)
#define DVS_HAS_NEON 1
#include <arm_neon.h>
#else
#define DVS_HAS_NEON 0
#endif
```

### 分 3 阶段实施

#### 阶段 P1:LUT 缓存(零风险基础设施)

**改动文件**:
- [include/DvsCapture.h](file:///home/firefly/dvsense/video_pipeline/include/DvsCapture.h) `DefaultBgrRenderer` 类(L180-197):
  - `private:` 段增加成员:`uint8_t b_lut_[256], g_lut_[256], r_lut_[256]; bool lut_dirty_ = true;`
  - 增加私有方法声明:`void RebuildLut();`
  - `SetRenderMode` (L186) 改为 `{ mode_ = mode; lut_dirty_ = true; }`
  - `SetBrightness` (L187) 改为 `brightness_ = std::max(1, std::min(32, b)); lut_dirty_ = true;`

- [src/DvsCapture.cpp](file:///home/firefly/dvsense/video_pipeline/src/DvsCapture.cpp):
  - 新增 `DefaultBgrRenderer::RebuildLut()`,搬运 L110-171 的 switch 逻辑,填充 `b_lut_/g_lut_/r_lut_`
  - `Render` 入口(L74)增加:`if (lut_dirty_) { RebuildLut(); lut_dirty_ = false; }`
  - `Init` (L22-29) 末尾置 `lut_dirty_ = true`
  - 脏行渲染循环(L182-187)改用成员 `b_lut_[idx]` 等替代局部 LUT 查找
  - 删除 L110-171 的局部 LUT 构建代码

**行为不变**:输出像素完全一致,仅省去每帧 256 次 switch。预期 `t_render` 降 ~0.02ms(微小,但为 P3 标量 fallback 奠基)。

#### 阶段 P2:NEON 清屏(低风险快赢)

**改动文件**:[src/DvsCapture.cpp](file:///home/firefly/dvsense/video_pipeline/src/DvsCapture.cpp) 清屏段(L82-99)。

替换为按 `mode_` 分流的清屏:
- `BLUE_WHITE`:`vst3q_u8` 批量写 48 字节/指令(pattern = {38,33,28} × 16),预期 2.7ms → ~0.3ms
- `GRAY_REVERSE`:短路 `memset(out, 112, total)`(三通道相等,libc 已 NEON)
- 其他(RED_GREEN/GRAY/DARK):保持 `memset(out, 0, total)` 不变

匿名命名空间加 `NeonClearBgrBg()` 与 `#else` 标量版同名函数。

#### 阶段 P3:NEON 脏行渲染(中风险,按模式逐个迁移)

**改动文件**:[src/DvsCapture.cpp](file:///home/firefly/dvsense/video_pipeline/src/DvsCapture.cpp) 脏行循环(L177-189 BGR888、L198-211 NV12)。

按由简到繁顺序迁移,每模式一个 NEON 行渲染函数 + 标量 fallback:

1. **NV12** (最简):`Y = min(255, |v|*8)`,纯算术单通道,`vst1q_u8` 直写。零像素 mag=0 与背景一致,无需掩码
2. **GRAY**:`mag = min(255, |v|*brightness)`,三通道相等,`vst3q_u8({mag,mag,mag})`。零像素 mag=0 与黑底一致,无需掩码
3. **GRAY_REVERSE**:纯掩码无算术,`vbslq_u8(posM, 255, vbslq_u8(negM, 0, 112))`
4. **DARK**:`v>0` → 全 255;`v<0` → BGR=(mag, mag>>1, mag*0.2)
5. **RED_GREEN**:`v>0` → BGR=(mag*0.15, mag*0.25, mag);`v<0` → BGR=(mag*0.25, mag, mag*0.15)
6. **BLUE_WHITE** (最繁):底色(38,33,28)+ 同色系叠加,`vqaddq_u8` 饱和加

**通用 NEON 数据流**(所有 BGR 模式共享):
```
int8x16_t v = vld1q_s8(acc + x);           // 加载 16 像素
uint8x16_t absV = vabsq_s8(v);              // |v|, [0,127]
// 拓宽到 uint16 防 int8 乘法溢出:|v|*brightness ≤ 127*32=4064
uint16x8_t magLo = vminq_u16(vmulq_n_u16(vmovl_u8(vget_low_u8(absV)), b), 255);
uint16x8_t magHi = vminq_u16(vmulq_n_u16(vmovl_u8(vget_high_u8(absV)), b), 255);
// 极性掩码
uint8x16_t posM = vreinterpretq_u8_s8(vcgtq_s8(v, 0));
uint8x16_t negM = vreinterpretq_u8_s8(vcltq_s8(v, 0));
uint8x16_t nzM  = vorrq_u8(posM, negM);
// 按模式用定点系数(Q8)算各通道前景,用 vbslq_u8 混合极性
// 最终:vbslq_u8(nzM, fg, bg) 保留背景
vst3q_u8(out + x*3, {{B, G, R}});           // 交织存储 16 像素
```

**定点系数**(Q8 = coef×256 取整,与标量 `(int)(mag*k)` 截断语义一致):
| 模式 | 通道 | 正极性 coefQ8 | 负极性 coefQ8 |
|---|---|---|---|
| RED_GREEN | B | 0.15→38 | 0.25→64 |
| RED_GREEN | G | 0.25→64 | 1.0→256 |
| RED_GREEN | R | 1.0→256 | 0.15→38 |
| BLUE_WHITE | B(增量) | 0.8→205 | 0.85→218 |
| BLUE_WHITE | G(增量) | 0.35→90 | 0.82→210 |
| BLUE_WHITE | R(增量) | 0.2→51 | 0.78→200 |
| DARK | B/neg | — | 1.0→256 |
| DARK | G/neg | — | 0.5→128 |
| DARK | R/neg | — | 0.2→51 |

**溢出安全**:`mag≤255`、`coefQ8≤256`,乘积 `≤255*256=65280 < 65535`,uint16 不溢出。这是必须用 uint16(非 int16)的原因。

### 回退机制

在 [CMakeLists.txt](file:///home/firefly/dvsense/video_pipeline/CMakeLists.txt) 增加可选宏透传(模仿现有 `RPATH_DIRS` 模式):
```cmake
option(DVS_DISABLE_NEON "Force scalar fallback for DVS renderer" OFF)
if(DVS_DISABLE_NEON)
    add_definitions(-DDVS_DISABLE_NEON)
endif()
```
出问题时 `cmake -DDVS_DISABLE_NEON=1 ..` 一键全量回退标量,无需改源码。逐模式粒度回退:在 `Render` 的 mode switch 里把指定 case 指向 Scalar 函数即可。

## 关键文件

- [src/DvsCapture.cpp](file:///home/firefly/dvsense/video_pipeline/src/DvsCapture.cpp) — Render (L74-213)、Init (L22-29)、RebuildLut 新增、匿名命名空间 NEON 辅助函数
- [include/DvsCapture.h](file:///home/firefly/dvsense/video_pipeline/include/DvsCapture.h) — DefaultBgrRenderer 类 (L180-197) 加 LUT 缓存成员与 dirty 标记;SetRenderMode/SetBrightness (L186-187)
- [CMakeLists.txt](file:///home/firefly/dvsense/video_pipeline/CMakeLists.txt) — 加 DVS_DISABLE_NEON option
- [config.json](file:///home/firefly/dvsense/video_pipeline/config.json) — 验证时改 `dvs.mock` (L54) 为 true

## 验证方法

### 编译验证
- aarch64 本机:`cd build && cmake .. && make -j8`,无 warning
- 回退路径:`cmake -DDVS_DISABLE_NEON=1 .. && make -j8` 通过

### 性能验证
- 启用 mock 模式(`config.json` 设 `dvs.mock: true`),观察 `LOG_INFO` ([DvsCapture.cpp:425-431](file:///home/firefly/dvsense/video_pipeline/src/DvsCapture.cpp#L425-L431)) 每秒打印的 `t_render(ms)`
- 预期:t_render 从 ~5ms 降到 ~1ms(清屏 2.7→0.3ms,脏行 2.0→0.3ms,NV12 2.0→0.2ms)

### 正确性验证(关键)
- 双 build 对照:NEON build 与 `DVS_DISABLE_NEON=1` build,相同 mock 配置各跑一帧
- 临时在 `Render` 末尾把首帧 dma-buf 写到 `/tmp/frame_neon.bin` 与 `/tmp/frame_scalar.bin`(调试代码,验证后删除)
- `cmp /tmp/frame_neon.bin /tmp/frame_scalar.bin` 逐字节比对,**必须完全一致**
- 不一致时定位到具体模式,检查定点系数截断方向(标量 `(int)(mag*k)` 与 NEON `(mag*coefQ8)>>8` 都向零截断,应一致;边界值 ±1 误差时微调 coefQ8 取整)

### 覆盖矩阵
5 种 `render_mode` × 2 种 `out_format` × 3 档 `render_brightness`(1/8/32)= 30 组,每组验证 t_render 下降且像素一致。

## 风险与缓解

1. **定点精度**:逐字节比对会捕获任何 ±1 误差,微调 coefQ8 取整方向即可
2. **对齐**:`vld1q/vst1q/vst3q` 均支持非对齐访问(ARMv8),且 `w_*3` 是 48 倍数块对齐,无风险
3. **int8 符号**:`vld1q_s8` 正确处理符号,`vabsq_s8` 产出 [0,127],勿误用 `vld1q_u8`
4. **uint16 溢出**:已论证 `255*256=65280<65535`,顺序为先 `min(255,...)` 钳位再乘 coef
5. **vst3q 越界**:每块 48 字节,行尾正好对齐行边界,不写下一行
6. **脏行跟踪**:NEON 路径沿用 `dirty_min_y_/dirty_max_y_`,不改 Accumulate/Reset 语义
