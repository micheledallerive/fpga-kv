#pragma once

#include "coyote/cDefs.hpp"
#include <bit>
#include <cassert>
#include <cstddef>

namespace kvcache {

///////////////////////////////////////
// Hardware definitions (MUST MATCH) //
///////////////////////////////////////

inline constexpr size_t kCardChannels = 2;
inline constexpr size_t kAssoc = 32;
inline constexpr size_t kMaxCacheEntries = 1024 * 64;
inline constexpr size_t kMaxBlockBytesBits = 28;
inline constexpr size_t kNumSQs = 4;
inline constexpr size_t kSQPhaseBits = 8;
inline constexpr auto kQueueRegisterCompute = [](int qid,
                                                 int regValue) -> uint32_t {
  // Must match computation in HW
  assert(qid < kNumSQs);
  assert(regValue < 8);
  return (qid + 1) * 8 + regValue;
};

//////////////////////////
// Software definitions //
//////////////////////////

// Default for KvCache::owned. A lease lasts 32 pin ticks: 5 s / 32 = 156.25 ms
// per tick = 39'062'500 cycles at 250 MHz
inline constexpr size_t kPinGranularity = 39'062'500;
inline constexpr size_t kCQSizeLog2 = 5; // 2**5 = 32
static constexpr size_t kMapChunk = coyote::MAX_TRANSFER_SIZE;

using Key = uint64_t;

namespace detail {

enum class GlobalRegister : uint8_t {
  HBMAddr = 0,
  Ctid,
  BlockBytes,
  NumSets,
  PinGranularity,
  AdminCommand,
  AdminStatus,
};
enum class QueueRegister : uint8_t {
  Key = 0,
  Addr,
  Cmd,
  Metadata,
  Ctid,
  CqBase,
  CqSizeLog2
};

struct RequestMetadata {
  uint16_t tag;
  bool pin;

  static RequestMetadata decode(uint64_t value) {
    return RequestMetadata{.tag = static_cast<uint16_t>(value & 0xFFFF),
                           .pin = static_cast<bool>((value >> 16) & 1)};
  }
  uint64_t encode() const {
    return (static_cast<uint64_t>(pin) << 16) | static_cast<uint64_t>(tag);
  }
};

enum class AdminOperation : uint32_t { Clear = 1 };

enum class Command : uint32_t { Put = 1, Get, Exists, Remove };
enum class Status : uint8_t {
  Busy = 0,
  Ok = 1,
  Full = 2,
  DataTransfer = 3,
  Miss = 4
};

using SubmissionTag = uint16_t;
struct [[gnu::packed]] KvCompletion {
  uint32_t reserved;
  Status status;
  uint8_t phase;
  SubmissionTag tag;
};
static_assert(sizeof(KvCompletion) == 8 &&
              offsetof(KvCompletion, reserved) == 0 &&
              offsetof(KvCompletion, status) == 4 &&
              offsetof(KvCompletion, phase) == 5 &&
              offsetof(KvCompletion, tag) == 6);

} // namespace detail

} // namespace kvcache
