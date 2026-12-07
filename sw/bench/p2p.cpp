// Moving KvCache blocks between the FPGA and the GPU, three ways:
//
//   Direct     the FPGA reads/writes GPU memory itself (P2P): the GPU buffers
//              are registered with the KvCache
//   Bounce     the FPGA reads/writes a pinned host buffer, and hipMemcpy moves
//              the block between that buffer and the GPU
//   Pipelined  Bounce with two host buffers, so the HIP copy of one block runs
//              while the FPGA transfers the next
//
// Get = cache -> GPU, Put = GPU -> cache. Each iteration moves kBatch blocks;
// compare the bytes_per_second column. Before timing, each benchmark checks
// that the data arrives intact, so a broken path errors out instead of
// reporting a number.
//
// Needs EN_ROCM, and (kAssoc + 2) blocks of free 2 MiB hugepages for the
// largest block size (about 1.2 GiB for 36 MiB blocks).
#include <benchmark/benchmark.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "buffers.hpp"
#include "kv_cache.hpp"

#if !EN_ROCM
#error "This benchmark needs a GPU: build with EN_ROCM"
#endif

using namespace kvcache;

static constexpr std::array<uint32_t, 6> kBlockSizes{
    64 << 10, 256 << 10, 1 << 20, 4 << 20, 16 << 20, 36 << 20};

// Blocks moved per iteration. Each has its own key and GPU slot; with at most
// kAssoc keys they all fit in one set and are never evicted.
static constexpr size_t kBatch = 8;
static_assert(kBatch <= kAssoc);

static void hipCheck(hipError_t err) {
  if (err != hipSuccess)
    throw std::runtime_error(hipGetErrorString(err));
}

static Key key(size_t j) { return j + 1; }

// Byte i of a block is i * 31 + seed
static std::byte patternByte(size_t i, unsigned seed) {
  return static_cast<std::byte>(i * 31 + seed);
}

static void fillPattern(std::span<std::byte> b, unsigned seed) {
  for (size_t i = 0; i < b.size(); ++i)
    b[i] = patternByte(i, seed);
}

// "" if b holds the pattern, otherwise how it differs
static std::string mismatch(std::span<const std::byte> b, unsigned seed) {
  size_t first = b.size(), wrong = 0;
  for (size_t i = 0; i < b.size(); ++i)
    if (b[i] != patternByte(i, seed)) {
      first = std::min(first, i);
      ++wrong;
    }
  if (wrong == 0)
    return "";
  return std::to_string(wrong) + " of " + std::to_string(b.size()) +
         " bytes wrong, first at byte " + std::to_string(first) + " (got " +
         std::to_string(std::to_integer<int>(b[first])) + ", want " +
         std::to_string(std::to_integer<int>(patternByte(first, seed))) + ")";
}

// Everything for one block size: a one-set cache, kBatch GPU slots (slot j
// goes with key j) and two bounce buffers, all registered with the cache.
struct Rig {
  uint32_t blockBytes;
  std::unique_ptr<KvCache> cache;
  std::vector<GpuBuffer> gpu;
  std::vector<HostBuffer> host;
  std::vector<KvBuffer> gpuKv, hostKv; // destroyed before the buffers above
  hipStream_t stream{};
  std::array<hipEvent_t, 2> copied{}; // the last HIP copy using host[b] is done
  unsigned seed = 0;                  // key j holds the pattern seed + j

  explicit Rig(uint32_t bs)
      : blockBytes{bs}, cache{KvCache::owned(0, size_t{kAssoc} * bs, bs)} {
    gpu.reserve(kBatch);
    gpuKv.reserve(kBatch);
    for (size_t j = 0; j < kBatch; ++j) {
      gpu.emplace_back(bs);
      gpuKv.push_back(cache->registerBuffer(gpu[j].data(), gpu[j].size()));
    }

    host.reserve(2);
    hostKv.reserve(2);
    for (size_t b = 0; b < 2; ++b) {
      host.emplace_back(bs, true);
      // Pinned for HIP as well: from pageable memory hipMemcpy goes through
      // HIP's own staging buffer and hipMemcpyAsync doesn't overlap.
      hipCheck(hipHostRegister(host[b].data(), bs, hipHostRegisterDefault));
      hostKv.push_back(cache->registerBuffer(host[b].data(), host[b].size()));
    }

    hipCheck(hipStreamCreate(&stream));
    for (hipEvent_t &e : copied) {
      hipCheck(hipEventCreateWithFlags(&e, hipEventDisableTiming));
      hipCheck(hipEventRecord(e, stream));
    }

    for (size_t j = 0; j < kBatch; ++j) {
      fillPattern(host[0].span(), seed + j);
      if (!cache->put(key(j), hostKv[0]))
        throw std::runtime_error("preload put failed");
    }
  }

