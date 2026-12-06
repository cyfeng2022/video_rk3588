# Debug Session: dvs-motion-cpu
- **Status**: [OPEN]
- **progress_status**: analyzed
- **Issue**: 2026-12-05 12:48:45 左右晃动 DVS 相机后事件量增大，video_pipeline 进程 CPU 约 104%，需定位高 CPU 的主要消耗路径。
- **Evidence Source**: 现有运行日志与用户提供的 top 截图
- **Evidence Directory**: /tmp/trae-debug-video-pipeline/dvs-motion-cpu
- **Project Root**: /home/topeet/app_project/video_pipeline

## Reproduction Steps
1. 启动 video_pipeline 并启用 DVS 通道。
2. 在约 2026-12-05 12:48:45 后晃动 DVS 相机。
3. 观察事件量、日志时间线及 video_pipeline 的 CPU 占用。

## Hypotheses & Verification
| ID | Hypothesis | Likelihood | Effort | Conclusion | Evidence |
|----|------------|------------|--------|------------|----------|
| A | 晃动使 DVS 原始事件率正常升高，而流水线按事件处理，单线程事件回调/队列消费饱和约一个 CPU 核 | High | Low | CONFIRMED | top 12:49:47 为 104% CPU；日志 12:49:39–51 为 6.91–18.38 MEv/s，捕获线程逐事件累积 |
| B | 事件生产速度超过消费速度，队列积压或持续忙轮询，使高 CPU 在晃动后仍不能回落 | Medium | Medium | REJECTED（本次区间） | 峰值期间 dropped=0、30fps，最大 backlog=0.01s；12:49:54 回落至 0.63 MEv/s |
| C | 可视化、坐标变换、帧生成或编码随单批事件数呈超线性增长，成为主要 CPU 消耗 | Medium | Medium | REJECTED（作为主要根因） | 峰值/基线 render 均值 142.85/137.75ms 每3s；RGA 约1.0–1.3ms/frame；transform=false。MPP耗时上升但不是失控且硬件异步 |
| D | 高频逐事件日志、内存分配/拷贝或锁竞争放大 CPU，而非 DVS 硬件异常 | Medium | Low | CONFIRMED（双拷贝路径；占比未定量） | SDK→write_buf_ insert 与 write_buf_→event_buf_ memcpy 两次16B/event；Accumulate 随机读改写900KiB累积器。无逐事件日志，锁竞争未证实 |

## Log Evidence
- 用户截图：top 时间 12:49:47，PID 1207723 `video_pipeline` 为 104.0% CPU、0.9% MEM，累计 TIME+ 3:31.58。104% 表示约1.04个逻辑核，不是整颗SoC满载。
- `video_streamer.log:12713`：12:49:36 为 0.20 MEv/s、30fps、dropped=0。
- `video_streamer.log:12718`：12:49:39 为 18.06 MEv/s、53.44MB/s、30fps、dropped=0、backlog=41776ev/0.00s。
- `video_streamer.log:12728`：12:49:45 为 8.90 MEv/s、30fps、dropped=0、backlog=55242ev/0.01s。
- `video_streamer.log:12733`：12:49:48 为 18.38 MEv/s、55.57MB/s、30fps、dropped=0、backlog=16980ev/0.00s。
- `video_streamer.log:12738`：12:49:51 为 9.97 MEv/s；`12743`：12:49:54 回落至0.63 MEv/s。
- 12:48:45–12:49:55 共24个统计点：19个基线点均值0.201 MEv/s、render均值137.75ms/3s；5个峰值点render均值142.85ms/3s，未随事件率显著增加。
- `DvsenseSdkAdapter.cpp:194-220`：SDK 回调将事件复制进 `write_buf_`；`222-250`：再次 `memcpy` 到采集缓冲区。
- `DvsCapture.h:28-36`：每个事件16B；`DvsCapture.cpp:388-425`：逐事件坐标计算和累积器随机读改写。
- `DvsCapture.cpp:494-500`：1280×720累积器每帧清零；其大小921600B（900KiB），高事件率下随机访问不利于缓存。
- `DvsCapture.cpp:761-776`：事件 polling、可选transform、Accumulate 位于同一帧窗口循环；无事件时睡100us，不是持续忙等。
- `DvsCapture.cpp:902-906`：poll 是墙钟区间，包含帧窗口等待/睡眠，不是纯CPU时间。

## Verification Conclusion
主因是晃动造成正常DVS事件洪峰，事件接收双拷贝与单线程逐事件累积的计算/内存访问量随事件率近似线性增长，约一个逻辑核被打满。没有证据支持本次区间存在队列失控、渲染超线性或RGA异常。双拷贝与Accumulate各自CPU占比仍需perf或分阶段CPU计时才可定量，不能从poll墙钟字段推算。

## Final Evidence Gate
- **Evidence Sources**: build/logs/video_streamer.log:12713-12743；用户12:49:47 top截图；DvsenseSdkAdapter.cpp:194-250；DvsCapture.cpp:388-500,733-776,902-906；MPPEncoder.cpp:264-325
- **progress_status**: analyzed
- **Hypothesis Conclusions**: A=CONFIRMED；B=REJECTED（本次区间）；C=REJECTED（主要根因）；D=CONFIRMED（双拷贝，精确占比未定量）
- 用户本次仅要求原因分析，未修改业务代码、未实施修复。

