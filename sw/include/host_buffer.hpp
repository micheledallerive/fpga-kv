#pragma once

#include <cstddef>
#include <linux/mman.h>
#include <span>
#include <stdexcept>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>

// Page-aligned host memory from mmap, for buffers registered with a KvCache.
// Each HostBuffer has its own pages, so two registered buffers never share a
// page. With huge = true it uses 2 MiB hugepages (keeps large buffers in the
// large TLB).
class HostBuffer {
public:
  explicit HostBuffer(size_t size, bool huge = false) : size_{size} {
    const size_t page = huge ? (size_t{2} << 20) : sysconf(_SC_PAGESIZE);
    mappedBytes_ = (size + page - 1) / page * page;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    if (huge)
      flags |= MAP_HUGETLB | MAP_HUGE_2MB;
    void *mem = mmap(nullptr, mappedBytes_, PROT_READ | PROT_WRITE, flags, -1, 0);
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

  std::byte *data() const noexcept { return data_; }
  size_t size() const noexcept { return size_; }
  std::span<std::byte> span() const noexcept { return {data_, size_}; }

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