  ~Rig() {
    for (hipEvent_t e : copied)
      (void)hipEventDestroy(e);
    (void)hipStreamDestroy(stream);
    for (HostBuffer &h : host)
      (void)hipHostUnregister(h.data());
  }
};

// ---- Get: cache -> GPU
// -------------------------------------------------------

static bool getDirect(Rig &r) {
  bool ok = true;
  for (size_t j = 0; j < kBatch; ++j)
    ok = r.cache->get(key(j), r.gpuKv[j]) && ok;
  return ok;
}

static bool getBounce(Rig &r) {
  bool ok = true;
  for (size_t j = 0; j < kBatch; ++j) {
    ok = r.cache->get(key(j), r.hostKv[0]) && ok;
    hipCheck(hipMemcpy(r.gpu[j].data(), r.host[0].data(), r.blockBytes,
                       hipMemcpyHostToDevice));
  }
  return ok;
}

// While HIP copies block j from one bounce buffer to the GPU, the FPGA fills
// the other one with block j + 1.
static bool getPipelined(Rig &r) {
  bool ok = true;
  for (size_t j = 0; j < kBatch; ++j) {
    const size_t b = j % 2;
    hipCheck(hipEventSynchronize(r.copied[b])); // block j - 2 has left host[b]
    ok = r.cache->get(key(j), r.hostKv[b]) && ok;
    hipCheck(hipMemcpyAsync(r.gpu[j].data(), r.host[b].data(), r.blockBytes,
                            hipMemcpyHostToDevice, r.stream));
    hipCheck(hipEventRecord(r.copied[b], r.stream));
  }
  hipCheck(hipStreamSynchronize(r.stream));
  return ok;
}

// ---- Put: GPU -> cache
// -------------------------------------------------------

static bool putDirect(Rig &r) {
  bool ok = true;
  for (size_t j = 0; j < kBatch; ++j)
    ok = r.cache->put(key(j), r.gpuKv[j]) && ok;
  return ok;
}

static bool putBounce(Rig &r) {
  bool ok = true;
  for (size_t j = 0; j < kBatch; ++j) {
    hipCheck(hipMemcpy(r.host[0].data(), r.gpu[j].data(), r.blockBytes,
                       hipMemcpyDeviceToHost));
    ok = r.cache->put(key(j), r.hostKv[0]) && ok;
  }
  return ok;
}

// While the FPGA reads block j from one bounce buffer, HIP copies block j + 1
// from the GPU into the other one.
static bool putPipelined(Rig &r) {
  auto stage = [&](size_t j) {
    hipCheck(hipMemcpyAsync(r.host[j % 2].data(), r.gpu[j].data(), r.blockBytes,
                            hipMemcpyDeviceToHost, r.stream));
    hipCheck(hipEventRecord(r.copied[j % 2], r.stream));
  };
  bool ok = true;
  stage(0);
  for (size_t j = 0; j < kBatch; ++j) {
    if (j + 1 < kBatch)
      stage(j + 1); // its buffer is free: put(j - 1) has returned
    hipCheck(hipEventSynchronize(r.copied[j % 2]));
    ok = r.cache->put(key(j), r.hostKv[j % 2]) && ok;
  }
  return ok;
}

// ---- Untimed correctness checks
// ----------------------------------------------

using Batch = bool (*)(Rig &);

// Both checks return what went wrong, or "".
//
// hipMemset, and hipMemcpy from pageable memory, can return before the GPU is
// done. Later HIP work waits for them but the FPGA doesn't, so the checks
// wait for the GPU before the FPGA touches the slots.

