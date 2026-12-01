#include "host_buffer.hpp"
#include "kv_cache.hpp"
#include <coyote/cThread.hpp>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <span>
#include <unistd.h>

static constexpr size_t kBlockSize = 36 * 1024 * 1024;

// A value is a whole block; only its first and last 4 bytes are checked
static void writeValue(const HostBuffer &buf, uint32_t head, uint32_t tail) {
  std::memset(buf.data(), 0, kBlockSize);
  std::memcpy(buf.data(), &head, sizeof(head));
  std::memcpy(buf.data() + kBlockSize - sizeof(tail), &tail, sizeof(tail));
}

static std::pair<uint32_t, uint32_t> readValue(const HostBuffer &buf) {
  uint32_t head, tail;
  std::memcpy(&head, buf.data(), sizeof(head));
  std::memcpy(&tail, buf.data() + kBlockSize - sizeof(tail), sizeof(tail));
  return {head, tail};
}

int main(int argc, char **argv) {
  KvCache cache{0, 1024 * 1024 * 1024 * 16ULL, kBlockSize};

  // Hugepage host buffers, registered once and reused for every operation
  HostBuffer in{kBlockSize, true}, out{kBlockSize, true};
  KvBuffer inKv = cache.registerBuffer(in.data(), in.size());
  KvBuffer outKv = cache.registerBuffer(out.data(), out.size());

  const auto insert = [&](Key key, uint32_t head, uint32_t tail) -> bool {
    writeValue(in, head, tail);
    return cache.put(key, inKv);
  };

  const auto get = [&](Key key) -> std::pair<bool, std::pair<uint32_t, uint32_t>> {
    std::memset(out.data(), 0, kBlockSize);
    bool result = cache.get(key, outKv);
    return {result, readValue(out)};
  };

  std::cout << std::boolalpha << "exists(67)=" << cache.exists(67) << std::endl;
  std::cout << std::boolalpha << "insert(67, ...)=" << insert(67, 1234, 4321)
            << std::endl;
  std::cout << std::boolalpha << "exists(67)=" << cache.exists(67) << std::endl;
  for (int i = 0; i < 5; ++i) {
    const auto [ok, value] = get(67);
    std::cout << std::boolalpha << "get(67)=" << ok << " head=" << value.first
              << " tail=" << value.second << std::endl;
  }
  std::cout << std::boolalpha << "insert(67, ...)=" << insert(67, 9876, 44445)
            << std::endl;
  {
    const auto [ok, value] = get(67);
    std::cout << std::boolalpha << "get(67)=" << ok << " head=" << value.first
              << " tail=" << value.second << std::endl;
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
  }
  cache.remove(676767);

  return 0;
}
