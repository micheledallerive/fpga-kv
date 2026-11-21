#include <benchmark/benchmark.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "kv_cache.hpp"

static constexpr size_t MiB = 1024 * 1024;

// Sweep: one KvCache per block size, HBM capped at kHbmBudget (needs that much
// free 2 MiB hugepages on the host)
static constexpr std::array<size_t, 15> kBlockSizes{64 * kCardChannels,
                                                    4096,
                                                    16384,
                                                    65536,
                                                    262144,
                                                    1 << 20,
                                                    2 << 20,
                                                    4 << 20,
                                                    8 << 20,
                                                    16 << 20,
                                                    20 << 20,
                                                    24 << 20,
                                                    28 << 20,
                                                    32 << 20,
                                                    36 << 20};
static constexpr size_t kHbmBudget = size_t{7} << 30;
static constexpr size_t kMaxKeys = 4096;
static constexpr uint64_t kMult = 0x9E3779B97F4A7C15ull; // kv_hash MULT

#if KV_PROFILE
static void profileCounters(benchmark::State &state, const KvCache::Stats &s) {
  if (s.putCount_ > 0) {
    state.counters["copy_us"] = s.putCopyNs_ / 1e3 / s.putCount_;
    state.counters["dma_us"] = s.putDmaNs_ / 1e3 / s.putCount_;
  }
  if (s.getCount_ > 0) {
    state.counters["dma_us"] = s.getDmaNs_ / 1e3 / s.getCount_;
    state.counters["copy_us"] = s.getCopyNs_ / 1e3 / s.getCount_;
  }
}
#endif

struct Setup {
  uint32_t blockBytes;
  unsigned setBits;
  size_t cacheBytes;
  std::vector<Key> keys; // resident, at most kAssoc / 2 per set: never evicted
  std::vector<Key> absent; // never put
};

static Setup makeSetup(uint32_t blockBytes) {
  Setup s{blockBytes, 0, 0, {}, {}};
  // Same set count as the KvCache constructor; allocate exactly what the sets
  // use
  s.setBits = std::min(flog2(kHbmBudget / (size_t{blockBytes} * kAssoc)),
                       flog2(kMaxCacheEntries / kAssoc));
  size_t sets = size_t{1} << s.setBits;
  s.cacheBytes = sets * kAssoc * blockBytes;

  size_t n = std::min(sets * kAssoc / 2, kMaxKeys);
  std::vector<size_t> perSet(sets, 0);
  for (Key k = 1; s.keys.size() < n; ++k) {
    size_t set = (k * kMult) >> (64 - s.setBits);
    if (perSet[set] < kAssoc / 2) {
      ++perSet[set];
      s.keys.push_back(k);
    }
  }
  for (size_t i = 0; i < n; ++i)
    s.absent.push_back((Key{1} << 40) + i);
  return s;
}

static std::vector<std::byte> gValue, gOut;
static std::unique_ptr<KvCache> gCache;
static uint32_t gCacheBlockBytes = 0;

static void fill(KvCache &c, const Setup &s) {
  std::span<const std::byte> v{gValue.data(), s.blockBytes};
  for (Key k : s.keys)
    if (!c.put(k, v))
      throw std::runtime_error("preload put failed for key " +
                               std::to_string(k));
}
// The cache for this block size, built and filled on first use
static KvCache &cacheFor(const Setup &s) {
  if (gCacheBlockBytes != s.blockBytes) {
    gCache.reset(); // unmap and free the previous cache first
    gCacheBlockBytes = 0;
    gCache = std::make_unique<KvCache>(0, s.cacheBytes, s.blockBytes);
    gCacheBlockBytes = s.blockBytes;
    fill(*gCache, s);
  }
  return *gCache;
}

