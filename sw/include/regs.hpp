#pragma once

#include "kv_defs.hpp"
#include <coyote/cThread.hpp>

namespace kvcache::detail {

class Register {
private:
  uint32_t value_;

public:
  explicit constexpr Register(GlobalRegister reg)
      : value_{static_cast<uint32_t>(reg)} {}
  explicit constexpr Register(int qid, QueueRegister reg)
      : value_{kQueueRegisterCompute(qid, static_cast<uint32_t>(reg))} {}
  constexpr uint32_t value() const noexcept { return value_; }
};

inline uint64_t getCsr(const coyote::cThread &thread, detail::Register reg) {
  return thread.getCSR(reg.value());
}
template <typename T>
  requires std::integral<T> || std::is_enum_v<T>
inline void setCsr(coyote::cThread &thread, detail::Register reg, T val) {
  thread.setCSR(static_cast<uint64_t>(val), reg.value());
}

} // namespace kvcache::detail
