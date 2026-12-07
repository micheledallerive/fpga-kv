#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <random>
#include <thread>
#include <unordered_map>
#include <vector>

#include "buffers.hpp"
#include "kv_cache.hpp"

using namespace kvcache;

// Test configuration: a set count that is not a power of two (30 sets in
// simulation, 62 on hardware), so the model checks kv_hash's set mapping
#if EN_SIM
#define KV_TEST_BLOCK_BYTES (1024 * 8)
#define KV_TEST_ENTRIES (30 * 32)
#else
#define KV_TEST_BLOCK_BYTES (4 * 1024 * 1024)
#define KV_TEST_ENTRIES (62 * 32)
#endif
static constexpr uint32_t kBlockBytes = KV_TEST_BLOCK_BYTES;
static constexpr size_t kCacheBytes = size_t{KV_TEST_ENTRIES} * kBlockBytes;

// Same set count as the KvCache constructor writes to NumSets
static constexpr size_t kSets =
    std::min(kCacheBytes / (kBlockBytes * kAssoc), kMaxCacheEntries / kAssoc);

// Must match kv_hash (MULT, top 32 bits scaled to [0, kSets))
static constexpr uint64_t kMult = 0x9E3779B97F4A7C15ull;
static_assert(kAssoc == 32, "NRU bits are modelled as uint32_t");

// 1 ms pin ticks (32 ms leases): waitTicks(80) sleeps 80 ms, not 12.5 s
static constexpr uint64_t kTestPinGranularity = 250'000;
// kv_pin_counter: one tick every kTestPinGranularity + 1 cycles at 250 MHz
// (4 ns)
static constexpr auto kTick =
    std::chrono::nanoseconds((kTestPinGranularity + 1) * 4);
// kv_defs: a lease lives through tick (pin + KV_CACHE_PIN_DURATION = 32), and
// lease_exp has 6 bits, so it wraps every 64 ticks.
// Expired, before the wrap:
static constexpr unsigned kExpiredTicks = 50;
// In [64, 96]: the wrapped expiry reads as live again unless scrubbed
static constexpr unsigned kWrappedTicks = 80;

using Value = std::vector<std::byte>;

static size_t setOf(Key k) {
  uint64_t h = (k * kMult) >> 32;
  return (h * kSets) >> 32;
}

// First n keys (from 0 upward) whose set is in [0, nSets)
static std::vector<Key> keysInSets(size_t nSets, size_t n) {
  std::vector<Key> keys;
  for (Key k = 0; keys.size() < n; ++k)
    if (setOf(k) < nSets)
      keys.push_back(k);
  return keys;
}

static Value makeValue(Key key, uint32_t version) {
  Value v(kBlockBytes);
  for (size_t j = 0; j < v.size(); ++j)
    v[j] = static_cast<std::byte>((key * 31 + version * 7 + j + (j >> 8) * 13) &
                                  0xFF);
  return v;
}

static KvCache &cache() {
  static std::unique_ptr<KvCache> c =
      KvCache::owned(0, kCacheBytes, kBlockBytes,
                     kTestPinGranularity); // one cThread for the whole process
  return *c;
}

// Registered buffers, reused by every operation: one per request of the
// largest batch (PutManyEvicts: kAssoc + 8), for each direction
static constexpr size_t kPoolSize = 64;

struct BufferPool {
  std::vector<HostBuffer> mem; // declared first: destroyed after the KvBuffers
  std::vector<KvBuffer> kv;

  explicit BufferPool(size_t n) {
    mem.reserve(n);
    kv.reserve(n);
    for (size_t i = 0; i < n; ++i) {
      mem.emplace_back(kBlockBytes);
      kv.push_back(cache().registerBuffer(mem[i].data(), mem[i].size()));
    }
  }

  void write(size_t i, const Value &v) {
    std::memcpy(mem[i].data(), v.data(), v.size());
  }
  Value read(size_t i) const {
    Value v(kBlockBytes);
    std::memcpy(v.data(), mem[i].data(), v.size());
    return v;
  }
};

// Built after cache(), so destroyed before it
static BufferPool &inPool() {
  static BufferPool p{kPoolSize};
  return p;
}
static BufferPool &outPool() {
  static BufferPool p{kPoolSize};
  return p;
}

