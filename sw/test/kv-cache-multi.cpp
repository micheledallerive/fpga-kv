#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "buffers.hpp"
#include "kv_cache.hpp"

using namespace kvcache;

namespace {

// Small enough to run without the large HBM allocation used by kv-cache.cpp.
constexpr int32_t kVfid = 0;
constexpr uint32_t kBlockBytes = 8 * 1024;
constexpr size_t kCacheBytes = 64 * 1024 * 1024;
// More than 32 requests forces credit refill and completion ring wrap.
constexpr size_t kBatchSize = 40;
constexpr Key kSharedKey = 900'000;

Key batchKey(size_t writer, size_t index) {
  return 1'000'000 + writer * 1'000 + index;
}

std::byte expectedByte(size_t writer, size_t index, size_t offset) {
  return std::byte(
      (writer * 64 + index + 1 + offset * 17 + (offset >> 8) * 13) & 0xFF);
}

struct Buffers {
  // Registered buffers must be destroyed before their backing memory.
  std::vector<HostBuffer> memory;
  std::vector<KvBuffer> registered;

  explicit Buffers(KvCache &cache) {
    memory.reserve(kBatchSize);
    registered.reserve(kBatchSize);
    for (size_t i = 0; i < kBatchSize; ++i) {
      memory.emplace_back(kBlockBytes);
      registered.push_back(
          cache.registerBuffer(memory.back().data(), kBlockBytes));
    }
  }

  void fill(size_t slot, size_t writer, size_t index) {
    for (size_t offset = 0; offset < kBlockBytes; ++offset)
      memory[slot].data()[offset] = expectedByte(writer, index, offset);
  }

  void check(size_t slot, size_t writer, size_t index) const {
    for (size_t offset = 0; offset < kBlockBytes; ++offset) {
      if (memory[slot].data()[offset] != expectedByte(writer, index, offset))
        throw std::runtime_error("value mismatch at byte " +
                                 std::to_string(offset) + " for writer " +
                                 std::to_string(writer) + ", value " +
                                 std::to_string(index));
    }
  }
};

template <typename Fn>
std::array<std::string, kNumSQs> runConcurrently(Fn &&fn) {
  std::array<std::string, kNumSQs> errors;
  std::atomic<bool> start{false};
  {
    std::vector<std::jthread> workers;
    workers.reserve(kNumSQs);
    try {
      for (size_t q = 0; q < kNumSQs; ++q) {
        workers.emplace_back([&, q] {
          while (!start.load(std::memory_order_acquire))
            std::this_thread::yield();
          try {
            fn(q);
          } catch (const std::exception &e) {
            errors[q] = e.what();
          } catch (...) {
            errors[q] = "unknown exception";
          }
        });
      }
    } catch (...) {
      start.store(true, std::memory_order_release);
      throw;
    }
    start.store(true, std::memory_order_release);
  } // Join before reading errors or starting the next phase.
  return errors;
}

void require(bool condition, const std::string &message) {
  if (!condition)
    throw std::runtime_error(message);
}

} // namespace

TEST(KvCacheMulti, SharedStateConcurrentQueuesAndReuse) {
  std::array<std::unique_ptr<KvCache>, kNumSQs> caches;
  std::array<std::unique_ptr<Buffers>, kNumSQs> buffers;

  caches[0] = KvCache::owned(kVfid, kCacheBytes, kBlockBytes);
  for (size_t q = 1; q < kNumSQs; ++q)
    caches[q] = KvCache::attach(kVfid);
  for (size_t q = 0; q < kNumSQs; ++q)
    buffers[q] = std::make_unique<Buffers>(*caches[q]);

  try {
    auto fifth = KvCache::attach(kVfid);
    FAIL() << "a fifth instance claimed one of four queues";
  } catch (const std::runtime_error &e) {
    EXPECT_STREQ(e.what(), "Could not claim submission queue");
  }

  buffers[0]->fill(0, 0, 50);
  ASSERT_TRUE(caches[0]->put(kSharedKey, buffers[0]->registered[0]));
  ASSERT_TRUE(caches[1]->get(kSharedKey, buffers[1]->registered[0]));
  EXPECT_NO_THROW(buffers[1]->check(0, 0, 50));

  buffers[2]->fill(0, 2, 50);
  ASSERT_TRUE(caches[2]->put(kSharedKey, buffers[2]->registered[0]));
  ASSERT_TRUE(caches[3]->get(kSharedKey, buffers[3]->registered[0]));
  EXPECT_NO_THROW(buffers[3]->check(0, 2, 50));
  ASSERT_TRUE(caches[3]->remove(kSharedKey));
  for (const auto &cache : caches)
    EXPECT_FALSE(cache->exists(kSharedKey));

  auto putErrors = runConcurrently([&](size_t writer) {
    std::vector<KvCache::PutRequest> requests;
    requests.reserve(kBatchSize);
    for (size_t i = 0; i < kBatchSize; ++i) {
      buffers[writer]->fill(i, writer, i);
      requests.push_back(
          {batchKey(writer, i), &buffers[writer]->registered[i]});
    }
    const auto results = caches[writer]->put_many(requests);
    require(results.size() == kBatchSize, "PUT result count mismatch");
    for (size_t i = 0; i < kBatchSize; ++i)
      require(results[i],
              "PUT failed for key " + std::to_string(batchKey(writer, i)));
  });
  for (size_t q = 0; q < kNumSQs; ++q)
    ASSERT_TRUE(putErrors[q].empty()) << "queue " << q << ": " << putErrors[q];

  auto getErrors = runConcurrently([&](size_t reader) {
    const size_t writer = (reader + 1) % kNumSQs;
    std::vector<KvCache::GetRequest> requests;
    requests.reserve(kBatchSize);
    for (size_t i = 0; i < kBatchSize; ++i) {
      std::fill_n(buffers[reader]->memory[i].data(), kBlockBytes,
                  std::byte{0xA5});
      requests.push_back(
          {batchKey(writer, i), &buffers[reader]->registered[i], false});
    }
    const auto results = caches[reader]->get_many(requests);
    require(results.size() == kBatchSize, "GET result count mismatch");
    for (size_t i = 0; i < kBatchSize; ++i) {
      require(results[i],
              "GET missed key " + std::to_string(batchKey(writer, i)));
      buffers[reader]->check(i, writer, i);
    }
  });
  for (size_t q = 0; q < kNumSQs; ++q)
    ASSERT_TRUE(getErrors[q].empty()) << "queue " << q << ": " << getErrors[q];

  buffers[2].reset();
  caches[2].reset();
  caches[2] = KvCache::attach(kVfid);
  buffers[2] = std::make_unique<Buffers>(*caches[2]);
  std::vector<KvCache::GetRequest> reusedQueueGets;
  for (size_t i = 0; i < kBatchSize; ++i)
    reusedQueueGets.push_back(
        {batchKey(1, i), &buffers[2]->registered[i], false});
  ASSERT_EQ(caches[2]->get_many(reusedQueueGets),
            std::vector<bool>(kBatchSize, true));
  for (size_t i = 0; i < kBatchSize; ++i)
    EXPECT_NO_THROW(buffers[2]->check(i, 1, i));

  ASSERT_TRUE(caches[0]->clear()); // all queues are idle
  for (const auto &cache : caches)
    EXPECT_FALSE(cache->exists(batchKey(1, 0)));
}
