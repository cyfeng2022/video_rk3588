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
#include <cerrno>
#include <atomic>

// Linux DMA-BUF sync ioctl（用户空间缓存同步）
#include <linux/dma-buf.h>

namespace {

struct HeapChoice {
    const char* path;
    const char* name;
};

// cma: 厂商内核（如 Rockchip）的 CMA 堆命名；linux,cma: 主线内核命名；两者语义相同
constexpr HeapChoice kHeapChoices[] = {
    {"/dev/dma_heap/cma",       "cma"},
    {"/dev/dma_heap/linux,cma", "linux,cma"},
    {"/dev/dma_heap/system",    "system"},
};

int AllocFromHeap(const char* path, size_t size) {
    int heap_fd = ::open(path, O_RDWR | O_CLOEXEC);
    if (heap_fd < 0) return -1;

    struct dma_heap_allocation_data alloc{};
    alloc.len = size;
    alloc.fd_flags = O_CLOEXEC | O_RDWR;

    int ret = ::ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &alloc);
    int err = errno;
    ::close(heap_fd);
    if (ret < 0) {
        errno = err;
        return -1;
    }
    return alloc.fd;
}

}  // namespace

int AllocDmaBufAuto(size_t size) {
    // 记录上次成功的堆，只在首次选择或发生切换时打印，避免每块缓冲刷屏
    static std::atomic<int> chosen{-1};
    int last_errno = 0;
    constexpr int kCount = sizeof(kHeapChoices) / sizeof(kHeapChoices[0]);
    for (int i = 0; i < kCount; ++i) {
        int fd = AllocFromHeap(kHeapChoices[i].path, size);
        if (fd >= 0) {
            int prev = chosen.exchange(i);
            if (prev < 0) {
                LOG_INFO("dma-buf heap: {}", kHeapChoices[i].name);
            } else if (prev != i) {
                LOG_WARN("dma-buf heap switched: {} -> {}",
                         kHeapChoices[prev].name, kHeapChoices[i].name);
            }
            return fd;
        }
        last_errno = errno;
    }
    LOG_ERROR("dma-buf alloc {} bytes failed (cma/linux,cma/system): {}",
              size, strerror(last_errno));
    errno = last_errno;
    return -1;
}

DmaHeap::~DmaHeap() {}

int DmaHeap::Alloc(size_t size) {
    // 优先 CMA（物理连续），不可用或耗尽时逐级回退
    return AllocDmaBufAuto(size);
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