struct Way {
  bool valid = false;
  Key key = 0;
  bool pinned = false; // live lease; tests clear it with waitTicks
};

class KvCacheTest : public ::testing::Test {
protected:
  // Mirror of kv_index: ways, leases and NRU bits per set; valid keys' values
  std::vector<std::array<Way, kAssoc>> ways =
      std::vector<std::array<Way, kAssoc>>(kSets);
  std::vector<uint32_t> nru = std::vector<uint32_t>(kSets, 0);
  std::unordered_map<Key, Value> values;

  void resetModel() {
    ways.assign(kSets, {});
    nru.assign(kSets, 0);
    values.clear();
  }

  // kv_index nru_use with bit_value = 1
  static uint32_t nruUse(uint32_t bits, int w) {
    uint32_t used = bits | (1u << w);
    return used == ~0u ? (1u << w) : used;
  }

  // Same scans as kv_index: the last matching way wins
  int hitWay(size_t s, Key k) const {
    int w = -1;
    for (size_t i = 0; i < kAssoc; ++i)
      if (ways[s][i].valid && ways[s][i].key == k)
        w = i;
    return w;
  }
  int freeWay(size_t s) const {
    int w = -1;
    for (size_t i = 0; i < kAssoc; ++i)
      if (!ways[s][i].valid)
        w = i;
    return w;
  }
  // The last unpinned way with NRU bit 0, else the last unpinned way; -1 if
  // every way is pinned
  int victimWay(size_t s) const {
    int w = -1;
    for (size_t i = 0; i < kAssoc; ++i)
      if (!ways[s][i].pinned)
        w = i;
    for (size_t i = 0; i < kAssoc; ++i)
      if (!ways[s][i].pinned && !((nru[s] >> i) & 1u))
        w = i;
    return w;
  }

  // Sleeps for n pin ticks; with n >= kExpiredTicks every lease has expired
  void waitTicks(unsigned n) {
    std::this_thread::sleep_for(n * kTick);
    for (auto &set : ways)
      for (Way &w : set)
        w.pinned = false;
  }

  // Each helper runs the operation on the hardware and checks it against the
  // model

