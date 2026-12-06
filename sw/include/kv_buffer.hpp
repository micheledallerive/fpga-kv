#pragma once

#include <coyote/cThread.hpp>
#include <cstddef>
#include <map>
#include <memory>
#include <span>
#include <utility>

namespace kvcache::detail {
class KvBufferRegistry {
private:
  coyote::cThread *cthread_{nullptr};
  std::map<uintptr_t, size_t> mapped_{};

public:
  KvBufferRegistry(coyote::cThread *cthread) : cthread_{cthread} {}

  bool contains(const void *ptr, size_t len) {
    if (cthread_ == nullptr)
      return false;

    auto it = mapped_.find(reinterpret_cast<uintptr_t>(ptr));
    return it != mapped_.end() && it->second == len;
  }

  void map(void *ptr, size_t len) {
    if (cthread_ == nullptr)
      throw std::logic_error("Cache is closed");
    auto start = reinterpret_cast<uintptr_t>(ptr);
    auto next = mapped_.lower_bound(start);
    bool overlapsNext = next != mapped_.end() && next->first < start + len;
    bool overlapsPrev =
        next != mapped_.begin() &&
        std::prev(next)->first + std::prev(next)->second > start;
    if (overlapsNext || overlapsPrev)
      throw std::invalid_argument("Buffer overlaps a registered buffer");
    cthread_->userMap(ptr, len, -1, true);
    mapped_.emplace(start, len);
  }

  void unmap(void *ptr) {
    if (cthread_ == nullptr ||
        mapped_.erase(reinterpret_cast<uintptr_t>(ptr)) == 0)
      return;
    cthread_->userUnmap(ptr);
  }

  void close() {
    for (const auto &[ptr, _] : mapped_) {
      cthread_->userUnmap(reinterpret_cast<void *>(ptr));
    }
    mapped_.clear();
    cthread_ = nullptr;
  }
};
} // namespace kvcache::detail

namespace kvcache {
class KvCache;

class KvBuffer {
public:
  KvBuffer(const KvBuffer &) = delete;
  KvBuffer &operator=(const KvBuffer &) = delete;

  // A moved-from KvBuffer is empty (like a moved-from unique_ptr): its span is
  // empty, so the cache rejects it as unregistered
  KvBuffer(KvBuffer &&other) noexcept
      : registry_{std::move(other.registry_)},
        buffer_{std::exchange(other.buffer_, {})} {}
  KvBuffer &operator=(KvBuffer &&other) noexcept {
    if (this != &other) {
      release();
      registry_ = std::move(other.registry_);
      buffer_ = std::exchange(other.buffer_, {});
    }
    return *this;
  }

  ~KvBuffer() { release(); }

  std::span<std::byte> asSpan() const noexcept { return buffer_; }

private:
  friend class KvCache;
  KvBuffer(std::weak_ptr<detail::KvBufferRegistry> registry, void *ptr,
           size_t size)
      : registry_{std::move(registry)},
        buffer_{reinterpret_cast<std::byte *>(ptr), size} {
    if (auto reg = registry_.lock())
      reg->map(buffer_.data(), buffer_.size());
  }
  void release() {
    if (auto reg = registry_.lock()) {
      reg->unmap(buffer_.data());
    }
    registry_.reset();
    buffer_ = {};
  }

  std::weak_ptr<detail::KvBufferRegistry> registry_;
  std::span<std::byte> buffer_;
};
} // namespace kvcache
