"""
stream_server.py - 视频流服务器（UDP/TCP 双模式支持）

UDP 模式：
  - 使用 UDP socket 接收分片数据包，在应用层进行分片重组
  - 避免 IP 层分片，减少丢包风险
  - 支持大帧（如 H.264 IDR 帧）的可靠传输

TCP 模式：
  - 每个客户端一个 TCP 连接
  - 流式接收，无需分片

通用功能：
  - H.264 解码（复用 h264_decoder.H264Decoder）
  - 解码统计（FPS、延迟等）
"""

import logging
import socket
import struct
import threading
import time
import numpy as np
from typing import Optional

from h264_decoder import H264Decoder, DecodedFrame

logger = logging.getLogger("stream_server")

# === UDP 分片协议常量 ===
# 与发送端 StreamSender::kMagic 一致 (0x32484B52 "RKH2")
# 发送端使用 htobe32() 将主机字节序转为网络字节序（大端）：
#   主机 0x32484B52 -> 内存存储 52 4B 48 32 (小端)
#   htobe32() 后 -> 网络传输 32 48 4B 52 (大端)
# Python struct.unpack('>I', ...) 读取网络字节序 -> 0x32484B52
MAGIC = 0x32484B52

# UDP 分片头部：magic(4) + frame_id(4) + frag_idx(2) + frag_total(2) = 12 bytes
FRAG_HEADER_SIZE = 12
FRAG_HEADER_FMT = '>IIHH'

# 每片数据大小（不含头部）
kUdpFragDataSize = 1200

# H.264 NAL 单元类型
NAL_TYPE_SLICE_IDR = 5   # IDR slice（关键帧）


def parse_nal_type(data: bytes) -> Optional[int]:
    """解析 H.264 数据的第一个 NAL 单元类型"""
    if len(data) < 4:
        return None
    if data[0] == 0 and data[1] == 0 and data[2] == 0 and data[3] == 1:
        nal_start = 4
    elif data[0] == 0 and data[1] == 0 and data[2] == 1:
        nal_start = 3
    else:
        return None
    if nal_start >= len(data):
        return None
    return data[nal_start] & 0x1F


def contains_idr(data: bytes) -> bool:
    """检查 H.264 数据中是否包含 IDR NAL 单元 (nal_type=5)
    
    MPP 编码的关键帧结构: SPS(7) + PPS(8) + SEI(6) + IDR(5)
    需要扫描整个数据，找到第一个非 SPS/PPS/SEI 的 slice 类型
    """
    # 查找所有起始码，检查是否有 IDR
    import re
    # 匹配 00 00 00 01 或 00 00 01 起始码
    patterns = [b'\x00\x00\x00\x01', b'\x00\x00\x01']
    
    pos = 0
    while pos < len(data):
        # 查找下一个起始码
        found = False
        for p in patterns:
            idx = data.find(p, pos)
            if idx != -1:
                pos = idx + len(p)
                found = True
                break
        if not found or pos >= len(data):
            break
        nal_type = data[pos] & 0x1F
        if nal_type == NAL_TYPE_SLICE_IDR:
            return True
    return False


class FragmentReassembler:
    """UDP 分片重组器"""

    def __init__(self):
        self._fragments: dict = {}  # frame_id -> {'total', 'parts', 'ts'}
        self._lock = threading.Lock()
        self._timeout_sec = 5.0

    def add_fragment(self, data: bytes) -> Optional[bytes]:
        """添加分片数据，收齐后返回完整帧（不含 UDP 分片头）"""
        if len(data) < FRAG_HEADER_SIZE:
            return None

        magic, frame_id, frag_idx, frag_total = struct.unpack_from(FRAG_HEADER_FMT, data, 0)
        if magic != MAGIC:
            return None

        frag_data = data[FRAG_HEADER_SIZE:]

        with self._lock:
            if frame_id not in self._fragments:
                self._fragments[frame_id] = {'total': frag_total, 'parts': {}, 'ts': time.time()}

            frag = self._fragments[frame_id]

            if frag['total'] != frag_total:
                # 不兼容，重置（新帧）
                self._fragments[frame_id] = {'total': frag_total, 'parts': {}, 'ts': time.time()}
                frag = self._fragments[frame_id]

            frag['parts'][frag_idx] = frag_data

            if len(frag['parts']) >= frag_total:
                result = b''
                missing = False
                for i in range(frag_total):
                    if i not in frag['parts']:
                        missing = True
                        break
                    result += frag['parts'][i]
                del self._fragments[frame_id]
                if missing:
                    return None
                return result

        return None

    def cleanup_old(self):
        """清理超时的未完成分片"""
        with self._lock:
            now = time.time()
            expired = [fid for fid, f in self._fragments.items() if now - f['ts'] > self._timeout_sec]
            for fid in expired:
                del self._fragments[fid]

    @property
    def pending_count(self) -> int:
        with self._lock:
            return len(self._fragments)


