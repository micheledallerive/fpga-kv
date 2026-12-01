#pragma once

#include "coyote/cDefs.hpp"
#include "coyote/cOps.hpp"
#include "kv_buffer.hpp"
#include <bit>
#include <boost/preprocessor/tuple/rem.hpp>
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
} // namespace

using Key = uint64_t;
static inline constexpr size_t kCardChannels = 2;
static inline constexpr size_t kAssoc = 32;
static inline constexpr size_t kMaxCacheEntries = 1024 * 64;
static inline constexpr size_t kMaxBlockBytesBits = 28;

static inline constexpr size_t kMapChunk = coyote::MAX_TRANSFER_SIZE;
// 250k / 250MHz = 1ms, lease lasts 32 pin ticks = 32 ms
static inline constexpr size_t kPinGranularity = 250'000;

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
    SetBits,
    PinGranularity,
    ReqMetadata
  };

  struct RequestMetadata {
    uint64_t pin : 1;
    uint64_t reserved : 63;
  };
  static_assert(sizeof(RequestMetadata) == sizeof(uint64_t));

  enum class Operations : uint32_t { Put = 1, Get, Exists, Remove, Clear };
  enum class Status : uint32_t { Busy = 0, Ok, Full, DataTransfer, Miss };

  mutable coyote::cThread thread_;
  uint32_t blockBytes_;
  size_t cacheBytes_;
  void *hmem_;
  std::shared_ptr<detail::KvBufferRegistry> registry_;

  void startOperation(Key key, Operations op,
                      RequestMetadata metadata = {}) const {
    SET_CSR(thread_, Registers::Key, key);
    SET_CSR(thread_, Registers::ReqMetadata, std::bit_cast<uint64_t>(metadata));
    SET_CSR(thread_, Registers::Control, op);
  }

  Status getStatus() const {
    return static_cast<Status>(GET_CSR(thread_, Registers::Status));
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
        cacheBytes_{cacheBytes}, hmem_{nullptr},
        registry_{std::make_shared<detail::KvBufferRegistry>(&thread_)} {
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

    SET_CSR(thread_, Registers::BlockBytes, blockBytes);
    SET_CSR(thread_, Registers::SetBits, setBits);

    SET_CSR(thread_, Registers::PinGranularity, kPinGranularity);

    clear();
  }
  ~KvCache() {
    registry_->close();

    for (size_t off = 0; off < cacheBytes_; off += kMapChunk)
      thread_.userUnmap(static_cast<char *>(hmem_) + off);
    munmap(hmem_, cacheBytes_);
  }

  KvCache(const KvCache &) = delete;
  KvCache &operator=(const KvCache &) = delete;

  KvBuffer registerBuffer(void *ptr, size_t size) {
    if (size == 0)
      throw std::invalid_argument("Cannot register a 0-size buffer");
    return KvBuffer{registry_, ptr, size};
  }

  bool exists(Key key, bool pin = false) const {
    // std::cerr << "exists(" << key << ")" << std::endl;
    startOperation(key, Operations::Exists, RequestMetadata{.pin = pin});
    return waitWhile(Status::Busy) == Status::Ok;
  }

  bool remove(Key key) {
    // std::cerr << "remove(" << key << ")" << std::endl;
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
    thread_.invoke(coyote::CoyoteOper::LOCAL_READ, sg);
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
    thread_.clearCompleted();
    startOperation(key, Operations::Get);
    if (waitWhile(Status::Busy) == Status::Miss)
      return false;

    coyote::localSg sg = {.addr = buffer.asSpan().data(), .len = blockBytes_};
    thread_.invoke(coyote::CoyoteOper::LOCAL_WRITE, sg);
    while (thread_.checkCompleted(coyote::CoyoteOper::LOCAL_WRITE) != 1) {
    }

    return waitWhile(Status::DataTransfer) == Status::Ok;
  }

  bool clear() {
    std::cerr << "clear()" << std::endl;
    SET_CSR(thread_, Registers::Control, Operations::Clear);
    return waitWhile(Status::Busy) == Status::Ok;
  }
};
