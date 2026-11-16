#include <gtest/gtest.h>

#include <array>
#include <random>
#include <unordered_map>

#include "kv_cache.hpp"

using Value = std::array<std::byte, kValueBytes>;
static constexpr size_t kSlots = 128; // must match N_SLOTS in kv_cache.sv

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

  // Each helper runs the operation on the hardware and checks it against the
  // model
  void put(Key k, const Value &v) {
    bool expected = model.contains(k) || model.size() < kSlots;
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

  void TearDown() override { // leave the table empty for the next test
    for (auto &[k, v] : model)
      cache().remove(k);
  }
};

TEST(KvCacheLeftover, ScanBeforeTests) {
  for (Key k = 0; k <= 2 * kSlots; ++k)
    if (cache().exists(k))
      std::printf("leftover %lu\n", k);
  if (cache().exists(1000))
    std::printf("leftover 1000\n");
}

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

TEST_F(KvCacheTest, FillEverySlotAndReadBack) {
  for (Key k = 0; k < kSlots; ++k)
    put(k, makeValue(k, 0));
  put(1000, makeValue(1000, 0)); // model expects Full
  for (Key k = 0; k < kSlots; ++k)
    get(k);
  remove(5);
  put(1000, makeValue(1000, 0)); // freed slot is reused
  get(1000);
  get(5);
}

TEST_F(KvCacheTest, RandomAgainstModel) {
  std::mt19937_64 rng{12345};
  std::uniform_int_distribution<Key> key{0, 2 * kSlots};
  std::uniform_int_distribution<int> op{0, 3};
  for (uint32_t i = 0; i < 2000; ++i) {
    Key k = key(rng);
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
