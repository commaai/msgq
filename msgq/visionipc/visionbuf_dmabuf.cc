#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "msgq/visionipc/visionbuf.h"

#define HANDLE_EINTR(x)                                       \
  ({                                                          \
    decltype(x) ret;                                          \
    int try_cnt = 0;                                          \
    do {                                                      \
      ret = (x);                                              \
    } while (ret == -1 && errno == EINTR && try_cnt++ < 100); \
    ret;                                                      \
  })

struct DmaHeapHandle {
  DmaHeapHandle() {
    fd = open("/dev/dma_heap/system", O_RDWR | O_CLOEXEC);
    assert(fd >= 0);
  }
  ~DmaHeapHandle() {
    if (fd >= 0) close(fd);
  }
  int fd = -1;
};

static int dma_heap_fd() {
  static DmaHeapHandle fh;
  return fh.fd;
}

void VisionBuf::allocate(size_t length) {
  size_t alloc_len = ((length + sizeof(uint64_t)) + 4095) & ~size_t(4095);
  struct dma_heap_allocation_data alloc = {
    .len = alloc_len,
    .fd = 0,
    .fd_flags = O_RDWR | O_CLOEXEC,
    .heap_flags = 0,
  };

  int err = HANDLE_EINTR(ioctl(dma_heap_fd(), DMA_HEAP_IOCTL_ALLOC, &alloc));
  assert(err == 0);

  void *mmap_addr = mmap(NULL, alloc_len, PROT_READ | PROT_WRITE, MAP_SHARED, alloc.fd, 0);
  assert(mmap_addr != MAP_FAILED);

  struct dma_buf_sync start_sync = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE };
  HANDLE_EINTR(ioctl(alloc.fd, DMA_BUF_IOCTL_SYNC, &start_sync));
  memset(mmap_addr, 0, alloc_len);
  struct dma_buf_sync end_sync = { .flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE };
  HANDLE_EINTR(ioctl(alloc.fd, DMA_BUF_IOCTL_SYNC, &end_sync));

  this->len = length;
  this->mmap_len = alloc_len;
  this->addr = mmap_addr;
  this->handle = 0;
  this->fd = alloc.fd;
  this->frame_id = (uint64_t *)((uint8_t *)this->addr + this->len);
}

void VisionBuf::import() {
  assert(this->fd >= 0);
  this->handle = 0;
  this->addr = mmap(NULL, this->mmap_len, PROT_READ | PROT_WRITE, MAP_SHARED, this->fd, 0);
  assert(this->addr != MAP_FAILED);
  this->frame_id = (uint64_t *)((uint8_t *)this->addr + this->len);
}

void VisionBuf::init_yuv(size_t init_width, size_t init_height, size_t init_stride, size_t init_uv_offset) {
  this->width = init_width;
  this->height = init_height;
  this->stride = init_stride;
  this->uv_offset = init_uv_offset;

  this->y = (uint8_t *)this->addr;
  this->uv = this->y + this->uv_offset;
}

int VisionBuf::sync(int dir) {
  assert(dir == VISIONBUF_SYNC_FROM_DEVICE || dir == VISIONBUF_SYNC_TO_DEVICE);
  struct dma_buf_sync sync_data = {};
  if (dir == VISIONBUF_SYNC_FROM_DEVICE) {
    sync_data.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
  } else {
    sync_data.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
  }
  return HANDLE_EINTR(ioctl(this->fd, DMA_BUF_IOCTL_SYNC, &sync_data));
}

int VisionBuf::free() {
  int err = 0;
  if (this->addr && this->addr != MAP_FAILED) {
    err = munmap(this->addr, this->mmap_len);
    this->addr = nullptr;
  }
  if (this->fd >= 0) {
    int close_err = close(this->fd);
    this->fd = -1;
    if (err == 0) err = close_err;
  }
  return err;
}

uint64_t VisionBuf::get_frame_id() {
  return *frame_id;
}

void VisionBuf::set_frame_id(uint64_t id) {
  *frame_id = id;
}
