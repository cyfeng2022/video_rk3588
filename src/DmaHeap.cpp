/*
 * DmaHeap.cpp - dma-buf 分配与 mmap 实现
 */
#include "DmaHeap.h"
#include "Logger.h"

#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/dma-heap.h>

#include <cstring>
#include <errno.h>

// Linux DMA-BUF sync ioctl（用户空间缓存同步）
#include <linux/dma-buf.h>

DmaHeap::~DmaHeap() {}

int DmaHeap::Alloc(size_t size) {
    // 优先使用 CMA heap（物理连续，RGA/MPP 最佳性能）
    int heap_fd = ::open("/dev/dma_heap/linux,cma", O_RDWR | O_CLOEXEC);
    if (heap_fd < 0) {
        // 回退到 system heap
        heap_fd = ::open("/dev/dma_heap/system", O_RDWR | O_CLOEXEC);
        if (heap_fd < 0) {
            LOG_ERROR("open dma_heap failed: {}", strerror(errno));
            return -1;
        }
    }

    struct dma_heap_allocation_data alloc{};
    alloc.len = size;
    alloc.fd_flags = O_CLOEXEC | O_RDWR;

    if (::ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &alloc) < 0) {
        LOG_ERROR("DMA_HEAP_IOCTL_ALLOC failed: {}", strerror(errno));
        ::close(heap_fd);
        return -1;
    }
    ::close(heap_fd);
    return alloc.fd;
}

void* DmaHeap::Map(int fd, size_t size) {
    void* ptr = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        LOG_ERROR("mmap dma-buf failed: {}", strerror(errno));
        return nullptr;
    }
    return ptr;
}

void DmaHeap::Unmap(void* ptr, size_t size) {
    if (ptr && ptr != MAP_FAILED)
        ::munmap(ptr, size);
}

void DmaHeap::SyncBegin(int fd, bool ro) {
    struct dma_buf_sync sync{};
    sync.flags = DMA_BUF_SYNC_START | (ro ? DMA_BUF_SYNC_READ : DMA_BUF_SYNC_RW);
    ::ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
}

void DmaHeap::SyncEnd(int fd, bool ro) {
    struct dma_buf_sync sync{};
    sync.flags = DMA_BUF_SYNC_END | (ro ? DMA_BUF_SYNC_READ : DMA_BUF_SYNC_RW);
    ::ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
}

// === MappedDmaBuffer ===

bool MappedDmaBuffer::AllocAndMap(size_t sz) {
    DmaHeap heap;
    fd = heap.Alloc(sz);
    if (fd < 0) return false;
    size = sz;
    ptr = DmaHeap::Map(fd, sz);
    if (!ptr) {
        ::close(fd);
        fd = -1;
        return false;
    }
    return true;
}

MappedDmaBuffer::~MappedDmaBuffer() {
    if (ptr) DmaHeap::Unmap(ptr, size);
    if (fd >= 0) ::close(fd);
}