## 13:18 gray_reverse 复测
- `build/config.json` 于13:17:36修改为 `gray_reverse`，进程于13:17:52启动，配置时间先于启动时间，本次配置已生效。
- 当前日志文件已在该次启动时重新初始化；最新行25/33/37分别记录21.67/21.48/19.83 MEv/s，均30fps、dropped=0，backlog最高49844事件且显示0.00s。
- 用户13:18:02截图：PID1257419为120.3% CPU；对应最新日志行33为21.48 MEv/s、render=94.939ms/3s、poll=2910.339ms/3s。
- 同时RGA convert=112.802ms/3s（最新行30），MPP encode=1485.163ms/3s（最新行32，包含硬件/阻塞等待，不等于CPU时间）。
- 13:18:08事件率降至1.27 MEv/s，13:18:11降至0.31 MEv/s；进程于13:18:15正常退出，当前无法做线程级采样。

| ID | Hypothesis | Conclusion | Expected evidence / current status |
|----|------------|------------|------------------------------------|
| E | gray_reverse下Accumulate仍有大量逐事件随机写，足以主导采集线程CPU | INCONCLUSIVE | 需要拆分PollEvents与Accumulate耗时或采集线程栈；现有render字段不包含Accumulate |
| F | PollEventsAsync锁、memcpy/compact或SDK回调线程主导CPU | INCONCLUSIVE | 需要线程级采样或回调/拷贝计时；双拷贝代码路径已确认但占比未知 |
| G | MPP/RGA或网络线程导致主要CPU | REJECTED作为主要假设，精确占比INCONCLUSIVE | RGA墙钟占比较低、30fps无积压；MPP字段不能换算CPU，需线程采样排除 |

**复测结论**：直接覆盖配色未降低高事件率下的约一核以上CPU，继续换render_mode没有依据。主路径仍是事件接收、两次16B/event拷贝和每事件遍历/累积；render_mode只改变其中部分算术，不能减少事件数和拷贝。下一步必须在高事件率时进行线程/函数级采样，或添加PollEvents、Accumulate、SDK回调分阶段计时后才能给出精确热点排序。

## 13:25–13:27 线程CPU与GDB现场采样
- 进程PID1267958，gray_reverse已生效；采样期间日志13:25:37–13:26:07大多23.6–24.7 MEv/s、30fps、dropped=0，backlog约0–57686事件且显示0.00s。
- top -H线程采样范围：LWP1268090 SDK `DvsCameraPrivate::cameraLoop` 36–40% CPU；LWP1268116 `DvsCapture::CaptureLoop` 20–40%；LWP1268114 `MPPEncoder::EncodeLoop` 12–27%；LWP1268089 SDK/libusb传输6.7–13.3%；LWP1268115 RGA 0–6.7%；LWP1268127 Gst src约5.9–6.7%。其余线程约0–1%。
- 因此总CPU约100–120%由多线程共同构成，不是CaptureLoop或Accumulate单独跑满一核。SDK cameraLoop是最大单线程热点，Capture次之，MPP和USB也有实际CPU贡献。
- GDB命中 `DvsenseSdkAdapter::OnEventsReceived` 时确认运行在LWP1268090，调用栈为：`cameraLoop` → `EVT3Decoder::decode` → `decodeTest` → `addEvent2Buffer` → `eventStreamArrived` → `OnEventsReceived`。该线程的36–40%同时包含厂商EVT3解码、SDK分发和本项目的首次事件拷贝，现有采样不能继续拆分三者。
- 六次热线程栈样本大多落在等待点：CaptureLoop在nanosleep、SDK cameraLoop在waitNextBuffer、MPP在condwait或mpp_put_frame、USB在libusb poll。说明处理具有突发性；这些等待栈不能用来否定top-H测得的CPU占比，也不足以细分Capture内部PollEvents/Accumulate。
- 六次采样原始输出：`/home/topeet/.trae-cn-server/ai-agent/command-execution/77509e812e5ece20c68107e31c2959c6/output.log`。GDB附着附近13:25:46出现一个19.9fps统计窗口，随后恢复30fps，该窗口可能受调试暂停扰动，不作为常态性能结论。
- 假设修正：E（Accumulate单独主导约一核）=REJECTED；F（SDK/事件接收路径为主要组成）=CONFIRMED，其中厂商解码与本项目回调/拷贝的内部占比=INCONCLUSIVE；G（MPP/RGA/网络完全没有CPU贡献）=REJECTED，MPP实测为次级但显著贡献，RGA/Gst较小。
- 最终判断：高CPU确由事件洪峰驱动，但分布在厂商SDK解码+回调、Capture处理、MPP编码和USB传输多个线程。消除两次memcpy或优化Accumulate只能降低其中一部分，不能预期消除全部120% CPU。若需精确最小优化补丁，下一步只在OnEventsReceived、PollEventsAsync、Accumulate周围增加分阶段CPU计时。
