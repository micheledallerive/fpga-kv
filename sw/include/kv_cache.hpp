#pragma once

#include "coyote/cDefs.hpp"
#include "coyote/cOps.hpp"
#include <boost/preprocessor/tuple/rem.hpp>
#include <chrono>
#include <coyote/cThread.hpp>
#include <cstring>
#include <linux/mman.h>
#include <span>
#include <stdexcept>
#include <sys/mman.h>
#include <unistd.h>

namespace {
constexpr unsigned flog2(unsigned long long n) {
  if (n == 0)
    throw "flog2(0) is undefined";
  return std::bit_width(n) - 1;
}

static inline constexpr size_t kCopyChunk = 8 << 20;
void chunked_memcpy(void *dst, const void *src, size_t len) {
  auto *d = static_cast<std::byte *>(dst);
  auto *s = static_cast<const std::byte *>(src);
  for (size_t offset = 0; offset < len; offset += kCopyChunk)
    std::memcpy(d + offset, s + offset, std::min(len - offset, kCopyChunk));
}
} // namespace

using Key = uint64_t;
static inline constexpr size_t kCardChannels = 2;
static inline constexpr size_t kAssoc = 32;
static inline constexpr size_t kMaxCacheEntries = 1024 * 64;
static inline constexpr size_t kMaxBlockBytesBits = 28;

static inline constexpr size_t kStagingBuffers = 2;
static inline constexpr size_t kMapChunk = coyote::MAX_TRANSFER_SIZE;

#define SET_CSR(thread, reg, value)                                            \
  do {                                                                         \
    thread.setCSR(static_cast<uint64_t>(value), static_cast<uint32_t>(reg));   \
  } while (0)

#define GET_CSR(thread, reg) thread.getCSR(static_cast<uint32_t>(reg))

class KvCache {
#if KV_PROFILE
public:
  struct Stats {
    uint64_t putCopyNs_ = 0, putDmaNs_ = 0, putCount_ = 0;
    uint64_t getDmaNs_ = 0, getCopyNs_ = 0, getCount_ = 0;
  };
  const Stats &stats() const { return stats_; }
  void resetStats() { stats_ = {}; }

private:
  static uint64_t nsSince(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now() - t)
        .count();
  }
  Stats stats_{};
#endif
private:
  static inline constexpr size_t kMaxSets = kMaxCacheEntries / kAssoc;
  static_assert(kMaxSets > 0);
  static inline constexpr size_t kMaxSetsBits = flog2(kMaxSets);

  enum class Registers : uint32_t {
    Control = 0,
    Key,
    Status,
    HBMAddr,
    Ctid,
    BlockBytes,
    SetBits
  };
  enum class Operations : uint32_t { Put = 1, Get, Exists, Remove, Clear };
  enum class Status : uint32_t { Busy = 0, Ok, Full, DataTransfer, Miss };

  mutable coyote::cThread thread_;
  uint32_t blockBytes_;
  size_t cacheBytes_;
  std::array<void *, kStagingBuffers> staging_;
  void *hmem_;

  void startOperation(Key key, Operations op) const {
    SET_CSR(thread_, Registers::Key, key);
    SET_CSR(thread_, Registers::Control, op);
  }

  Status getStatus() const {
    return static_cast<Status>(GET_CSR(thread_, Registers::Status));
  }

  Status waitWhile(Status pending) const {
    Status s;
    while ((s = getStatus()) == pending) {
    }
    return s;
  }

  void *initHBM(size_t allocBytes) const {
    void *mem =
        mmap(nullptr, allocBytes, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | MAP_HUGE_2MB, -1, 0);
    if (mem == MAP_FAILED)
      return nullptr;
    memset(mem, 0, allocBytes);
    for (size_t off = 0; off < allocBytes; off += kMapChunk) {
      char *chunk = static_cast<char *>(mem) + off;
      size_t len = std::min(kMapChunk, allocBytes - off);
      thread_.userMap(chunk, len); // own driver entry, own HBM block
      coyote::syncSg sg = {.addr = chunk, .len = len};
      thread_.invoke(coyote::CoyoteOper::LOCAL_OFFLOAD,
                     sg); // starts at the entry start (MMU-02)
    }
    return mem;
  }