class Packet:
    """解码后的 H.264 码流包"""
    __slots__ = ('data', 'pts', 'keyframe')

    def __init__(self, data: bytes, pts: int, keyframe: bool):
        self.data = data
        self.pts = pts
        self.keyframe = keyframe


class PacketQueue:
    """码流包队列"""

    def __init__(self, max_size: int = 30):
        self._queue: list[Packet] = []
        self._max_size = max_size
        self._lock = threading.Lock()
        self._not_empty = threading.Condition(self._lock)
        self.dropped_count = 0
        self.waiting_keyframe = True

    def put(self, packet: Packet) -> bool:
        with self._not_empty:
            if self.waiting_keyframe:
                # 等待包含 IDR 的关键帧（扫描整个数据，因为关键帧可能是 SPS+PPS+SEI+IDR）
                if not contains_idr(packet.data):
                    self.dropped_count += 1
                    # 每 30 次丢弃打印一次 DEBUG 日志，避免刷屏
                    if self.dropped_count % 30 == 1:
                        logger.debug(
                            f"waiting_keyframe: dropping non-IDR packet "
                            f"(dropped={self.dropped_count}, pkt_size={len(packet.data)}, "
                            f"keyframe={packet.keyframe})"
                        )
                    return True

            if len(self._queue) >= self._max_size:
                self._queue.pop(0)
                self.dropped_count += 1

            self._queue.append(packet)

            if self.waiting_keyframe and contains_idr(packet.data):
                self.waiting_keyframe = False
                logger.info(f"IDR frame detected, exiting waiting_keyframe mode (dropped={self.dropped_count})")

            self._not_empty.notify()
            return True

    def get(self, timeout: float = 1.0) -> Optional[Packet]:
        with self._not_empty:
            if not self._not_empty.wait_for(lambda: len(self._queue) > 0, timeout=timeout):
                return None
            return self._queue.pop(0)

    def qsize(self) -> int:
        with self._lock:
            return len(self._queue)

    def reset(self):
        with self._not_empty:
            self._queue.clear()
            self.dropped_count = 0
            self.waiting_keyframe = True


class FrameStore:
    """线程安全的帧存储"""

    def __init__(self):
        self._frame: Optional[DecodedFrame] = None
        self._lock = threading.Lock()
        self._new_frame = False

    def put(self, frame: DecodedFrame):
        with self._lock:
            self._frame = frame
            self._new_frame = True

    def consume_new(self) -> Optional[DecodedFrame]:
        with self._lock:
            if not self._new_frame:
                return None
            self._new_frame = False
            return self._frame

    def get_latest(self) -> Optional[DecodedFrame]:
        with self._lock:
            return self._frame

    def reset(self):
        with self._lock:
            self._frame = None
            self._new_frame = False