// Zeroes the GPU slots, runs the batch and checks each slot holds its key.
static std::string checkGet(Rig &r, Batch batch) {
  for (GpuBuffer &g : r.gpu)
    hipCheck(hipMemset(g.data(), 0, r.blockBytes));
  hipCheck(hipDeviceSynchronize());
  if (!batch(r))
    return "a cache operation failed";
  std::vector<std::byte> block(r.blockBytes);
  for (size_t j = 0; j < kBatch; ++j) {
    hipCheck(hipMemcpy(block.data(), r.gpu[j].data(), r.blockBytes,
                       hipMemcpyDeviceToHost));
    if (std::string err = mismatch(block, r.seed + j); !err.empty())
      return "GPU slot " + std::to_string(j) + ": " + err;
  }
  return "";
}

// Gives the GPU slots new contents, runs the batch and reads every key back.
static std::string checkPut(Rig &r, Batch batch) {
  r.seed += kBatch; // new contents, so stale data in the cache can't pass
  std::vector<std::byte> block(r.blockBytes);
  for (size_t j = 0; j < kBatch; ++j) {
    fillPattern(block, r.seed + j);
    hipCheck(hipMemcpy(r.gpu[j].data(), block.data(), r.blockBytes,
                       hipMemcpyHostToDevice));
  }
  hipCheck(hipDeviceSynchronize());
  if (!batch(r))
    return "a cache operation failed";
  for (size_t j = 0; j < kBatch; ++j) {
    if (!r.cache->get(key(j), r.hostKv[0]))
      return "reading back key " + std::to_string(key(j)) + " failed";
    if (std::string err = mismatch(r.host[0].span(), r.seed + j); !err.empty())
      return "key " + std::to_string(key(j)) + ": " + err;
  }
  return "";
}

// ---- Benchmarks
// --------------------------------------------------------------

struct Variant {
  const char *name;
  Batch batch;
  std::string (*check)(Rig &, Batch);
};

static constexpr Variant kVariants[]{
    {"Get/Direct", getDirect, checkGet},
    {"Get/Bounce", getBounce, checkGet},
    {"Get/Pipelined", getPipelined, checkGet},
    {"Put/Direct", putDirect, checkPut},
    {"Put/Bounce", putBounce, checkPut},
    {"Put/Pipelined", putPipelined, checkPut},
};

static std::unique_ptr<Rig> gRig;

// The rig for this block size, built on first use. Benchmarks run in
// registration order, so each block size builds its rig once.
static Rig &rigFor(uint32_t blockBytes) {
  if (!gRig || gRig->blockBytes != blockBytes) {
    gRig.reset(); // free the previous HBM and hugepages first
    gRig = std::make_unique<Rig>(blockBytes);
  }
  return *gRig;
}

static void run(benchmark::State &state, uint32_t blockBytes,
                const Variant &v) {
  try {
    Rig &r = rigFor(blockBytes);
    if (std::string err = v.check(r, v.batch); !err.empty()) {
      state.SkipWithError(err.c_str());
      return;
    }
    for (auto _ : state) {
      if (!v.batch(r)) {
        state.SkipWithError("a cache operation failed");
        break;
      }
    }
    state.SetBytesProcessed(
        static_cast<int64_t>(state.iterations() * kBatch * blockBytes));
  } catch (const std::exception &e) {
    state.SkipWithError(e.what());
  }
}

int main(int argc, char **argv) {
  benchmark::Initialize(&argc, argv);
  if (benchmark::ReportUnrecognizedArguments(argc, argv))
    return 1;

  for (uint32_t bs : kBlockSizes)
    for (const Variant &v : kVariants) {
      std::string name = std::string(v.name) + "/" + std::to_string(bs);
      benchmark::RegisterBenchmark(
          name.c_str(), [bs, &v](benchmark::State &st) { run(st, bs, v); })
          ->UseRealTime()
          ->Unit(benchmark::kMicrosecond);
    }

  benchmark::RunSpecifiedBenchmarks();
  benchmark::Shutdown();
  gRig.reset(); // while HIP and Coyote are still up
}
