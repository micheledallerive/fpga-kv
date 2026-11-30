#include "kv_cache.hpp"
#include <coyote/cThread.hpp>
#include <cstring>
#include <iostream>
#include <span>
#include <unistd.h>

static constexpr size_t kBlockSize = 36 * 1024 * 1024;

struct Value {
  uint32_t head;
  std::byte pad[kBlockSize - sizeof(uint32_t) - sizeof(uint32_t)];
  uint32_t tail;
};
static_assert(sizeof(Value) == kBlockSize);

int main(int argc, char **argv) {
  KvCache cache{0, 1024 * 1024 * 1024 * 16ULL, kBlockSize};

  const auto insert = [&](Key key, uint32_t head, uint32_t tail) -> bool {
    auto *value = new Value{.head = head, .tail = tail};
    return cache.put(key, std::as_bytes(std::span<const Value, 1>{value, 1}));
  };

  const auto get = [&](Key key) -> std::pair<bool, Value *> {
    auto *value = new Value{};
    bool result =
        cache.get(key, std::as_writable_bytes(std::span<Value, 1>{value, 1}));
    return {result, value};
  };

  std::cout << std::boolalpha << "exists(67)=" << cache.exists(67) << std::endl;
  std::cout << std::boolalpha << "insert(67, ...)=" << insert(67, 1234, 4321)
            << std::endl;
  std::cout << std::boolalpha << "exists(67)=" << cache.exists(67) << std::endl;
  for (int i = 0; i < 5; ++i) {
    const auto [ok, value] = get(67);
    std::cout << std::boolalpha << "get(67)=" << ok << " head=" << value->head
              << " tail=" << value->tail << std::endl;
    delete value;
  }
  std::cout << std::boolalpha << "insert(67, ...)=" << insert(67, 9876, 44445)
            << std::endl;
  {
    const auto [ok, value] = get(67);
    std::cout << std::boolalpha << "get(67)=" << ok << " head=" << value->head
              << " tail=" << value->tail << std::endl;
    delete value;
  }
  std::cout << std::boolalpha << "remove(67)=" << cache.remove(67) << std::endl;
  std::cout << std::boolalpha << "exists(67)=" << cache.exists(67) << std::endl;

  std::cout << std::endl;

  for (int i = 0; i < 128; ++i) {
    std::cout << std::boolalpha << "insert(" << i
              << ", ...)=" << insert(i, i, i) << std::endl;
  }
  std::cout << std::boolalpha << "insert(676767, ...)=" << insert(676767, 6, 7)
            << std::endl;
  std::cout << std::boolalpha << "remove(1)=" << cache.remove(1) << std::endl;
  std::cout << std::boolalpha << "insert(676767, ...)=" << insert(676767, 6, 7)
            << std::endl;
  {
    const auto [ok, value] = get(1);
    std::cout << std::boolalpha << "get(1)=" << ok << std::endl;
    delete value;
  }
  cache.remove(676767);

  return 0;
}
