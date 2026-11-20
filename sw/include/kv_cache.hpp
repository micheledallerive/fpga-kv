#pragma once

#include "coyote/cDefs.hpp"
#include <boost/preprocessor/tuple/rem.hpp>
#include <chrono>
#include <coyote/cThread.hpp>
#include <cstring>
#include <linux/mman.h>
#include <span>
#include <stdexcept>
#include <sys/mman.h>
#include <unistd.h>

#ifndef KV_PROFILE
#define KV_PROFILE 0
#endif

namespace {
constexpr unsigned flog2(unsigned long long n) {
  if (n == 0)
    throw "flog2(0) is undefined";
  return std::bit_width(n) - 1;
}
} // namespace

using Key = uint64_t;
static inline constexpr size_t kAssoc = 32;
static inline constexpr size_t kMaxCacheEntries = 1024 * 64;
static inline constexpr size_t kMaxBlockBytesBits = 28;

static inline constexpr size_t kMapChunk = coyote::MAX_TRANSFER_SIZE;

#define SET_CSR(thread, reg, value)                                            \
  do {                                                                         \
    thread.setCSR(static_cast<uint64_t>(value), static_cast<uint32_t>(reg));   \
  } while (0)

#define GET_CSR(thread, reg) thread.getCSR(static_cast<uint32_t>(reg))

class KvCache {
private:
  static inline constexpr size_t kMaxSets = kMaxCacheEntries / kAssoc;
  static_assert(kMaxSets > 0);
  static inline constexpr size_t kMaxSetsBits = flog2(kMaxSets);

#if KV_PROFILE
  struct Stats {
    uint64_t putCopyNs_ = 0, putDmaNs_ = 0, putCount_ = 0;
    uint64_t getDmaNs_ = 0, getCopyNs_ = 0, getCount_ = 0;
  };
  static uint64_t nsSince(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now() - t)
        .count();
  }

  Stats stats_{};
#endif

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
  void *staging_;
  void *hmem_;

  void startOperation(Key key, Operations op) const {
    SET_CSR(thread_, Registers::Key, key);
    SET_CSR(thread_, Registers::Control, op);
  }

  Status waitWhile(Status pending) const {
    Status s;
    while ((s = static_cast<Status>(GET_CSR(thread_, Registers::Status))) ==
           pending) {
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
        cacheBytes_{cacheBytes}, staging_{nullptr}, hmem_{nullptr} {
    if (blockBytes == 0 || blockBytes % 64 != 0 ||
        blockBytes >= (1ULL << kMaxBlockBytesBits)) {
      throw std::invalid_argument(
          "Block bytes must be > 0, a multiple of 64 and fit in " +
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

    staging_ = thread_.getMem({coyote::CoyoteAllocType::HPF, blockBytes});
    if (staging_ == nullptr) {
      throw std::runtime_error("Could not allocate staging memory");
    }
    SET_CSR(thread_, Registers::BlockBytes, blockBytes);

    SET_CSR(thread_, Registers::SetBits, setBits);

    clear();
  }
  ~KvCache() {
#if KV_PROFILE
    if (stats_.putCount_ > 0)
      std::cerr << "put " << blockBytes_ << " B: copy "
                << stats_.putCopyNs_ / stats_.putCount_ / 1e3 << " us, dma "
                << stats_.putDmaNs_ / stats_.putCount_ / 1e3 << " us ("
                << stats_.putCount_ << " ops)\n";
    if (stats_.getCount_ > 0)
      std::cerr << "get " << blockBytes_ << " B: dma "
                << stats_.getDmaNs_ / stats_.getCount_ / 1e3 << " us, copy "
                << stats_.getCopyNs_ / stats_.getCount_ / 1e3 << " us ("
                << stats_.getCount_ << " ops)\n";
#endif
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

    std::memcpy(staging_, value.data(), blockBytes_);

#if KV_PROFILE
    auto t1 = std::chrono::steady_clock::now();
    stats_.putCopyNs_ += nsSince(t0);
#endif

    coyote::localSg sg = {.addr = staging_, .len = blockBytes_};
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

    coyote::localSg sg = {.addr = staging_, .len = blockBytes_};
    thread_.invoke(coyote::CoyoteOper::LOCAL_WRITE, sg);
    while (thread_.checkCompleted(coyote::CoyoteOper::LOCAL_WRITE) != 1) {
    }

#if KV_PROFILE
    stats_.getDmaNs_ += nsSince(t0);
    auto t1 = std::chrono::steady_clock::now();
#endif

    std::memcpy(out.data(), staging_, blockBytes_);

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