  // Returns false if the PUT is dropped because every way of the set is pinned
  bool modelPut(Key k, const Value &v) {
    size_t s = setOf(k);
    int w = hitWay(s, k);
    if (w < 0)
      w = freeWay(s);
    if (w < 0)
      w = victimWay(s);
    if (w < 0)
      return false;
    if (ways[s][w].valid && ways[s][w].key != k)
      values.erase(ways[s][w].key); // evicted
    ways[s][w] = {true, k};         // the index write clears the lease
    nru[s] = nruUse(nru[s], w);     // touch on hit and write give the same bits
    values[k] = v;
    return true;
  }
  void put(Key k, const Value &v) {
    inPool().write(0, v);
    ASSERT_EQ(cache().put(k, inPool().kv[0]), modelPut(k, v))
        << "put key " << k;
  }
  void putMany(const std::vector<Key> &keys, uint32_t version) {
    ASSERT_LE(keys.size(), kPoolSize);
    std::vector<Value> in;
    for (size_t i = 0; i < keys.size(); ++i)
      in.push_back(makeValue(keys[i], version + i));
    std::vector<KvCache::PutRequest> reqs;
    for (size_t i = 0; i < keys.size(); ++i) {
      inPool().write(i, in[i]);
      reqs.push_back({keys[i], &inPool().kv[i]});
    }
    ASSERT_EQ(cache().put_many(reqs), std::vector<bool>(keys.size(), true));
    for (size_t i = 0; i < keys.size(); ++i)
      modelPut(keys[i], in[i]);
  }
  void getMany(const std::vector<Key> &keys) {
    ASSERT_LE(keys.size(), kPoolSize);
    Value untouched(kBlockBytes, std::byte{0xA5});
    std::vector<KvCache::GetRequest> reqs;
    std::vector<bool> expected;
    for (size_t i = 0; i < keys.size(); ++i) {
      outPool().write(i, untouched);
      reqs.push_back({keys[i], &outPool().kv[i]});
      expected.push_back(hitWay(setOf(keys[i]), keys[i]) >= 0);
    }
    ASSERT_EQ(cache().get_many(reqs), expected);
    for (size_t i = 0; i < keys.size(); ++i) {
      Value out = outPool().read(i);
      if (!expected[i]) {
        ASSERT_TRUE(out == untouched) << "miss wrote buffer " << i;
        continue;
      }
      ASSERT_TRUE(out == values[keys[i]]) << "value of key " << keys[i];
      size_t s = setOf(keys[i]);
      nru[s] = nruUse(nru[s], hitWay(s, keys[i]));
    }
  }
  void runRandomBatches(const std::vector<Key> &pool, uint32_t steps) {
    std::mt19937_64 rng{54321};
    std::uniform_int_distribution<size_t> pick{0, pool.size() - 1};
    std::uniform_int_distribution<size_t> size{1, 9};
    std::uniform_int_distribution<int> op{0, 4};
    for (uint32_t i = 0; i < steps; ++i) {
      std::vector<Key> keys(size(rng));
      for (Key &k : keys)
        k = pool[pick(rng)]; // duplicates allowed
      switch (op(rng)) {
      case 0:
        putMany(keys, i);
        break;
      case 1:
        getMany(keys);
        break;
      case 2:
        put(keys[0], makeValue(keys[0], i));
        break;
      case 3:
        get(keys[0]);
        break;
      case 4:
        remove(keys[0]);
        break;
      }
      if (HasFatalFailure())
        FAIL() << "step " << i;
    }
  }
  void get(Key k) {
    size_t s = setOf(k);
    int w = hitWay(s, k);
    outPool().write(0, Value(kBlockBytes));
    bool found = cache().get(k, outPool().kv[0]);
    ASSERT_EQ(found, w >= 0) << "get key " << k;
    if (found) {
      ASSERT_TRUE(outPool().read(0) == values[k]) << "value of key " << k;
      nru[s] = nruUse(nru[s], w);
    }
  }
  void exists(Key k, bool pin = false) {
    size_t s = setOf(k);
    int w = hitWay(s, k);
    ASSERT_EQ(cache().exists(k, pin), w >= 0) << "exists key " << k;
    if (pin && w >= 0)
      ways[s][w].pinned = true; // EXISTS does not touch the NRU bits
  }
  void remove(Key k) {
    size_t s = setOf(k);
    int w = hitWay(s, k);
    ASSERT_EQ(cache().remove(k), w >= 0) << "remove key " << k;
    if (w >= 0) {
      ways[s][w] = {}; // the index write clears the lease
      nru[s] &= ~(1u << w);
      values.erase(k);
    }
  }

  void runRandom(const std::vector<Key> &pool, uint32_t steps) {
    std::mt19937_64 rng{12345};
    std::uniform_int_distribution<size_t> pick{0, pool.size() - 1};
    std::uniform_int_distribution<int> op{0, 3};
    for (uint32_t i = 0; i < steps; ++i) {
      Key k = pool[pick(rng)];
      switch (op(rng)) {
      case 0:
        put(k, makeValue(k, i));
        break;
      case 1:
        get(k);
        break;
      case 2:
        exists(k);
        break;
      case 3:
        remove(k);
        break;
      }
      if (HasFatalFailure())
        FAIL() << "step " << i;
    }
  }

  void TearDown() override { // leave the table empty for the next test
    cache().clear();
  }
};

TEST_F(KvCacheTest, EmptyTableMisses) {
  exists(1);
  get(1);
  remove(1);
}

TEST_F(KvCacheTest, PutGetRoundTrip) {
  put(42, makeValue(42, 0));
  exists(42);
  get(42);
  get(42); // back-to-back GETs
}

TEST_F(KvCacheTest, OverwriteReplacesValue) {
  put(7, makeValue(7, 0));
  put(7, makeValue(7, 1));
  get(7);
}

TEST_F(KvCacheTest, ClearEmptiesTable) {
  put(1, makeValue(1, 0));
  put(2, makeValue(2, 0));
  ASSERT_TRUE(cache().clear());
  resetModel();
  exists(1);
  exists(2);
  get(1);
}