class ClientSession:
    """客户端会话"""

    def __init__(self, addr: tuple[str, int], session_id: int,
                 max_queue: int = 30, hwaccel: str = None):
        self.addr = addr
        self.session_id = session_id
        self.running = True

        # 解码器（复用 H264Decoder）
        self.decoder = H264Decoder(hwaccel=hwaccel)

        # 码流包队列
        self.packet_queue = PacketQueue(max_size=max_queue)

        # 帧存储
        self.frame_store = FrameStore()

        # 统计信息
        self.recv_count = 0
        self.decode_fps = 0.0
        self._frame_count = 0
        self._fps_last_time = time.time()

        # 分片重组器
        self._reassembler = FragmentReassembler()

        # 解码线程
        self._decode_thread = None

        # 首次关键帧标志
        self._first_keyframe_logged = False

    def start(self):
        self._decode_thread = threading.Thread(target=self._decode_loop, daemon=True)
        self._decode_thread.start()

    def stop(self):
        self.running = False
        if self._decode_thread and self._decode_thread.is_alive():
            self._decode_thread.join(timeout=2.0)

    def _update_fps(self):
        self._frame_count += 1
        now = time.time()
        elapsed = now - self._fps_last_time
        if elapsed >= 1.0:
            self.decode_fps = self._frame_count / elapsed
            self._frame_count = 0
            self._fps_last_time = now

    def _decode_loop(self):
        logger.debug(f"Session #{self.session_id}: decode thread started")

        decode_errors = 0
        MAX_DECODE_ERRORS = 10

        while self.running:
            packet = self.packet_queue.get(timeout=1.0)
            if packet is None:
                continue

            # 使用 H264Decoder 解码
            try:
                frames = list(self.decoder.decode(packet.data, pts=packet.pts))
            except Exception as e:
                logger.error(f"Session #{self.session_id}: decode exception: {e}")
                decode_errors += 1
                if decode_errors >= MAX_DECODE_ERRORS:
                    logger.warning(
                        f"Session #{self.session_id}: decode failed {decode_errors} times, "
                        f"re-entering waiting_keyframe mode"
                    )
                    # 异常也重置解码器
                    self.decoder.reset()
                    self.packet_queue.waiting_keyframe = True
                    decode_errors = 0
                continue

            if len(frames) == 0:
                decode_errors += 1
                # DEBUG 级别打印解码失败详情，避免刷屏
                if decode_errors <= 3 or decode_errors % 10 == 0:
                    logger.debug(
                        f"Session #{self.session_id}: decode produced 0 frames "
                        f"(errors={decode_errors}, pkt_size={len(packet.data)}, "
                        f"keyframe={packet.keyframe}, qsize={self.packet_queue.qsize()})"
                    )
                if decode_errors >= MAX_DECODE_ERRORS:
                    logger.warning(
                        f"Session #{self.session_id}: decode stalled for "
                        f"{decode_errors} packets, re-entering waiting_keyframe mode"
                    )
                    # 重置解码器，确保从干净状态开始解码新 IDR
                    self.decoder.reset()
                    self.packet_queue.waiting_keyframe = True
                    decode_errors = 0
                continue

            decode_errors = 0

            for decoded_frame in frames:
                # decoded_frame 是 h264_decoder.DecodedFrame (image: BGR ndarray, pts: int)
                # 包装为 FrameStore 需要的格式
                store_frame = DecodedFrame(
                    image=decoded_frame.image,
                    pts=decoded_frame.pts,
                    timestamp=time.time(),
                )
                self.frame_store.put(store_frame)
                self._update_fps()

        logger.debug(f"Session #{self.session_id}: decode thread stopped")

    def submit_packet(self, packet: Packet):
        self.packet_queue.put(packet)
        self.recv_count += 1


class DecodedFrame:
    """帧存储用的解码帧（与 h264_decoder.DecodedFrame 兼容）"""
    __slots__ = ('image', 'pts', 'timestamp')

    def __init__(self, image: np.ndarray, pts: int, timestamp: float):
        self.image = image
        self.pts = pts
        self.timestamp = timestamp


