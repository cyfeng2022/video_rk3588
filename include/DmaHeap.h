/*
 * DmaHeap.h - dma-buf 分配与 mmap 工具类
 *
 * 通过 /dev/dma_heap 分配物理连续的 dma-buf，并提供 mmap 用户空间映射。
 * 这是兼容 DVS 等 CPU 渲染数据源的零拷贝关键：
 *   1. 分配 dma-buf fd
 *   2. mmap 得到虚拟地址
 *   3. CPU 直接写入该虚拟地址（事件渲染/SDK 输出）
 *   4. fd 传给 RGA/MPP，硬件直接读取 —— 无内存拷贝
 *
 * 同样适用于需要预分配目标 buffer 的 RGA 转换器。
 */
#ifndef VIDEO_PIPELINE_DMA_HEAP_H
#define VIDEO_PIPELINE_DMA_HEAP_H

#include <cstddef>

// 按 cma → linux,cma → system 顺序自动选择 dma-heap 分配 dma-buf。
// 优先 CMA（物理连续，RGA/MPP 最佳）；CMA 不存在或分配失败时回退 system heap。
// 返回 fd（-1 表示全部失败）。首次选择及运行中切换堆会打日志。
int AllocDmaBufAuto(size_t size);

class DmaHeap {
public:
    DmaHeap() = default;
    ~DmaHeap();

    // 分配 dma-buf，返回 fd（-1 表示失败）
    // size: 缓冲区大小
    int Alloc(size_t size);

    // mmap 映射 dma-buf 到用户空间，返回虚拟地址（nullptr 表示失败）
    // 调用者负责用 Unmap 释放
    static void* Map(int fd, size_t size);

    // 解除映射
    static void Unmap(void* ptr, size_t size);

    // 同步缓存（CPU 写入后，通知硬件读取前调用 begin）
    // ro: true=只读同步（硬件写完CPU读），false=CPU写完硬件读
    static void SyncBegin(int fd, bool ro = false);
    static void SyncEnd(int fd, bool ro = false);
};

// 可映射的 dma-buf 封装：同时持有 fd 与 mmap 地址，便于 CPU 渲染
struct MappedDmaBuffer {
    int     fd   = -1;
    size_t  size = 0;
    void*   ptr  = nullptr;

    MappedDmaBuffer() = default;
    // 分配并映射
    bool AllocAndMap(size_t size);
    ~MappedDmaBuffer();
    // 禁止拷贝
    MappedDmaBuffer(const MappedDmaBuffer&) = delete;
    MappedDmaBuffer& operator=(const MappedDmaBuffer&) = delete;
};

#endif // VIDEO_PIPELINE_DMA_HEAP_H