TEST_F(KvCacheTest, FreedWayReusedBeforeEviction) {
  auto keys = keysInSets(1, kAssoc + 1); // all in set 0
  for (size_t i = 0; i < kAssoc; ++i)
    put(keys[i], makeValue(keys[i], 0));
  remove(keys[5]);
  put(keys[kAssoc], makeValue(keys[kAssoc], 0)); // takes the freed way
  for (size_t i = 0; i < kAssoc; ++i)
    if (i != 5)
      ASSERT_TRUE(cache().exists(keys[i])) << "key " << keys[i] << " evicted";
  get(keys[kAssoc]);
  get(keys[5]);
}

TEST_F(KvCacheTest, EvictionSparesRecentlyUsed) {
  constexpr size_t kUsed = 4;
  auto keys = keysInSets(1, kAssoc + kUsed); // all in set 0
  for (size_t i = 0; i < kAssoc; ++i)
    put(keys[i], makeValue(keys[i], 0));
  for (size_t i = 0; i < kUsed; ++i)
    get(keys[i]); // mark as used
  for (size_t i = 0; i < kUsed; ++i)
    put(keys[kAssoc + i], makeValue(keys[kAssoc + i], 0)); // evicts
  for (size_t i = 0; i < kUsed; ++i)
    ASSERT_TRUE(cache().exists(keys[i]))
        << "used key " << keys[i] << " evicted";
  for (Key k : keys)
    get(k); // exact victims checked against the model
}

// The pins and the evicting PUTs finish well within one lease (32 ticks)
TEST_F(KvCacheTest, PinnedKeysSurviveEviction) {
  constexpr size_t kPinned = 4;
  auto keys = keysInSets(1, 2 * kAssoc); // all in set 0
  for (size_t i = 0; i < kAssoc; ++i)
    put(keys[i], makeValue(keys[i], 0));
  for (size_t i = kAssoc; i < 2 * kAssoc; ++i) {
    for (size_t j = 0; j < kPinned; ++j)
      exists(keys[j], true);             // renews the lease
    put(keys[i], makeValue(keys[i], 0)); // 32 evictions, 28 unpinned ways
  }
  for (size_t i = 0; i < kPinned; ++i)
    ASSERT_TRUE(cache().exists(keys[i]))
        << "pinned key " << keys[i] << " evicted";
  for (Key k : keys)
    get(k); // exact victims checked against the model
}

TEST_F(KvCacheTest, FullyPinnedSetDropsPutUntilLeasesExpire) {
#if EN_SIM
  GTEST_SKIP() << "waits in wall-clock time, the simulation runs slower";
#endif
  auto keys = keysInSets(1, kAssoc + 1); // all in set 0
  Key extra = keys[kAssoc];
  for (size_t i = 0; i < kAssoc; ++i)
    put(keys[i], makeValue(keys[i], 0));
  for (size_t i = 0; i < kAssoc; ++i)
    exists(keys[i], true);
  put(extra, makeValue(extra, 0)); // dropped: no unpinned way
  exists(extra);
  waitTicks(kExpiredTicks);
  for (size_t i = 0; i < kAssoc; ++i)
    get(keys[i]);                  // values intact; a GET does not pin
  put(extra, makeValue(extra, 1)); // stored: evicts an expired way
  get(extra);
}

// Without the scrubber, the wrapped 6-bit expiry would pin the set again
TEST_F(KvCacheTest, ScrubberClearsExpiredLeases) {
#if EN_SIM
  GTEST_SKIP() << "waits in wall-clock time, the simulation runs slower";
#endif
  auto keys = keysInSets(1, kAssoc + 1); // all in set 0
  Key extra = keys[kAssoc];
  for (size_t i = 0; i < kAssoc; ++i)
    put(keys[i], makeValue(keys[i], 0));
  for (size_t i = 0; i < kAssoc; ++i)
    exists(keys[i], true);
  waitTicks(kWrappedTicks);
  put(extra, makeValue(extra, 0)); // stored
  get(extra);
}

TEST_F(KvCacheTest, RandomAgainstModel) {
  std::vector<Key> pool;
  for (Key k = 0; k < 512; ++k)
    pool.push_back(k);
  runRandom(pool, 2000);
}

TEST_F(KvCacheTest, RandomFewSetsEvicts) {
  // 4 sets x 32 ways = 128 slots, 256 keys: sets fill up and PUTs evict
  runRandom(keysInSets(4, 256), 2000);
}

