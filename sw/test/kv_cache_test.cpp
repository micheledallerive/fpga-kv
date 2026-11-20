#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <random>
#include <unordered_map>
#include <vector>

#include "kv_cache.hpp"

// Test configuration: 2 beats per block, cache sized for all kMaxCacheEntries
static constexpr uint32_t kBlockBytes = 128;
static constexpr size_t kCacheBytes = kMaxCacheEntries * kBlockBytes;

// Same set count as the KvCache constructor writes to SetBits
static constexpr unsigned kSetBits =
    std::min(flog2(kCacheBytes / (kBlockBytes * kAssoc)),
             flog2(kMaxCacheEntries / kAssoc));
static constexpr size_t kSets = size_t{1} << kSetBits;

// Must match kv_hash (MULT, top set_bits bits)
static constexpr uint64_t kMult = 0x9E3779B97F4A7C15ull;
static_assert(kAssoc == 32, "NRU bits are modelled as uint32_t");

using Value = std::array<std::byte, kBlockBytes>;

static size_t setOf(Key k) { return (k * kMult) >> (64 - kSetBits); }

// First n keys (from 0 upward) whose set is in [0, nSets)
static std::vector<Key> keysInSets(size_t nSets, size_t n) {
  std::vector<Key> keys;
  for (Key k = 0; keys.size() < n; ++k)
    if (setOf(k) < nSets)
      keys.push_back(k);
  return keys;
}

static Value makeValue(Key key, uint32_t version) {
  Value v;
  for (size_t j = 0; j < v.size(); ++j)
    v[j] = static_cast<std::byte>((key * 31 + version * 7 + j) & 0xFF);
  return v;
}

static KvCache &cache() {
  static KvCache c{0, kCacheBytes,
                   kBlockBytes}; // one cThread for the whole process
  return c;
}

struct Way {
  bool valid = false;
  Key key = 0;
};

class KvCacheTest : public ::testing::Test {
protected:
  // Mirror of kv_index: ways and NRU bits per set; values of the valid keys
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
  int victimWay(size_t s) const {
    int w = -1;
    for (size_t i = 0; i < kAssoc; ++i)
      if (!((nru[s] >> i) & 1u))
        w = i;
    return w;
  }

  // Each helper runs the operation on the hardware and checks it against the
  // model
  void put(Key k, const Value &v) {
    size_t s = setOf(k);
    int w = hitWay(s, k);
    if (w < 0)
      w = freeWay(s);
    if (w < 0)
      w = victimWay(s); // never -1: NRU bits are never all ones
    ASSERT_TRUE(cache().put(k, v)) << "put key " << k;
    if (ways[s][w].valid && ways[s][w].key != k)
      values.erase(ways[s][w].key); // evicted
    ways[s][w] = {true, k};
    nru[s] = nruUse(nru[s], w); // touch on hit and write give the same bits
    values[k] = v;
  }
  void get(Key k) {
    size_t s = setOf(k);
    int w = hitWay(s, k);
    Value out{};
    bool found = cache().get(k, out);
    ASSERT_EQ(found, w >= 0) << "get key " << k;
    if (found) {
      ASSERT_EQ(out, values[k]) << "value of key " << k;
      nru[s] = nruUse(nru[s], w);
    }
  }
  void exists(Key k) {
    ASSERT_EQ(cache().exists(k), hitWay(setOf(k), k) >= 0)
        << "exists key " << k;
  }
  void remove(Key k) {
    size_t s = setOf(k);
    int w = hitWay(s, k);
    ASSERT_EQ(cache().remove(k), w >= 0) << "remove key " << k;
    if (w >= 0) {
      ways[s][w].valid = false;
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
