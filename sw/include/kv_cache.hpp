#pragma once

#include <boost/preprocessor/tuple/rem.hpp>
#include <coyote/cThread.hpp>
#include <cstring>
#include <span>
#include <stdexcept>
#include <unistd.h>

using Key = uint64_t;
static inline constexpr size_t kValueBytes = 1'024;
static inline constexpr size_t kMaxEntries = 1'024 * 128;

#define SET_CSR(thread, reg, value)                                            \
  do {                                                                         \
    thread.setCSR(static_cast<uint64_t>(value), static_cast<uint32_t>(reg));   \
  } while (0)

#define GET_CSR(thread, reg) thread.getCSR(static_cast<uint32_t>(reg))

class KvCache {
private:
  static inline constexpr size_t kEntryBytes = kValueBytes;

  enum class Registers : uint32_t {
    Control = 0,
    Key,
    Status,
    HBMAddr,
    HBMLen,
    Ctid
  };
  enum class Operations : uint32_t { Put = 1, Get, Exists, Remove, Clear };
  enum class Status : uint32_t { Busy = 0, Ok, Full, DataTransfer, Miss };

  mutable coyote::cThread thread_;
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

  std::pair<void *, size_t> initHBM(size_t maxEntries) const {
    size_t allocBytes = maxEntries * kEntryBytes;

    void *hMem = thread_.getMem({coyote::CoyoteAllocType::HPF, allocBytes});
    if (!hMem) {
      std::cerr << "Could not allocate memory; exiting..." << std::endl;
      return {NULL, 0};
    }

    memset(hMem, 0, allocBytes);
    coyote::syncSg hmem_sg = {.addr = (void *)((uintptr_t)hMem),
                              .len = allocBytes};
    thread_.invoke(coyote::CoyoteOper::LOCAL_OFFLOAD, hmem_sg);
    return {hMem, allocBytes};
  }

public:
  explicit KvCache(int32_t vfid)
      : thread_{vfid, getpid()},
        staging_{thread_.getMem({coyote::CoyoteAllocType::REG, kValueBytes})},
        hmem_{nullptr} {
    const auto [addr, len] = initHBM(kMaxEntries);
    if (addr == nullptr) {
      throw std::runtime_error("Could not allocate HBM");
    }
    hmem_ = addr;
    SET_CSR(thread_, Registers::HBMAddr, reinterpret_cast<uintptr_t>(addr));
    SET_CSR(thread_, Registers::HBMLen, len);
    SET_CSR(thread_, Registers::Ctid, thread_.getCtid());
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

  bool put(Key key, std::span<const std::byte, kValueBytes> value) {
    // std::cerr << "put(" << key << ")" << std::endl;
    startOperation(key, Operations::Put);
    Status first = waitWhile(Status::Busy);
    if (first == Status::Full) {
      std::cerr << "put " << key << ": full" << std::endl;
      return false;
    }

    std::memcpy(staging_, value.data(), kValueBytes);
    coyote::localSg sg = {.addr = staging_, .len = kValueBytes};
    thread_.invoke(coyote::CoyoteOper::LOCAL_READ, sg);
    Status last = waitWhile(Status::DataTransfer);
    if (last != Status::Ok) {
      std::cerr << "put " << key << ": first " << static_cast<uint32_t>(first)
                << ", last " << static_cast<uint32_t>(last) << std::endl;
    }
    return last == Status::Ok;
  }

  bool get(Key key, std::span<std::byte, kValueBytes> out) {
    // std::cerr << "get(" << key << ")" << std::endl;
    thread_.clearCompleted();
    startOperation(key, Operations::Get);
    if (waitWhile(Status::Busy) == Status::Miss)
      return false;
    coyote::localSg sg = {.addr = staging_, .len = kValueBytes};
    thread_.invoke(coyote::CoyoteOper::LOCAL_WRITE, sg);
    while (thread_.checkCompleted(coyote::CoyoteOper::LOCAL_WRITE) != 1) {
    }
    std::memcpy(out.data(), staging_, kValueBytes);
    return waitWhile(Status::DataTransfer) == Status::Ok;
  }

  bool clear() {
    std::cerr << "clear()" << std::endl;
    SET_CSR(thread_, Registers::Control, Operations::Clear);
    return waitWhile(Status::Busy) == Status::Ok;
  }
};
