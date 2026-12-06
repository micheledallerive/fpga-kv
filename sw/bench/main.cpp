#include <benchmark/benchmark.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "buffers.hpp"
#include "kv_cache.hpp"

static constexpr size_t MiB = 1024 * 1024;

using namespace kvcache;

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

// kv_hash: the top 32 bits of key * MULT, scaled to [0, sets)
static size_t setOf(Key k, size_t sets) {
  uint64_t h = (k * kMult) >> 32;
  return (h * sets) >> 32;
}

// Single calls vs one batch call
static constexpr std::array<size_t, 6> kBatchBlockSizes{
    4096, 65536, 1 << 20, 8 << 20, 16 << 20, 36 << 20};
static constexpr std::array<size_t, 3> kBatchCounts{1, 4, 16};

struct Setup {
  uint32_t blockBytes;
  size_t sets;
  size_t cacheBytes;
  std::vector<Key> keys; // resident, at most kAssoc / 2 per set: never evicted
  std::vector<Key> absent; // never put
};

static Setup makeSetup(uint32_t blockBytes) {
  Setup s{blockBytes, 0, 0, {}, {}};
  // Same set count as the KvCache constructor; allocate exactly what the sets
  // use
  s.sets = std::min(kHbmBudget / (size_t{blockBytes} * kAssoc),
                    kMaxCacheEntries / kAssoc);
  s.cacheBytes = s.sets * kAssoc * blockBytes;

  size_t n = std::min(s.sets * kAssoc / 2, kMaxKeys);
  std::vector<size_t> perSet(s.sets, 0);
  for (Key k = 1; s.keys.size() < n; ++k) {
    size_t set = setOf(k, s.sets);
    if (perSet[set] < kAssoc / 2) {
      ++perSet[set];
      s.keys.push_back(k);
    }
  }
  for (size_t i = 0; i < n; ++i)
    s.absent.push_back((Key{1} << 40) + i);
  return s;
}

// The cache of one block size and its registered buffers, each on its own
// hugepages (kept in the large TLB, like the old HPF staging buffers).
// Teardown order does not matter: whichever of cache and KvBuffers goes first
// unmaps the buffers, and the HostBuffers are freed after their KvBuffers.
struct Bench {
  std::unique_ptr<KvCache> cache;
  std::vector<HostBuffer> mem; // [0] value, [1] out, then batch in, batch out
  std::vector<KvBuffer> kv;    // same order as mem

  const KvBuffer &value() const { return kv[0]; }
  const KvBuffer &out() const { return kv[1]; }
  const KvBuffer &batchIn(size_t j) const { return kv[2 + j]; }
  const KvBuffer &batchOut(size_t j) const {
    return kv[2 + kBatchCounts.back() + j];
  }
};

static Bench gBench;
static uint32_t gBenchBlockBytes = 0;

// Same bytes for every block size: byte j is j * 31 + 7
static void fillPattern(std::span<std::byte> b) {
  for (size_t j = 0; j < b.size(); ++j)
    b[j] = static_cast<std::byte>(j * 31 + 7);
}

static void fill(KvCache &c, const Setup &s) {
  for (Key k : s.keys)
    if (!c.put(k, gBench.value()))
      throw std::runtime_error("preload put failed for key " +
                               std::to_string(k));
}

// The cache for this block size, built, registered and filled on first use
static KvCache &cacheFor(const Setup &s) {
  if (gBenchBlockBytes != s.blockBytes) {
    gBench = {}; // unmap and free the previous buffers and cache first
    gBenchBlockBytes = 0;
    gBench.cache = std::make_unique<KvCache>(
        KvCache::owned(0, s.cacheBytes, s.blockBytes));

    bool batched = std::find(kBatchBlockSizes.begin(), kBatchBlockSizes.end(),
                             s.blockBytes) != kBatchBlockSizes.end();
    size_t n = 2 + (batched ? 2 * kBatchCounts.back() : 0);
    gBench.mem.reserve(n);
    gBench.kv.reserve(n);
    for (size_t i = 0; i < n; ++i) {
      gBench.mem.emplace_back(s.blockBytes, true);
      gBench.kv.push_back(gBench.cache->registerBuffer(gBench.mem[i].data(),
                                                       gBench.mem[i].size()));
    }
    fillPattern(gBench.mem[0].span());

    gBenchBlockBytes = s.blockBytes;
    fill(*gBench.cache, s);
  }
  return *gBench.cache;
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
  const KvBuffer &v = gBench.value();
  measure(state, [&](size_t i) { return c.put(s.keys[i % s.keys.size()], v); });
  state.SetBytesProcessed(state.iterations() * s.blockBytes);
}

static void bmGetHit(benchmark::State &state, const Setup &s) {
  KvCache &c = cacheFor(s);
  const KvBuffer &out = gBench.out();
  std::memset(out.asSpan().data(), 0, s.blockBytes);
  if (!c.get(s.keys[0], out) ||
      std::memcmp(out.asSpan().data(), gBench.value().asSpan().data(),
                  s.blockBytes) != 0) {
    state.SkipWithError("GET returned the wrong data");
    return;
  }
  measure(state,
          [&](size_t i) { return c.get(s.keys[i % s.keys.size()], out); });
  state.SetBytesProcessed(state.iterations() * s.blockBytes);
}