public:
  explicit KvCache(int32_t vfid, size_t cacheBytes, uint32_t blockBytes)
      : thread_{vfid, getpid()}, blockBytes_{blockBytes},
        cacheBytes_{cacheBytes}, staging_{}, hmem_{nullptr} {
    if (blockBytes == 0 || blockBytes % (64 * kCardChannels) != 0 ||
        blockBytes >= (1ULL << kMaxBlockBytesBits)) {
      throw std::invalid_argument("Block bytes must be > 0, a multiple of 64 * "
                                  "(card channels) and fit in " +
                                  std::to_string(kMaxBlockBytesBits) + " bits");
    }

    uint64_t sets = cacheBytes / (blockBytes * kAssoc);
    if (sets == 0)
      throw std::invalid_argument(
          "HBM cannot fit a single set, increase cacheBytes");

    int setBits = flog2(sets);
    if (setBits > kMaxSetsBits)
      setBits = kMaxSetsBits;

    hmem_ = initHBM(cacheBytes);
    if (hmem_ == nullptr) {
      throw std::runtime_error("Could not allocate HBM");
    }
    SET_CSR(thread_, Registers::HBMAddr, reinterpret_cast<uintptr_t>(hmem_));
    SET_CSR(thread_, Registers::Ctid, thread_.getCtid());

    for (size_t i = 0; i < kStagingBuffers; ++i) {
      staging_[i] = thread_.getMem({coyote::CoyoteAllocType::HPF, blockBytes});
      if (staging_[i] == nullptr) {
        throw std::runtime_error("Could not allocate staging memory");
      }
    }
    SET_CSR(thread_, Registers::BlockBytes, blockBytes);

    SET_CSR(thread_, Registers::SetBits, setBits);

    clear();
  }
  ~KvCache() {
    for (size_t off = 0; off < cacheBytes_; off += kMapChunk)
      thread_.userUnmap(static_cast<char *>(hmem_) + off);
    munmap(hmem_, cacheBytes_);
  }

  KvCache(const KvCache &) = delete;
  KvCache &operator=(const KvCache &) = delete;

  bool exists(Key key) const {
    // std::cerr << "exists(" << key << ")" << std::endl;
    startOperation(key, Operations::Exists);
    return waitWhile(Status::Busy) == Status::Ok;
  }

  bool remove(Key key) {
    // std::cerr << "remove(" << key << ")" << std::endl;
    startOperation(key, Operations::Remove);
    return waitWhile(Status::Busy) == Status::Ok;
  }

  struct PutRequest {
    Key key;
    std::span<const std::byte> buffer;
  };

  std::vector<bool> put_many(const std::vector<PutRequest> &requests) {
    for (const auto &req : requests)
      if (req.buffer.size_bytes() < blockBytes_)
        throw std::invalid_argument("Span must cover at least block size");

    std::vector<bool> ok(requests.size(), false);
    if (requests.empty())
      return ok;

    const auto copy = [&](size_t idx, int bufferIdx) {
      std::memcpy(staging_[bufferIdx], requests[idx].buffer.data(),
                  blockBytes_);
    };

    const auto waitDone = [&]() -> Status {
      Status s;
      while ((s = getStatus()) == Status::Busy || s == Status::DataTransfer) {
      }
      return s;
    };

    size_t activeStagingIdx = 0;
    copy(0, activeStagingIdx);
    for (size_t i = 0; i < requests.size(); ++i) {
      size_t otherStagingIdx = (activeStagingIdx + 1) % kStagingBuffers;

      startOperation(requests[i].key, Operations::Put);
      bool waitingData = waitWhile(Status::Busy) == Status::DataTransfer;
      if (waitingData) {
        // Start DMA
        coyote::localSg sg = {.addr = staging_[activeStagingIdx],
                              .len = blockBytes_};
        thread_.invoke(coyote::CoyoteOper::LOCAL_READ, sg);
      } else {
        ok[i] = false;
      }

      // Overlap copy
      if (i + 1 < requests.size()) {
        copy(i + 1, otherStagingIdx);
      }

      if (waitingData) {
        ok[i] = waitDone() == Status::Ok;
      }

      activeStagingIdx = otherStagingIdx;
    }

    return ok;
  }

  bool put(Key key, std::span<const std::byte> value) {
    if (value.size_bytes() < blockBytes_)
      throw std::invalid_argument("Span must cover at least block size");
    // std::cerr << "put(" << key << ")" << std::endl;
    startOperation(key, Operations::Put);
    Status first = waitWhile(Status::Busy);
    if (first == Status::Full) {
      std::cerr << "put " << key << ": full" << std::endl;
      return false;
    }

#if KV_PROFILE
    auto t0 = std::chrono::steady_clock::now();
#endif

    std::memcpy(staging_[0], value.data(), blockBytes_);

#if KV_PROFILE
    auto t1 = std::chrono::steady_clock::now();
    stats_.putCopyNs_ += nsSince(t0);
#endif

    coyote::localSg sg = {.addr = staging_[0], .len = blockBytes_};
    thread_.invoke(coyote::CoyoteOper::LOCAL_READ, sg);
    Status last = waitWhile(Status::DataTransfer);

#if KV_PROFILE
    stats_.putDmaNs_ += nsSince(t1);
    stats_.putCount_++;
#endif

    if (last != Status::Ok) {
      std::cerr << "put " << key << ": first " << static_cast<uint32_t>(first)
                << ", last " << static_cast<uint32_t>(last) << std::endl;
    }
    return last == Status::Ok;
  }

  struct GetRequest {
    Key key;
    std::span<std::byte> buffer;
  };

  std::vector<bool> get_many(const std::vector<GetRequest> &requests) {
    for (const auto &req : requests)
      if (req.buffer.size_bytes() < blockBytes_)
        throw std::invalid_argument("Span must cover at least block size");

    std::vector<bool> ok(requests.size(), false);
    if (requests.empty())
      return ok;

    thread_.clearCompleted();

    const auto doGet = [&](size_t requestIdx, size_t stagingIdx) -> bool {
      startOperation(requests[requestIdx].key, Operations::Get);
      if (waitWhile(Status::Busy) == Status::Miss)
        return false; // miss
      coyote::localSg sg{.addr = staging_[stagingIdx], .len = blockBytes_};
      thread_.invoke(coyote::CoyoteOper::LOCAL_WRITE, sg);
      return true;
    };

    const auto copy = [&](size_t requestIdx, size_t stagingIdx) {
      chunked_memcpy(requests[requestIdx].buffer.data(), staging_[stagingIdx],
                     blockBytes_);
    };

    size_t activeStagingIdx = 0;
    uint32_t completed = 0;

    ok[0] = doGet(0, activeStagingIdx);
    for (size_t i = 0; i < requests.size(); ++i) {
      size_t otherStagingIdx = (activeStagingIdx + 1) % kStagingBuffers;

      if (ok[i]) {
        ++completed; // one host LOCAL_WRITE per hit
        while (thread_.checkCompleted(coyote::CoyoteOper::LOCAL_WRITE) <
               completed) {
        }
        ok[i] = waitWhile(Status::DataTransfer) == Status::Ok;
      }

      if (i + 1 < requests.size())
        ok[i + 1] = doGet(i + 1, otherStagingIdx);

      if (ok[i])
        copy(i, activeStagingIdx); // overlaps with the DMA of block i + 1

      activeStagingIdx = otherStagingIdx;
    }

    return ok;
  }

  bool get(Key key, std::span<std::byte> out) {
    if (out.size_bytes() < blockBytes_)
      throw std::invalid_argument("Span must cover at least block size");
    // std::cerr << "get(" << key << ")" << std::endl;
    thread_.clearCompleted();
    startOperation(key, Operations::Get);
    if (waitWhile(Status::Busy) == Status::Miss)
      return false;

#if KV_PROFILE
    auto t0 = std::chrono::steady_clock::now();
#endif

    coyote::localSg sg = {.addr = staging_[0], .len = blockBytes_};
    thread_.invoke(coyote::CoyoteOper::LOCAL_WRITE, sg);
    while (thread_.checkCompleted(coyote::CoyoteOper::LOCAL_WRITE) != 1) {
    }

#if KV_PROFILE
    stats_.getDmaNs_ += nsSince(t0);
    auto t1 = std::chrono::steady_clock::now();
#endif

    chunked_memcpy(out.data(), staging_[0], blockBytes_);

#if KV_PROFILE
    stats_.getCopyNs_ += nsSince(t1);
    stats_.getCount_++;
#endif

    return waitWhile(Status::DataTransfer) == Status::Ok;
  }

  bool clear() {
    std::cerr << "clear()" << std::endl;
    SET_CSR(thread_, Registers::Control, Operations::Clear);
    return waitWhile(Status::Busy) == Status::Ok;
  }
};
