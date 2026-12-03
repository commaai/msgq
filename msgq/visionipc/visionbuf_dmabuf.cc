#include <string.h>
#include <assert.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <unistd.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>

#include "msgq/visionipc/visionbuf.h"

// keep trying if x gets interrupted by a signal
#define HANDLE_EINTR(x)                                       \
  ({                                                          \
    decltype(x) ret;                                          \
    int try_cnt = 0;                                          \
    do {                                                      \
      ret = (x);                                              \
    } while (ret == -1 && errno == EINTR && try_cnt++ < 100); \
    ret;                                                      \
  })

struct HeapFileHandle {
  HeapFileHandle() {
    fd = open("/dev/dma_heap/system", O_RDWR | O_CLOEXEC);
    assert(fd >= 0);
  }
  ~HeapFileHandle() {
    close(fd);
  }
  int fd = -1;
};

static int heap_fd() {
  static HeapFileHandle fh;
  return fh.fd;
}

static int dma_buf_sync(VisionBuf *buf, uint64_t flags) {
  struct dma_buf_sync sync_data = {.flags = flags};
  return HANDLE_EINTR(ioctl(buf->fd, DMA_BUF_IOCTL_SYNC, &sync_data));
}

void VisionBuf::allocate(size_t length) {
  struct dma_heap_allocation_data alloc = {0};
  alloc.len = length + sizeof(uint64_t);
  alloc.fd_flags = O_RDWR | O_CLOEXEC;

  int err = HANDLE_EINTR(ioctl(heap_fd(), DMA_HEAP_IOCTL_ALLOC, &alloc));
  assert(err == 0);

  this->len = length;
  this->mmap_len = alloc.len;
  this->fd = alloc.fd;
  this->import();

  err = this->begin_cpu_access(true);
  assert(err == 0);
  memset(this->addr, 0, this->mmap_len);
  err = this->end_cpu_access(true);
  assert(err == 0);
}

void VisionBuf::import(){
  assert(this->fd >= 0);
  this->addr = mmap(NULL, this->mmap_len, PROT_READ | PROT_WRITE, MAP_SHARED, this->fd, 0);
  assert(this->addr != MAP_FAILED);

  this->frame_id = (uint64_t*)((uint8_t*)this->addr + this->len);
}

void VisionBuf::init_yuv(size_t init_width, size_t init_height, size_t init_stride, size_t init_uv_offset){
  this->width = init_width;
  this->height = init_height;
  this->stride = init_stride;
  this->uv_offset = init_uv_offset;

  this->y = (uint8_t *)this->addr;
  this->uv = this->y + this->uv_offset;
}

// the CPU's accesses are bracketed with begin/end_cpu_access, so the handoff between producer and consumers needs nothing
int VisionBuf::sync(int dir) {
  return 0;
}

// each sync is cache maintenance over the whole buffer, repeated for every device the buffer is attached to (a camera
// frame is attached to the ISP, Venus and the GPU). so only the direction the CPU access needs is synced:
// - a read invalidates at the start, so it sees what the hardware wrote. its end has nothing to write back, so it's skipped
// - a write needs no invalidate at the start (WRITE is DMA_TO_DEVICE, a no-op for the CPU), and is cleaned at the end
int VisionBuf::begin_cpu_access(bool write) {
  return dma_buf_sync(this, DMA_BUF_SYNC_START | (write ? DMA_BUF_SYNC_WRITE : DMA_BUF_SYNC_READ));
}

int VisionBuf::end_cpu_access(bool write) {
  return write ? dma_buf_sync(this, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE) : 0;
}

// DMA_BUF_IOCTL_SYNC has no range, so a read of part of a buffer invalidates all of it, once per device. a heap buffer
// is ordinary cacheable memory, and arm64 lets userspace invalidate cache lines to the point of coherency itself (Linux
// sets SCTLR_EL1.UCI). so on arm64, only the lines read are invalidated, once. DC CIVAC also cleans, which is right for
// any line the CPU dirtied (the frame id after len, which the hardware never writes) and does nothing to the clean
// ones: CPU writes to the frame are cleaned by end_cpu_access(true)
int VisionBuf::begin_cpu_read(size_t start, size_t length) {
  if (start > this->mmap_len || length > this->mmap_len - start) return -1;
#ifdef __aarch64__
  uint64_t ctr;
  asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = 4 << ((ctr >> 16) & 0xf);  // DminLine: log2 of the smallest data cache line in 4-byte words
  const uintptr_t end = (uintptr_t)this->addr + start + length;
  for (uintptr_t p = ((uintptr_t)this->addr + start) & ~(line - 1); p < end; p += line) {
    asm volatile("dc civac, %0" : : "r"(p) : "memory");
  }
  asm volatile("dsb sy" : : : "memory");
  return 0;
#else
  return this->begin_cpu_access(false);
#endif
}

int VisionBuf::free() {
  int err = munmap(this->addr, this->mmap_len);
  if (err != 0) return err;

  return close(this->fd);
}

uint64_t VisionBuf::get_frame_id() {
  return *frame_id;
}

void VisionBuf::set_frame_id(uint64_t id) {
  *frame_id = id;
#ifdef __aarch64__
  // the CPUs' caches are coherent, but another process's read sync invalidates the whole buffer, which may discard
  // a dirty line. so the frame id is cleaned to the point of coherency right away
  asm volatile("dc cvac, %0\n dsb sy" : : "r"(frame_id) : "memory");
#endif
}
