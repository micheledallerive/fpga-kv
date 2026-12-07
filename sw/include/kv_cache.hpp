#pragma once

#include "coyote/cOps.hpp"
#include "file_lock.hpp"
#include "kv_buffer.hpp"
#include "kv_defs.hpp"
#include <algorithm>
#include <bit>
#include <boost/preprocessor/tuple/rem.hpp>
#include <coyote/cThread.hpp>
#include <cstring>
#include <linux/mman.h>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <sys/mman.h>
#include <type_traits>
#include <unistd.h>

namespace kvcache {

using Key = uint64_t;

namespace detail {

inline uint64_t getCsr(const coyote::cThread &thread, detail::Registers reg) {
  return thread.getCSR(static_cast<uint32_t>(reg));
}
template <typename T>
  requires std::integral<T> || std::is_enum_v<T>
inline void setCsr(coyote::cThread &thread, detail::Registers reg, T val) {
  thread.setCSR(static_cast<uint64_t>(val), static_cast<uint32_t>(reg));
}
} // namespace detail

class KvCache {
private:
  using Registers = detail::Registers;
  using Operations = detail::Operations;
  using Status = detail::Status;

  static constexpr size_t kMapChunk = coyote::MAX_TRANSFER_SIZE;
  static constexpr size_t kMaxSets = kMaxCacheEntries / kAssoc;
  static_assert(kMaxSets > 0);
  static constexpr uint32_t kFpgaDevice = 0;

  std::unique_ptr<coyote::cThread> thread_;
  uint32_t blockBytes_;
  size_t cacheBytes_;
  void *hmem_;
  std::shared_ptr<detail::KvBufferRegistry> registry_;
  std::optional<detail::FileLock> ownerLock_{std::nullopt};
  mutable detail::OpLock opLock_;

private:
  void startOperation(Key key, Operations op,
                      detail::RequestMetadata metadata = {}) const {
    setCsr(*thread_, Registers::Key, key);
    setCsr(*thread_, Registers::ReqMetadata, std::bit_cast<uint64_t>(metadata));
    setCsr(*thread_, Registers::Control, op);
  }
  inline Status getStatus() const {
    return static_cast<Status>(getCsr(*thread_, Registers::Status));
  }
  inline Status waitWhile(Status pending) const {
    Status s;
    while ((s = getStatus()) == pending) {
    }
    return s;
  }
  static inline void *initHBM(coyote::cThread &thread, size_t allocBytes) {
    void *mem =
        mmap(nullptr, allocBytes, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | MAP_HUGE_2MB, -1, 0);
    if (mem == MAP_FAILED)
      return nullptr;
    memset(mem, 0, allocBytes);
    for (size_t off = 0; off < allocBytes; off += kMapChunk) {
      char *chunk = static_cast<char *>(mem) + off;
      size_t len = std::min(kMapChunk, allocBytes - off);
      thread.userMap(chunk, len); // own driver entry, own HBM block
      coyote::syncSg sg = {.addr = chunk, .len = len};
      thread.invoke(coyote::CoyoteOper::LOCAL_OFFLOAD,
                    sg); // starts at the entry start (MMU-02)
    }
    return mem;
  }

  // Throws if buf is not registered with this cache (or was moved from) or is
  // smaller than a block
  void checkBuffer(const KvBuffer &buf) const {
    auto span = buf.asSpan();
    if (!registry_->contains(span.data(), span.size()))
      throw std::invalid_argument("Unregistered buffer!");
    if (span.size_bytes() < blockBytes_)
      throw std::invalid_argument("Span must cover at least block size");
  }

  explicit KvCache(std::unique_ptr<coyote::cThread> thread, size_t cacheBytes,
                   uint32_t blockBytes, void *hmem, bool owned,
                   std::optional<detail::FileLock> ownerLock, int32_t vfid)
      : thread_{std::move(thread)}, blockBytes_{blockBytes},
        cacheBytes_{cacheBytes}, hmem_{hmem},
        registry_{std::make_shared<detail::KvBufferRegistry>(thread_.get())},
        ownerLock_{std::move(ownerLock)}, opLock_{vfid, kFpgaDevice} {
    if (owned) {
      assert(ownerLock_.has_value());
      if (!clear())
        throw std::runtime_error("KvCache clear failed");
      ownerLock_->markReady();
    }
  }

public:
  // pinGranularity: cycles per pin tick; a lease lasts 32 ticks
  static std::unique_ptr<KvCache>
  owned(int32_t vfid, size_t cacheBytes, uint32_t blockBytes,
        uint64_t pinGranularity = kPinGranularity) {
    if (blockBytes == 0 || blockBytes % (64 * kCardChannels) != 0 ||
        blockBytes >= (1ULL << kMaxBlockBytesBits)) {
      throw std::invalid_argument("Block bytes must be > 0, a multiple of 64 * "
                                  "(card channels) and fit in " +
                                  std::to_string(kMaxBlockBytesBits) + " bits");
    }

    auto ownerLock = detail::FileLock::acquire(vfid, kFpgaDevice);

    // Any set count works, not only powers of two
    size_t sets = std::min(cacheBytes / (blockBytes * kAssoc), kMaxSets);
    if (sets == 0)
      throw std::invalid_argument(
          "HBM cannot fit a single set, increase cacheBytes");

    auto thread =
        std::make_unique<coyote::cThread>(vfid, getpid(), kFpgaDevice);

    void *hmem = initHBM(*thread, cacheBytes);
    if (hmem == nullptr) {
      throw std::runtime_error("Could not allocate HBM");
    }
    setCsr(*thread, Registers::HBMAddr, reinterpret_cast<uintptr_t>(hmem));
    setCsr(*thread, Registers::Ctid, thread->getCtid());

    setCsr(*thread, Registers::BlockBytes, blockBytes);
    setCsr(*thread, Registers::NumSets, sets);

    setCsr(*thread, Registers::PinGranularity, pinGranularity);

    // new: make_unique cannot reach the private constructor
    return std::unique_ptr<KvCache>{new KvCache{std::move(thread), cacheBytes,
                                                blockBytes, hmem, true,
                                                std::move(ownerLock), vfid}};
  }