// Times each operation on its own: Google Benchmark gives the mean, this adds
// the tail
template <class Op> static void measure(benchmark::State &state, Op op) {
  using Clock = std::chrono::steady_clock;
  std::vector<double> ns;
  ns.reserve(state.max_iterations);
  size_t i = 0;
  for (auto _ : state) {
    auto t0 = Clock::now();
    bool ok = op(i++);
    ns.push_back(
        std::chrono::duration<double, std::nano>(Clock::now() - t0).count());
    if (!ok) {
      state.SkipWithError("operation returned the wrong result");
      break;
    }
  }
  if (ns.empty())
    return;
  if (const char *dir = std::getenv(
          "KV_BENCH_DUMP")) { // one per-op time (ns) per line, in run order
    std::string file = state.name();
    std::replace(file.begin(), file.end(), '/', '_');
    std::ofstream out(std::string(dir) + "/" + file + ".txt");
    for (double v : ns)
      out << v << '\n';
  }
  std::sort(ns.begin(), ns.end());
  auto pct = [&](double p) {
    return ns[static_cast<size_t>(p * (ns.size() - 1))] / 1e3;
  };
  state.counters["p50_us"] = pct(0.50);
  state.counters["p99_us"] = pct(0.99);
  state.counters["max_us"] = ns.back() / 1e3;
}

// Overwrites of resident keys
static void bmPut(benchmark::State &state, const Setup &s) {
  KvCache &c = cacheFor(s);
  std::span<const std::byte> v{gValue.data(), s.blockBytes};
#if KV_PROFILE
  c.resetStats();
#endif
  measure(state, [&](size_t i) { return c.put(s.keys[i % s.keys.size()], v); });
  state.SetBytesProcessed(state.iterations() * s.blockBytes);
#if KV_PROFILE
  profileCounters(state, c.stats());
#endif
}

static void bmGetHit(benchmark::State &state, const Setup &s) {
  KvCache &c = cacheFor(s);
  std::span<std::byte> out{gOut.data(), s.blockBytes};
  if (!c.get(s.keys[0], out) ||
      std::memcmp(out.data(), gValue.data(), s.blockBytes) != 0) {
    state.SkipWithError("GET returned the wrong data");
    return;
  }
#if KV_PROFILE
  c.resetStats();
#endif
  measure(state,
          [&](size_t i) { return c.get(s.keys[i % s.keys.size()], out); });
  state.SetBytesProcessed(state.iterations() * s.blockBytes);
#if KV_PROFILE
  profileCounters(state, c.stats());
#endif
}

static void bmGetMiss(benchmark::State &state, const Setup &s) {
  KvCache &c = cacheFor(s);
  std::span<std::byte> out{gOut.data(), s.blockBytes};
  measure(state,
          [&](size_t i) { return !c.get(s.absent[i % s.absent.size()], out); });
}

static void bmExists(benchmark::State &state, const Setup &s) {
  KvCache &c = cacheFor(s);
  measure(state, [&](size_t i) { return c.exists(s.keys[i % s.keys.size()]); });
}

// Registered with Iterations(keys.size()): each key is removed once, then all
// are put back untimed
static void bmRemove(benchmark::State &state, const Setup &s) {
  KvCache &c = cacheFor(s);
  measure(state, [&](size_t i) { return c.remove(s.keys[i]); });
  fill(c, s);
}

int main(int argc, char **argv) {
  benchmark::Initialize(&argc, argv);
  if (benchmark::ReportUnrecognizedArguments(argc, argv))
    return 1;

  gValue.resize(
      *std::max_element(std::begin(kBlockSizes), std::end(kBlockSizes)));
  gOut.resize(gValue.size());
  for (size_t j = 0; j < gValue.size(); ++j)
    gValue[j] = static_cast<std::byte>(j * 31 + 7);

  std::vector<Setup> setups; // the registered lambdas hold references into it
  for (uint32_t b : kBlockSizes)
    setups.push_back(makeSetup(b));

  // Registration order is run order: all operations of one block size share one
  // cache
  for (const Setup &s : setups) {
    auto add = [&](const std::string &op,
                   void (*fn)(benchmark::State &, const Setup &)) {
      std::string name = op + "/" + std::to_string(s.blockBytes);
      return benchmark::RegisterBenchmark(
                 name.c_str(), [&s, fn](benchmark::State &st) { fn(st, s); })
          ->UseRealTime()
          ->Unit(benchmark::kMicrosecond);
    };
    add("Put", bmPut);
    add("GetHit", bmGetHit);
    add("GetMiss", bmGetMiss);
    add("Exists", bmExists);
    add("Remove", bmRemove)
        ->Iterations(static_cast<benchmark::IterationCount>(s.keys.size()));
  }

  benchmark::RunSpecifiedBenchmarks();
  benchmark::Shutdown();
  gCache.reset();
}