TEST_F(KvCacheTest, BatchEmpty) {
  ASSERT_TRUE(cache().put_many({}).empty());
  ASSERT_TRUE(cache().get_many({}).empty());
}

TEST_F(KvCacheTest, BatchRoundTripSizes) {
  for (size_t n : {1, 2, 3, 8, 33}) {
    std::vector<Key> keys;
    for (Key k = 0; k < n; ++k)
      keys.push_back(1000 * n + k);
    putMany(keys, n);
    getMany(keys);
    if (HasFatalFailure())
      FAIL() << "batch size " << n;
  }
}

TEST_F(KvCacheTest, GetManyMisses) {
  putMany({1, 2, 3}, 0);
  getMany({1, 100, 2, 101, 102, 3}); // single and consecutive misses
  getMany({100, 1});                 // first misses
  getMany({1, 100});                 // last misses
  getMany({100, 101, 102});          // all miss
  getMany({1, 2, 3});
}

TEST_F(KvCacheTest, BatchDuplicateKeys) {
  putMany({7, 7, 8, 7}, 0); // last value wins
  getMany({7, 7, 8, 7});
}

TEST_F(KvCacheTest, BatchMixedWithSingle) {
  putMany({1, 2, 3}, 0);
  get(2);
  getMany({3, 1});
  put(2, makeValue(2, 9));
  getMany({1, 2, 3});
  get(1); // completion counter restarts after a batch
}

TEST_F(KvCacheTest, BatchShortBufferThrows) {
  put(1, makeValue(1, 0));
  HostBuffer shortMem{kBlockBytes};
  KvBuffer shortBuf = cache().registerBuffer(shortMem.data(), kBlockBytes - 1);
  std::vector<KvCache::PutRequest> puts{{2, &inPool().kv[0]}, {3, &shortBuf}};
  std::vector<KvCache::GetRequest> gets{{1, &outPool().kv[0]}, {1, &shortBuf}};
  ASSERT_THROW(cache().put_many(puts), std::invalid_argument);
  ASSERT_THROW(cache().get_many(gets), std::invalid_argument);
  exists(2); // nothing was started
  get(1);
}

TEST_F(KvCacheTest, RegisterOverlapThrows) {
  if (kBlockBytes % sysconf(_SC_PAGESIZE) != 0)
    GTEST_SKIP() << "adjacent buffers would share a page";
  HostBuffer mem{2 * kBlockBytes};
  {
    KvBuffer a = cache().registerBuffer(mem.data(), kBlockBytes);
    ASSERT_THROW(cache().registerBuffer(mem.data(), kBlockBytes),
                 std::invalid_argument); // same range
    ASSERT_THROW(
        cache().registerBuffer(mem.data() + kBlockBytes / 2, kBlockBytes),
        std::invalid_argument); // partial overlap
    KvBuffer b = cache().registerBuffer(mem.data() + kBlockBytes,
                                        kBlockBytes); // adjacent: allowed
  }
  // Both were unregistered at the end of the scope: the range registers again
  KvBuffer a = cache().registerBuffer(mem.data(), kBlockBytes);
  Value v = makeValue(5, 0);
  std::memcpy(mem.data(), v.data(), kBlockBytes);
  ASSERT_TRUE(cache().put(5, a));
  modelPut(5, v);
  get(5);
}

TEST_F(KvCacheTest, MovedBufferStaysRegistered) {
  HostBuffer mem{kBlockBytes};
  KvBuffer a = cache().registerBuffer(mem.data(), kBlockBytes);
  KvBuffer b = std::move(a);
  Value v = makeValue(9, 0);
  std::memcpy(mem.data(), v.data(), kBlockBytes);
  ASSERT_THROW(cache().put(9, a), std::invalid_argument); // moved-from is empty
  ASSERT_TRUE(cache().put(9, b));
  modelPut(9, v);
  get(9);
}

TEST_F(KvCacheTest, PutManyEvicts) {
  auto keys = keysInSets(1, kAssoc + 8); // all in set 0
  putMany(keys, 0);
  getMany(keys); // exact victims checked against the model
}

TEST_F(KvCacheTest, RandomBatches) {
  runRandomBatches(keysInSets(4, 256), 1000);
}
