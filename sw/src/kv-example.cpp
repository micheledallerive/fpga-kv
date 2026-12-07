#include "buffers.hpp"
#include "kv_cache.hpp"
#include <cstdint>
#include <cstring>
#include <iostream>
#include <optional>
#include <stdexcept>

using namespace kvcache;

static constexpr size_t kBlockSize = 36 * 1024 * 1024;
static constexpr size_t kCacheSize = 16ULL * 1024 * 1024 * 1024;

// The only backend-specific part: which buffer to use and how to touch it.
#if EN_ROCM
using TestBuffer = GpuBuffer;
static TestBuffer makeBuffer() { return GpuBuffer{kBlockSize}; }
static void check(hipError_t err) {
  if (err != hipSuccess)
    throw std::runtime_error(hipGetErrorString(err));
}
static void zero(void *dst, size_t n) { check(hipMemset(dst, 0, n)); }
static void copy(void *dst, const void *src, size_t n) {
  check(hipMemcpy(dst, src, n, hipMemcpyDefault)); // direction inferred
}
#else
using TestBuffer = HostBuffer;
static TestBuffer makeBuffer() { return HostBuffer{kBlockSize, true}; }
static void zero(void *dst, size_t n) { std::memset(dst, 0, n); }
static void copy(void *dst, const void *src, size_t n) {
  std::memcpy(dst, src, n);
}
#endif

struct Markers {
  uint32_t head, tail;
};

struct TestCache {
  // Initialized top to bottom: buffers must exist before they're registered.
  std::unique_ptr<KvCache> cache = KvCache::owned(0, kCacheSize, kBlockSize);
  TestBuffer in = makeBuffer(), out = makeBuffer();
  KvBuffer inKv = cache->registerBuffer(in.data(), in.size());
  KvBuffer outKv = cache->registerBuffer(out.data(), out.size());

  bool insert(Key key, uint32_t head, uint32_t tail) {
    zero(in.data(), kBlockSize);
    copy(in.data(), &head, sizeof(head));
    copy(in.data() + kBlockSize - sizeof(tail), &tail, sizeof(tail));
    return cache->put(key, inKv);
  }

  std::optional<Markers> get(Key key) {
    zero(out.data(), kBlockSize);
    if (!cache->get(key, outKv))
      return std::nullopt;
    Markers m;
    copy(&m.head, out.data(), sizeof(m.head));
    copy(&m.tail, out.data() + kBlockSize - sizeof(m.tail), sizeof(m.tail));
    return m;
  }
};

static void printGet(TestCache &kv, Key key) {
  std::cout << "get(" << key << ")=";
  if (auto m = kv.get(key))
    std::cout << "true head=" << m->head << " tail=" << m->tail << std::endl;
  else
    std::cout << "false" << std::endl;
}

int main() {
  TestCache kv;
  auto &cache = *kv.cache;
  std::cout << std::boolalpha;

  std::cout << "exists(67)=" << cache.exists(67) << std::endl;
  std::cout << "insert(67, ...)=" << kv.insert(67, 1234, 4321) << std::endl;
  std::cout << "exists(67)=" << cache.exists(67) << std::endl;
  for (int i = 0; i < 5; ++i)
    printGet(kv, 67);
  std::cout << "insert(67, ...)=" << kv.insert(67, 9876, 44445) << std::endl;
  printGet(kv, 67);
  std::cout << "remove(67)=" << cache.remove(67) << std::endl;
  std::cout << "exists(67)=" << cache.exists(67) << std::endl;

  std::cout << std::endl;

  for (int i = 0; i < 128; ++i)
    std::cout << "insert(" << i << ", ...)=" << kv.insert(i, i, i) << std::endl;
  std::cout << "insert(676767, ...)=" << kv.insert(676767, 6, 7) << std::endl;
  std::cout << "remove(1)=" << cache.remove(1) << std::endl;
  std::cout << "insert(676767, ...)=" << kv.insert(676767, 6, 7) << std::endl;
  printGet(kv, 1);
  cache.remove(676767);
}