static void bmGetMiss(benchmark::State &state, const Setup &s) {
  KvCache &c = cacheFor(s);
  const KvBuffer &out = gBench.out();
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

// Half-width of the 95% confidence interval of the mean, for 10 repetitions
static double ci95(const std::vector<double> &v) {
  if (v.size() != 10)
    return std::nan("");
  double mean = 0, var = 0;
  for (double x : v)
    mean += x / v.size();
  for (double x : v)
    var += (x - mean) * (x - mean) / (v.size() - 1);
  return 2.262 * std::sqrt(var / v.size()); // t(0.975, 9)
}

// Each iteration runs both modes on the same blocks, in alternating order.
// prepare(i) is not timed; the reported time is the batch call
template <class Prepare, class Single, class Batch>
static void measurePaired(benchmark::State &state, const Setup &s, size_t n,
                          Prepare prepare, Single single, Batch batch) {
  using Clock = std::chrono::steady_clock;
  auto timed = [](auto &op, double &seconds) {
    auto t0 = Clock::now();
    bool ok = op();
    seconds = std::chrono::duration<double>(Clock::now() - t0).count();
    return ok;
  };
  double singleS = 0, batchS = 0;
  size_t i = 0;
  for (auto _ : state) {
    prepare(i);
    double ts = 0, tb = 0;
    bool ok;
    if (i % 2 == 0) {
      ok = timed(single, ts);
      ok = timed(batch, tb) && ok;
    } else {
      ok = timed(batch, tb);
      ok = timed(single, ts) && ok;
    }
    state.SetIterationTime(tb);
    if (!ok) {
      state.SkipWithError("operation returned the wrong result");
      break;
    }
    ++i;
    singleS += ts;
    batchS += tb;
  }
  if (i == 0)
    return;
  double blocks = static_cast<double>(i) * n;
  state.counters["single_us"] = singleS * 1e6 / blocks; // per block
  state.counters["batch_us"] = batchS * 1e6 / blocks;   // per block
  state.counters["speedup"] = singleS / batchS;
  state.SetBytesProcessed(state.iterations() * n * s.blockBytes);
}

static bool allOk(const std::vector<bool> &ok) {
  return std::all_of(ok.begin(), ok.end(), [](bool b) { return b; });
}

// n overwrites of resident keys, each from its own buffer
static void bmPutBatch(benchmark::State &state, const Setup &s, size_t n) {
  KvCache &c = cacheFor(s);
  std::vector<KvCache::PutRequest> reqs(n);
  for (size_t j = 0; j < n; ++j) {
    const KvBuffer &row = gBench.batchIn(j);
    std::memcpy(row.asSpan().data(), gBench.value().asSpan().data(),
                s.blockBytes); // same value as fill()
    reqs[j].buffer = &row;
  }
  measurePaired(
      state, s, n,
      [&](size_t i) {
        for (size_t j = 0; j < n; ++j)
          reqs[j].key = s.keys[(i * n + j) % s.keys.size()];
      },
      [&] {
        bool ok = true;
        for (const auto &r : reqs)
          ok = c.put(r.key, *r.buffer) && ok;
        return ok;
      },
      [&] { return allOk(c.put_many(reqs)); });
}

// n hits, each into its own buffer
static void bmGetBatch(benchmark::State &state, const Setup &s, size_t n) {
  KvCache &c = cacheFor(s);
  std::vector<KvCache::GetRequest> reqs(n);
  auto setKeys = [&](size_t i) {
    for (size_t j = 0; j < n; ++j)
      reqs[j].key = s.keys[(i * n + j) % s.keys.size()];
  };
  for (size_t j = 0; j < n; ++j) {
    const KvBuffer &row = gBench.batchOut(j);
    std::memset(row.asSpan().data(), 0, s.blockBytes);
    reqs[j].buffer = &row;
  }
  setKeys(0);
  bool correct = allOk(c.get_many(reqs));
  for (const auto &r : reqs)
    correct = correct &&
              std::memcmp(r.buffer->asSpan().data(),
                          gBench.value().asSpan().data(), s.blockBytes) == 0;
  if (!correct) {
    state.SkipWithError("GET returned the wrong data");
    return;
  }
  measurePaired(
      state, s, n, setKeys,
      [&] {
        bool ok = true;
        for (const auto &r : reqs)
          ok = c.get(r.key, *r.buffer) && ok;
        return ok;
      },
      [&] { return allOk(c.get_many(reqs)); });
}

int main(int argc, char **argv) {
  benchmark::Initialize(&argc, argv);
  if (benchmark::ReportUnrecognizedArguments(argc, argv))
    return 1;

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

    if (std::find(kBatchBlockSizes.begin(), kBatchBlockSizes.end(),
                  s.blockBytes) == kBatchBlockSizes.end())
      continue;
    auto addBatch = [&](const std::string &op,
                        void (*fn)(benchmark::State &, const Setup &, size_t)) {
      for (size_t n : kBatchCounts) {
        std::string name =
            op + "/" + std::to_string(s.blockBytes) + "/" + std::to_string(n);
        benchmark::RegisterBenchmark(
            name.c_str(), [&s, fn, n](benchmark::State &st) { fn(st, s, n); })
            ->UseManualTime()
            ->Unit(benchmark::kMicrosecond)
            ->ComputeStatistics("ci95", ci95);
      }
    };
    addBatch("PutBatch", bmPutBatch);
    addBatch("GetBatch", bmGetBatch);
  }

  benchmark::RunSpecifiedBenchmarks();
  benchmark::Shutdown();
  gBench = {};
}
