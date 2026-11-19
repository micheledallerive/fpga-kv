#pragma once

#include <boost/preprocessor/tuple/rem.hpp>
#include <coyote/cThread.hpp>
#include <cstring>
#include <span>
#include <stdexcept>
#include <unistd.h>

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
    void *hMem = thread_.getMem({coyote::CoyoteAllocType::HPF, allocBytes});
    if (!hMem) {
      std::cerr << "Could not allocate memory; exiting..." << std::endl;
      return NULL;
    }

    memset(hMem, 0, allocBytes);
    for (size_t off = 0; off < allocBytes; off += coyote::MAX_TRANSFER_SIZE) {
      coyote::syncSg sg = {
          .addr = static_cast<char *>(hMem) + off,
          .len = std::min<size_t>(coyote::MAX_TRANSFER_SIZE, allocBytes - off)};
      thread_.invoke(coyote::CoyoteOper::LOCAL_OFFLOAD, sg);
    }
    return hMem;
  }

public:
  explicit KvCache(int32_t vfid, size_t cacheBytes, uint32_t blockBytes)
      : thread_{vfid, getpid()}, blockBytes_{blockBytes}, staging_{nullptr},
        hmem_{nullptr} {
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

    staging_ = thread_.getMem({coyote::CoyoteAllocType::REG, blockBytes});
    if (staging_ == nullptr) {
      throw std::runtime_error("Could not allocate staging memory");
    }
    SET_CSR(thread_, Registers::BlockBytes, blockBytes);

    SET_CSR(thread_, Registers::SetBits, setBits);

    clear();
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

    std::memcpy(staging_, value.data(), blockBytes_);
    coyote::localSg sg = {.addr = staging_, .len = blockBytes_};
    thread_.invoke(coyote::CoyoteOper::LOCAL_READ, sg);
    Status last = waitWhile(Status::DataTransfer);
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
    coyote::localSg sg = {.addr = staging_, .len = blockBytes_};
    thread_.invoke(coyote::CoyoteOper::LOCAL_WRITE, sg);
    while (thread_.checkCompleted(coyote::CoyoteOper::LOCAL_WRITE) != 1) {
    }
    std::memcpy(out.data(), staging_, blockBytes_);
    return waitWhile(Status::DataTransfer) == Status::Ok;
  }

  bool clear() {
    std::cerr << "clear()" << std::endl;
    SET_CSR(thread_, Registers::Control, Operations::Clear);
    return waitWhile(Status::Busy) == Status::Ok;
  }
};
