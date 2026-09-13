"""
h264_decoder.py - H.264 硬件/软件解码器

基于 PyAV (FFmpeg) 实现 H.264 解码。PyAV 在 C 层调用 FFmpeg 解码器，
解码期间释放 GIL，因此可安全用于多线程流水线。

关键设计：
- 优先使用 rgb24 格式直接获取 BGR 数据，避免 YUV→BGR 转换的 stride 问题
- 所有 from_ndarray() 返回的 numpy 数组必须立即 .copy()，因为 PyAV 会复用底层缓冲区
- 支持硬件加速（vaapi / cuda / qsv），不可用时自动回退软件解码
"""

from __future__ import annotations

import logging
from dataclasses import dataclass

import numpy as np

logger = logging.getLogger(__name__)


@dataclass
class DecodedFrame:
    """解码后的视频帧"""
    image: np.ndarray   # BGR uint8, shape=(H, W, 3)，独立内存（已拷贝）
    pts: int             # 时间戳（微秒，与发送端一致）


class H264Decoder:
    """
    H.264 解码器，封装 PyAV CodecContext。

    每个客户端会话独立持有一个解码器实例。
    MPP 编码端设置 HEADER_MODE_EACH_IDR，每个 IDR 帧内嵌 SPS/PPS，
    解码器可从任意关键帧开始解码，无需额外初始化序列。
    """

    def __init__(self, hwaccel: str = None):
        """
        Args:
            hwaccel: 硬件加速类型，如 'vaapi'、'cuda'、'qsv'。
                     None 或 'none' 表示纯软件解码。
        """
        import av
        self._av = av
        self._cv2 = None

        self.codec = av.CodecContext.create('h264', 'r')
        self._hwaccel = hwaccel
        self._frame_count = 0
        self._error_count = 0
        self._use_rgb24 = True  # 优先使用 rgb24

        if hwaccel and hwaccel not in ('none', 'auto'):
            self._try_enable_hwaccel(hwaccel)
        else:
            logger.info("H.264 decoder: software decoding")

    def _try_enable_hwaccel(self, hwaccel: str):
        try:
            self.codec.options = {'hwaccel': hwaccel}
            logger.info(f"H.264 decoder: hardware acceleration = {hwaccel}")
        except Exception as e:
            logger.warning(f"hwaccel '{hwaccel}' unavailable ({e}), using software")

    def _get_cv2(self):
        if self._cv2 is None:
            import cv2
            self._cv2 = cv2
        return self._cv2

    def _frame_to_bgr(self, frame) -> np.ndarray:
        """
        将 AVFrame 转换为 BGR numpy 数组。

        策略：
        1. 优先用 rgb24 格式（直接 RGB，OpenCV 转 BGR）
        2. 回退到 yuv420p + cv2.cvtColor
        3. 所有 from_ndarray() 结果必须 .copy()，否则 PyAV 复用缓冲区导致残影
        """
        cv2 = self._get_cv2()

        if self._use_rgb24:
            try:
                # rgb24 格式：与 AVFrame 大小完全匹配，无 stride 问题
                # 必须 .copy()：to_ndarray() 返回的数组与 AVFrame 共享内存
                # PyAV 复用 AVFrame 缓冲区时数据会被覆盖 → 残影
                rgb = frame.to_ndarray(format='rgb24').copy()
                if rgb.ndim == 3 and rgb.shape[2] == 3:
                    bgr = cv2.cvtColor(rgb, cv2.COLOR_RGB2BGR)
                    return bgr
                # 如果形状不对，回退到 yuv420p
                self._use_rgb24 = False
                logger.warning("rgb24 returned unexpected shape, falling back to yuv420p")
            except Exception:
                self._use_rgb24 = False
                logger.warning("rgb24 not supported, falling back to yuv420p")

        # Fallback: yuv420p → BGR
        try:
            yuv = frame.to_ndarray(format='yuv420p').copy()
            if yuv.ndim == 2:
                bgr = cv2.cvtColor(yuv, cv2.COLOR_YUV2BGR_I420)
                return bgr
            # 如果是 3D (H, W, 3)，直接用 cvtColor
            if yuv.ndim == 3:
                bgr = cv2.cvtColor(yuv, cv2.COLOR_YUV2BGR_I420)
                return bgr
        except Exception as e:
            logger.error(f"yuv420p conversion failed: {e}")
            self._error_count += 1
            # 最后兜底：用原生格式 + 手动转换
            try:
                # 获取原生格式数据
                raw = frame.to_ndarray()
                if raw.ndim == 2 and raw.shape[0] == frame.height * 3 // 2:
                    bgr = cv2.cvtColor(raw, cv2.COLOR_YUV2BGR_I420)
                    return bgr
            except Exception:
                pass

        raise RuntimeError(f"Failed to convert frame to BGR, shape={frame.shape}")

    def decode(self, data: bytes, pts: int = 0):
        """
        解码一个 H.264 访问单元（可能返回 0~N 帧）。

        Args:
            data: H.264 NAL 数据（Annex B 格式，含起始码）
            pts:  时间戳（微秒）

        Yields:
            DecodedFrame — 独立内存的 BGR 帧
        """
        try:
            packet = self._av.Packet(data)
            frames = self.codec.decode(packet)
            for frame in frames:
                try:
                    bgr = self._frame_to_bgr(frame)
                    self._frame_count += 1
                    yield DecodedFrame(image=bgr, pts=pts)
                except Exception as e:
                    self._error_count += 1
                    logger.debug(f"frame_to_bgr failed: {e}")
        except self._av.error.InvalidDataError:
            self._error_count += 1
        except Exception as e:
            self._error_count += 1
            logger.debug(f"decode error: {e}")

    def flush(self):
        """刷新解码器内部缓冲（B 帧重排序残留），在流结束时调用"""
        try:
            for frame in self.codec.decode(None):
                try:
                    bgr = self._frame_to_bgr(frame)
                    yield DecodedFrame(image=bgr, pts=0)
                except Exception:
                    pass
        except Exception:
            pass

    def reset(self):
        """重置解码器状态，丢弃内部缓冲。在等待新 IDR 时调用，确保从干净状态开始"""
        try:
            self.codec = self._av.CodecContext.create('h264', 'r')
            if self._hwaccel and self._hwaccel not in ('none', 'auto'):
                try:
                    self.codec.options = {'hwaccel': self._hwaccel}
                except Exception:
                    pass
            self._frame_count = 0
            self._error_count = 0
            self._use_rgb24 = True
            logger.debug("H.264 decoder reset")
        except Exception as e:
            logger.error(f"Failed to reset decoder: {e}")

    @property
    def frame_count(self) -> int:
        return self._frame_count

    @property
    def error_count(self) -> int:
        return self._error_count
