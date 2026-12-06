#pragma once

#include "coyote/cDefs.hpp"

namespace kvcache {

///////////////////////////////////////
// Hardware definitions (MUST MATCH) //
///////////////////////////////////////

inline constexpr size_t kCardChannels = 2;
inline constexpr size_t kAssoc = 32;
inline constexpr size_t kMaxCacheEntries = 1024 * 64;
inline constexpr size_t kMaxBlockBytesBits = 28;

//////////////////////////
// Software definitions //
//////////////////////////

// 250k / 250MHz = 1ms, lease lasts 32 pin ticks = 32 ms
inline constexpr size_t kPinGranularity = 250'000;

namespace detail {

enum class Registers : uint32_t {
  Control = 0,
  Key,
  Status,
  HBMAddr,
  Ctid,
  BlockBytes,
  NumSets,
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
} // namespace detail

} // namespace kvcache
