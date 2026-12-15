#pragma once

#include "coyote/cThread.hpp"
#include "kv_defs.hpp"
#include <cstddef>
#include <cstring>
#include <linux/mman.h>
#include <span>
#include <stdexcept>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>

namespace kvcache {

class Buffer {
public:
  virtual std::byte *data() const noexcept = 0;
  virtual size_t size() const noexcept = 0;
  virtual std::span<std::byte> span() const noexcept = 0;
};

#if EN_ROCM

#include <hip/amd_detail/amd_hip_runtime.h>
#include <hip/hip_runtime.h>
#include <iostream>

class GpuBuffer : public Buffer {
public:
  explicit GpuBuffer(size_t size, size_t alignment = 4096) {
    void *raw = nullptr;
    size_t roundUpLen = size + alignment - 1;
    auto err = hipMalloc(&raw, roundUpLen);
    if (err != hipSuccess)
      throw std::runtime_error("Could not allocate GPU memory");

    allocationData_ = {reinterpret_cast<std::byte *>(raw), roundUpLen};

    auto p = reinterpret_cast<uintptr_t>(raw) + alignment - 1;

    void *dataPtr = reinterpret_cast<void *>(p - p % alignment);
    alignedData_ = {reinterpret_cast<std::byte *>(dataPtr), size};
  }

  std::byte *data() const noexcept override { return alignedData_.data(); }
  size_t size() const noexcept override { return alignedData_.size(); }
  std::span<std::byte> span() const noexcept override { return alignedData_; }

  GpuBuffer(const GpuBuffer &) = delete;
  GpuBuffer &operator=(const GpuBuffer &) = delete;

  GpuBuffer(GpuBuffer &&other) noexcept
      : allocationData_{std::exchange(other.allocationData_, {})},
        alignedData_{std::exchange(other.alignedData_, {})} {}
  GpuBuffer &operator=(GpuBuffer &&other) noexcept {
    if (this == &other)
      return *this;
    release();
    allocationData_ = std::exchange(other.allocationData_, {});
    alignedData_ = std::exchange(other.alignedData_, {});
    return *this;
  }

  ~GpuBuffer() noexcept { release(); }

private:
  void release() noexcept {
    if (allocationData_.data() != nullptr) {
      auto err = hipFree(allocationData_.data());
      if (err != hipSuccess) {
        std::cerr << "Could not release resources during GpuBuffer destruction"
                  << std::endl;
      }
    }
    allocationData_ = {static_cast<std::byte *>(nullptr), 0};
    alignedData_ = {static_cast<std::byte *>(nullptr), 0};
  }
  std::span<std::byte> allocationData_{};
  std::span<std::byte> alignedData_{};
};

#endif

// Page-aligned host memory from mmap, for buffers registered with a
// KvCache. Each HostBuffer has its own pages, so two registered buffers
// never share a page. With huge = true it uses 2 MiB hugepages (keeps large
// buffers in the large TLB).
class HostBuffer : public Buffer {
public:
  explicit HostBuffer(size_t size, bool huge = false) : size_{size} {
    const size_t page = huge ? (size_t{2} << 20) : sysconf(_SC_PAGESIZE);
    mappedBytes_ = (size + page - 1) / page * page;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    if (huge)
      flags |= MAP_HUGETLB | MAP_HUGE_2MB;
    void *mem =
        mmap(nullptr, mappedBytes_, PROT_READ | PROT_WRITE, flags, -1, 0);
    if (mem == MAP_FAILED)
      throw std::runtime_error(huge ? "Could not allocate hugepage buffer"
                                    : "Could not allocate buffer");
    data_ = static_cast<std::byte *>(mem);
  }

  HostBuffer(const HostBuffer &) = delete;
  HostBuffer &operator=(const HostBuffer &) = delete;

  HostBuffer(HostBuffer &&other) noexcept
      : data_{std::exchange(other.data_, nullptr)}, size_{other.size_},
        mappedBytes_{other.mappedBytes_} {}
  HostBuffer &operator=(HostBuffer &&other) noexcept {
    if (this != &other) {
      release();
      data_ = std::exchange(other.data_, nullptr);
      size_ = other.size_;
      mappedBytes_ = other.mappedBytes_;
    }
    return *this;
  }

  ~HostBuffer() { release(); }

  std::byte *data() const noexcept override { return data_; }
  size_t size() const noexcept override { return size_; }
  std::span<std::byte> span() const noexcept override { return {data_, size_}; }

private:
  void release() noexcept {
    if (data_ != nullptr)
      munmap(data_, mappedBytes_);
    data_ = nullptr;
  }

  std::byte *data_{nullptr};
  size_t size_{0};
  size_t mappedBytes_{0};
};

class FpgaBuffer : public Buffer {
public:
  explicit FpgaBuffer(coyote::cThread *thread, size_t size)
      : thread_{thread}, size_{size} {
    void *mem =
        mmap(nullptr, size, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | MAP_HUGE_2MB, -1, 0);
    if (mem == MAP_FAILED)
      throw std::runtime_error("Could not mmap request size");
    memset(mem, 0, size);
    for (size_t off = 0; off < size; off += kMapChunk) {
      char *chunk = static_cast<char *>(mem) + off;
      size_t len = std::min(kMapChunk, size - off);
      thread->userMap(chunk, len);
      coyote::syncSg sg = {.addr = chunk, .len = len};
      thread->invoke(coyote::CoyoteOper::LOCAL_OFFLOAD, sg);
    }

    data_ = static_cast<std::byte *>(mem);
  }
  FpgaBuffer(const FpgaBuffer &) = delete;
  FpgaBuffer &operator=(const FpgaBuffer &) = delete;
  FpgaBuffer(FpgaBuffer &&other) noexcept
      : thread_{std::exchange(other.thread_, nullptr)},
        data_{std::exchange(other.data_, nullptr)}, size_{other.size_} {}
  FpgaBuffer &operator=(FpgaBuffer &&other) noexcept {
    if (this != &other) {
      release();
      thread_ = std::exchange(other.thread_, nullptr);
      data_ = std::exchange(other.data_, nullptr);
      size_ = other.size_;
    }
    return *this;
  }

  ~FpgaBuffer() { release(); }

  std::byte *data() const noexcept override { return data_; }
  size_t size() const noexcept override { return size_; }
  std::span<std::byte> span() const noexcept override { return {data_, size_}; }

private:
  void release() {
    if (data_ != nullptr) {
      for (size_t off = 0; off < size_; off += kMapChunk) {
        thread_->userUnmap(data_ + off);
      }
      munmap(data_, size_);
    }
  }

  coyote::cThread *thread_;
  size_t size_{0};
  std::byte *data_{nullptr};
};

} // namespace kvcache