class StreamServer:
    """视频流服务器"""

    def __init__(self, host: str = '0.0.0.0', port: int = 8080,
                 hwaccel: str = None, max_queue: int = 30,
                 transport: str = 'udp'):
        self.host = host
        self.port = port
        self.hwaccel = hwaccel
        self.max_queue = max_queue
        self.transport = transport

        self._server_socket: Optional[socket.socket] = None
        self.running = False
        self._sessions: dict[tuple[str, int], ClientSession] = {}
        self._session_counter = 0
        self._lock = threading.Lock()
        self._session_timeout = 10.0

    def start(self):
        if self.transport == 'udp':
            self._start_udp()
        else:
            self._start_tcp()

    def stop(self):
        self.running = False
        if self._server_socket:
            try:
                self._server_socket.close()
            except Exception:
                pass
        with self._lock:
            for session in self._sessions.values():
                session.stop()
            self._sessions.clear()

    def _start_udp(self):
        self._server_socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self._server_socket.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._server_socket.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16 * 1024 * 1024)
        actual_buf = self._server_socket.getsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF)
        logger.info(f"UDP receive buffer: requested=16MB, actual={actual_buf // 1024}KB")
        self._server_socket.bind((self.host, self.port))
        self._server_socket.settimeout(1.0)
        self.running = True
        logger.info(f"Stream server listening on {self.host}:{self.port} (UDP)")
        threading.Thread(target=self._recv_loop_udp, daemon=True).start()

    def _start_tcp(self):
        self._server_socket = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._server_socket.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._server_socket.bind((self.host, self.port))
        self._server_socket.listen(5)
        self._server_socket.settimeout(1.0)
        self.running = True
        logger.info(f"Stream server listening on {self.host}:{self.port} (TCP)")
        threading.Thread(target=self._accept_loop_tcp, daemon=True).start()

    def _recv_loop_udp(self):
        logger.debug(f"UDP recv loop started on {self.host}:{self.port}")

        frag_count = 0
        reassembled_count = 0
        last_log_time = time.time()

        while self.running:
            try:
                data, addr = self._server_socket.recvfrom(65536)
            except socket.timeout:
                continue
            except OSError:
                break
            except Exception as e:
                logger.error(f"UDP recvfrom error: {e}")
                continue

            if len(data) < FRAG_HEADER_SIZE:
                continue

            magic = struct.unpack_from('>I', data, 0)[0]
            if magic != MAGIC:
                continue

            frag_count += 1

            session = self._get_or_create_session(addr)
            if session is None:
                continue

            result = session._reassembler.add_fragment(data)

            if result is not None:
                reassembled_count += 1
                self._parse_reassembled_packet(result, session)

            now = time.time()
            if now - last_log_time >= 5.0:
                last_log_time = now
                incomplete = session._reassembler.pending_count
                dec_fps = session.decode_fps
                qsize = session.packet_queue.qsize()
                dropped = session.packet_queue.dropped_count
                waiting_kf = session.packet_queue.waiting_keyframe
                # INFO 级别：dec_fps=0 或 incomplete>0 时说明有问题
                if dec_fps == 0 or incomplete > 0:
                    logger.info(
                        f"Session #{session.session_id}: "
                        f"frags={frag_count} assembled={reassembled_count} "
                        f"incomplete={incomplete} dec_fps={dec_fps:.1f} "
                        f"qsize={qsize} dropped={dropped} waiting_kf={waiting_kf}"
                    )
                else:
                    logger.debug(
                        f"Session #{session.session_id}: "
                        f"frags={frag_count} assembled={reassembled_count} "
                        f"incomplete={incomplete} dec_fps={dec_fps:.1f}"
                    )
                frag_count = 0
                reassembled_count = 0

            if frag_count > 0 and frag_count % 2000 == 0:
                session._reassembler.cleanup_old()

        logger.debug("UDP recv loop stopped")

    def _parse_reassembled_packet(self, data: bytes, session: ClientSession):
        """解析重组后的完整帧数据: size(4) + pts(8) + keyframe(1) + h264_data"""
        if len(data) < 13:
            logger.warning(f"Session #{session.session_id}: reassembled data too short: {len(data)} bytes")
            return

        size, pts, keyframe = struct.unpack_from('>IQB', data, 0)
        total = 13 + size

        if len(data) < total:
            logger.warning(f"Session #{session.session_id}: data truncated: expected={total}, got={len(data)}")
            return

        frame_data = bytes(data[13:total])

        # 首次关键帧：打印摘要信息
        if keyframe and not session._first_keyframe_logged:
            session._first_keyframe_logged = True
            nal_type = parse_nal_type(frame_data)
            has_idr = contains_idr(frame_data)
            logger.info(
                f"Session #{session.session_id}: keyframe size={len(frame_data)} "
                f"nal_type={nal_type} contains_idr={has_idr}"
            )
            if not has_idr:
                # IDR 缺失是严重问题，打印 hex 帮助诊断
                hex_preview = frame_data[:64].hex(' ')
                logger.error(
                    f"Session #{session.session_id}: keyframe has no IDR! "
                    f"hex preview: {hex_preview}"
                )

        pkt = Packet(data=frame_data, pts=pts, keyframe=bool(keyframe))
        session.submit_packet(pkt)

    def _accept_loop_tcp(self):
        while self.running:
            try:
                client_socket, addr = self._server_socket.accept()
                logger.info(f"TCP connection from {addr}")
                session = self._get_or_create_session(addr)
                if session:
                    thread = threading.Thread(
                        target=self._recv_loop_tcp,
                        args=(client_socket, addr, session),
                        daemon=True,
                    )
                    thread.start()
            except socket.timeout:
                continue
            except OSError:
                break
            except Exception as e:
                logger.error(f"TCP accept error: {e}")

    def _recv_loop_tcp(self, sock: socket.socket, addr: tuple, session: ClientSession):
        """TCP 接收循环: magic(4) + size(4) + pts(8) + keyframe(1) + data"""
        logger.info(f"TCP recv loop started for {addr}")

        while self.running and session.running:
            try:
                magic_bytes = self._recv_exact(sock, 4)
                if magic_bytes is None:
                    break
                magic_val = struct.unpack('>I', magic_bytes)[0]
                if magic_val != MAGIC:
                    logger.warning(f"TCP magic mismatch: expected 0x{MAGIC:08X}, got 0x{magic_val:08X}")
                    break

                header = self._recv_exact(sock, 13)
                if header is None:
                    break

                size, pts, keyframe = struct.unpack('>IQB', header)
                frame_data = b''
                if size > 0:
                    frame_data = self._recv_exact(sock, size)
                    if frame_data is None:
                        break

                pkt = Packet(data=frame_data, pts=pts, keyframe=bool(keyframe))
                session.submit_packet(pkt)

            except ConnectionResetError:
                logger.info(f"Connection reset: {addr}")
                break
            except BrokenPipeError:
                logger.info(f"Broken pipe: {addr}")
                break
            except Exception as e:
                logger.error(f"TCP recv error: {e}")
                break

        sock.close()
        self._remove_session(addr)

    @staticmethod
    def _recv_exact(sock: socket.socket, n: int) -> Optional[bytes]:
        data = b''
        while len(data) < n:
            try:
                chunk = sock.recv(n - len(data))
                if not chunk:
                    return None
                data += chunk
            except socket.timeout:
                return None
            except OSError:
                return None
        return data

    def _get_or_create_session(self, addr: tuple) -> ClientSession:
        with self._lock:
            if addr in self._sessions:
                return self._sessions[addr]

            self._session_counter += 1
            session_id = self._session_counter

            session = ClientSession(
                addr=addr,
                session_id=session_id,
                max_queue=self.max_queue,
                hwaccel=self.hwaccel,
            )
            session.start()
            self._sessions[addr] = session
            logger.info(f"Session #{session_id} started from {addr[0]}")
            return session

    def _remove_session(self, addr: tuple):
        with self._lock:
            if addr in self._sessions:
                session = self._sessions.pop(addr)
                session.stop()
                logger.info(f"Session #{session.session_id} removed for {addr}")

    def cleanup_stale(self):
        with self._lock:
            now = time.time()
            stale_addrs = []
            for addr, session in self._sessions.items():
                if session.decode_fps == 0 and now - session._fps_last_time > self._session_timeout:
                    stale_addrs.append(addr)
            for addr in stale_addrs:
                self._sessions.pop(addr, None)

    def get_active_sessions(self) -> dict:
        with self._lock:
            return {sid: s for addr, s in self._sessions.items()
                    for sid in [s.session_id]
                    if s.running}
