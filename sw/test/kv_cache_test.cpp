#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <random>
#include <unordered_map>
#include <vector>

#include "kv_cache.hpp"

using Value = std::array<std::byte, kValueBytes>;

// Must match kvDefs (KV_CACHE_ASSOC) and kv_hash (MULT, top bits)
static constexpr size_t kAssoc = 32;
static constexpr size_t kSets = kMaxEntries / kAssoc;
static constexpr unsigned kSetBits = std::countr_zero(kSets);
static constexpr uint64_t kMult = 0x9E3779B97F4A7C15ull;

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
  static KvCache c{0}; // one cThread for the whole process
  return c;
}

class KvCacheTest : public ::testing::Test {
protected:
  std::unordered_map<Key, Value> model;

  bool setFull(Key k) const {
    size_t n = 0;
    for (auto &[kk, v] : model)
      if (setOf(kk) == setOf(k))
        ++n;
    return n >= kAssoc;
  }

  // Each helper runs the operation on the hardware and checks it against the
  // model
  void put(Key k, const Value &v) {
    bool expected = model.contains(k) || !setFull(k);
    ASSERT_EQ(cache().put(k, v), expected) << "put key " << k;
    if (expected)
      model[k] = v;
  }
  void get(Key k) {
    Value out{};
    bool found = cache().get(k, out);
    ASSERT_EQ(found, model.contains(k)) << "get key " << k;
    if (found)
      ASSERT_EQ(out, model[k]) << "value of key " << k;
  }
  void exists(Key k) {
    ASSERT_EQ(cache().exists(k), model.contains(k)) << "exists key " << k;
  }
  void remove(Key k) {
    ASSERT_EQ(cache().remove(k), model.contains(k)) << "remove key " << k;
    model.erase(k);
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
  model.clear();
  exists(1);
  exists(2);
  get(1);
}

TEST_F(KvCacheTest, FillOneSet) {
  auto keys = keysInSets(1, kAssoc + 1); // all in set 0
  for (size_t i = 0; i < kAssoc; ++i)
    put(keys[i], makeValue(keys[i], 0));
  put(keys[kAssoc], makeValue(keys[kAssoc], 0)); // model expects Full
  for (size_t i = 0; i < kAssoc; ++i)
    get(keys[i]);
  remove(keys[5]);
  put(keys[kAssoc], makeValue(keys[kAssoc], 0)); // freed way is reused
  get(keys[kAssoc]);
  get(keys[5]);
}

TEST_F(KvCacheTest, RandomAgainstModel) {
  std::vector<Key> pool;
  for (Key k = 0; k < 512; ++k)
    pool.push_back(k);
  runRandom(pool, 2000);
}

TEST_F(KvCacheTest, RandomFewSetsHitsFull) {
  // 4 sets x 32 ways = 128 slots, 256 keys: sets fill up and PUTs return Full
  runRandom(keysInSets(4, 256), 2000);
}
