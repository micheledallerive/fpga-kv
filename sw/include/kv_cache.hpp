#pragma once

#include <coyote/cThread.hpp>
#include <cstring>
#include <span>
#include <unistd.h>

using Key = uint64_t;
static inline constexpr size_t kValueBytes = 1'024;

#define SET_CSR(thread, reg, value)                                            \
  do {                                                                         \
    thread.setCSR(static_cast<uint64_t>(value), static_cast<uint32_t>(reg));   \
  } while (0)

#define GET_CSR(thread, reg) thread.getCSR(static_cast<uint32_t>(reg))

class KvCache {
private:
  enum class Registers : uint32_t { Control = 0, Key, Status };
  enum class Operations : uint32_t { Put = 1, Get, Exists, Remove };
  enum class Status : uint32_t { Busy = 0, Ok, Full, DataTransfer, Miss };

  mutable coyote::cThread thread_;
  void *staging_;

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

public:
  explicit KvCache(int32_t vfid)
      : thread_{vfid, getpid()},
        staging_{thread_.getMem({coyote::CoyoteAllocType::REG, kValueBytes})} {}
  KvCache(const KvCache &) = delete;
  KvCache &operator=(const KvCache &) = delete;

  bool exists(Key key) const {
    startOperation(key, Operations::Exists);
    return waitWhile(Status::Busy) == Status::Ok;
  }

  bool remove(Key key) {
    startOperation(key, Operations::Remove);
    return waitWhile(Status::Busy) == Status::Ok;
  }

  bool put(Key key, std::span<const std::byte, kValueBytes> value) {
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
};