  static std::unique_ptr<KvCache>
  attach(int32_t vfid, std::optional<uint32_t> blockBytesOpt = std::nullopt) {
    if (!detail::FileLock::ownerReady(vfid, kFpgaDevice)) {
      throw std::runtime_error("There is no ready KvCache owner");
    }

    auto thread =
        std::make_unique<coyote::cThread>(vfid, getpid(), kFpgaDevice);
    uint32_t blockBytes =
        blockBytesOpt.value_or(detail::getCsr(*thread, Registers::BlockBytes));

    return std::unique_ptr<KvCache>{new KvCache{std::move(thread), 0,
                                                blockBytes, nullptr, false,
                                                std::nullopt, vfid}};
  }

  KvCache(const KvCache &) = delete;
  KvCache &operator=(const KvCache &) = delete;
  // Not movable: owned() and attach() hand out a std::unique_ptr
  KvCache(KvCache &&) = delete;
  KvCache &operator=(KvCache &&) = delete;

  ~KvCache() {
    registry_->close();
    if (hmem_ != nullptr) {
      for (size_t off = 0; off < cacheBytes_; off += kMapChunk)
        thread_->userUnmap(static_cast<char *>(hmem_) + off);
      munmap(hmem_, cacheBytes_);
    }
  }

  KvBuffer registerBuffer(void *ptr, size_t size) {
    if (size == 0)
      throw std::invalid_argument("Cannot register a 0-size buffer");
    return KvBuffer{registry_, ptr, size};
  }

  bool exists(Key key, bool pin = false) const {
    // std::cerr << "exists(" << key << ")" << std::endl;
    std::lock_guard lock{opLock_};
    startOperation(key, Operations::Exists,
                   detail::RequestMetadata{.pin = pin});
    return waitWhile(Status::Busy) == Status::Ok;
  }

  bool remove(Key key) {
    // std::cerr << "remove(" << key << ")" << std::endl;
    std::lock_guard lock{opLock_};
    startOperation(key, Operations::Remove);
    return waitWhile(Status::Busy) == Status::Ok;
  }

  struct PutRequest {
    Key key;
    const KvBuffer *buffer;
  };

  std::vector<bool> put_many(const std::vector<PutRequest> &requests) {
    // Check every buffer before starting any operation
    for (const auto &req : requests)
      checkBuffer(*req.buffer);
    std::vector<bool> ok(requests.size());
    for (size_t i = 0; i < requests.size(); ++i) {
      const auto &[k, b] = requests[i];
      ok[i] = put(k, *b);
    }
    return ok;
  }

  bool put(Key key, const KvBuffer &buf) {
    checkBuffer(buf);
    // std::cerr << "put(" << key << ")" << std::endl;
    std::lock_guard lock{opLock_};
    startOperation(key, Operations::Put);
    Status first = waitWhile(Status::Busy);
    if (first == Status::Full)
      return false;
    if (first != Status::DataTransfer) {
      std::cerr << "put " << key << ": status " << static_cast<uint32_t>(first)
                << std::endl;
      return false;
    }

    coyote::localSg sg = {.addr = buf.asSpan().data(), .len = blockBytes_};
    thread_->invoke(coyote::CoyoteOper::LOCAL_READ, sg);
    Status last = waitWhile(Status::DataTransfer);

    if (last != Status::Ok) {
      std::cerr << "put " << key << ": first " << static_cast<uint32_t>(first)
                << ", last " << static_cast<uint32_t>(last) << std::endl;
    }
    return last == Status::Ok;
  }

  struct GetRequest {
    Key key;
    const KvBuffer *buffer;
  };

  std::vector<bool> get_many(const std::vector<GetRequest> &requests) {
    // Check every buffer before starting any operation
    for (const auto &req : requests)
      checkBuffer(*req.buffer);
    std::vector<bool> ok(requests.size());
    for (size_t i = 0; i < requests.size(); ++i) {
      const auto &[k, b] = requests[i];
      ok[i] = get(k, *b);
    }
    return ok;
  }

  bool get(Key key, const KvBuffer &buffer) {
    checkBuffer(buffer);
    // std::cerr << "get(" << key << ")" << std::endl;
    std::lock_guard lock{opLock_};
    thread_->clearCompleted();
    startOperation(key, Operations::Get);
    if (waitWhile(Status::Busy) == Status::Miss)
      return false;

    coyote::localSg sg = {.addr = buffer.asSpan().data(), .len = blockBytes_};
    thread_->invoke(coyote::CoyoteOper::LOCAL_WRITE, sg);
    while (thread_->checkCompleted(coyote::CoyoteOper::LOCAL_WRITE) != 1) {
    }

    return waitWhile(Status::DataTransfer) == Status::Ok;
  }

  bool clear() {
    std::cerr << "clear()" << std::endl;
    std::lock_guard lock{opLock_};
    setCsr(*thread_, Registers::Control, Operations::Clear);
    return waitWhile(Status::Busy) == Status::Ok;
  }
};

} // namespace kvcache
