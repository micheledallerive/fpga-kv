#pragma once

#include "buffers.hpp"
#include "coyote/cOps.hpp"
#include "file_lock.hpp"
#include "kv_buffer.hpp"
#include "kv_defs.hpp"
#include "kv_queue.hpp"
#include "regs.hpp"
#include <algorithm>
#include <bit>
#include <boost/preprocessor/tuple/rem.hpp>
#include <coyote/cThread.hpp>
#include <cstring>
#include <linux/mman.h>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <sys/mman.h>
#include <type_traits>
#include <unistd.h>

namespace kvcache {

class KvCache {
private:
  using Register = detail::Register;
  using GlobalRegister = detail::GlobalRegister;
  using Status = detail::Status;

  static constexpr size_t kMaxSets = kMaxCacheEntries / kAssoc;
  static_assert(kMaxSets > 0);
  static constexpr uint32_t kFpgaDevice = 0;

  std::unique_ptr<coyote::cThread> thread_;
  uint32_t blockBytes_;

  std::optional<FpgaBuffer> cacheBuffer_;

  std::shared_ptr<detail::KvBufferRegistry> registry_;
  std::optional<detail::FileLock> ownerLock_{std::nullopt};

  bool owned_;

  mutable detail::KvQueue queue_;
  mutable std::mutex mutex_;

private:
  // Throws if buf is not registered with this cache (or was moved from) or is
  // smaller than a block
  void checkBuffer(const KvBuffer &buf) const {
    auto span = buf.asSpan();
    if (!registry_->contains(span.data(), span.size()))
      throw std::invalid_argument("Unregistered buffer!");
    if (span.size_bytes() < blockBytes_)
      throw std::invalid_argument("Span must cover at least block size");
  }

  detail::KvQueue acquireQueue(int32_t vfid, uint32_t device,
                               coyote::cThread *thread) {
    for (int qid = 0; qid < kNumSQs; ++qid) {
      std::optional<detail::KvQueue> queue =
          detail::KvQueue::tryAcquire(vfid, device, qid, thread);
      if (queue.has_value())
        return std::move(queue.value());
    }
    throw std::runtime_error("Could not claim submission queue");
  }

  explicit KvCache(std::unique_ptr<coyote::cThread> thread, uint32_t blockBytes,
                   std::optional<FpgaBuffer> cacheBuffer, bool owned,
                   std::optional<detail::FileLock> ownerLock, int32_t vfid)
      : thread_{std::move(thread)}, blockBytes_{blockBytes},
        cacheBuffer_{std::move(cacheBuffer)},
        registry_{std::make_shared<detail::KvBufferRegistry>(thread_.get())},
        ownerLock_{std::move(ownerLock)}, owned_{owned},
        queue_{std::move(acquireQueue(vfid, kFpgaDevice, thread_.get()))} {
    if (owned) {
      assert(ownerLock_.has_value());
      if (!clear())
        throw std::runtime_error("KvCache clear failed");
      ownerLock_->markReady();
    }
  }

  template <typename T, typename Fn>
  std::vector<bool> doMany(const std::vector<T> &requests, Fn &&fn) const {
    std::lock_guard guard{mutex_};

    std::vector<detail::KvQueue::SubmissionRequest> submitRequests;
    submitRequests.reserve(requests.size());

    for (const T &req : requests) {
      submitRequests.emplace_back(fn(req));
    }

    std::vector<detail::KvCompletion> completions =
        queue_.submitBatch(submitRequests);
    std::vector<bool> results;
    results.reserve(requests.size());
    for (const auto &completion : completions)
      results.emplace_back(completion.status == detail::Status::Ok);
    return results;
  }

  bool doOne(const detail::KvQueue::SubmissionRequest &req) const {
    std::lock_guard guard{mutex_};

    const auto tag_opt = queue_.submit(req);
    if (!tag_opt.has_value())
      return false;

    std::vector<detail::KvCompletion> completions;
    while ((completions = queue_.poll()).empty())
      ;
    assert(completions.size() == 1);
    assert(completions[0].tag == tag_opt.value());
    return completions[0].status == detail::Status::Ok;
  }

public:
  // pinGranularity: cycles per pin tick; a lease lasts 32 ticks
  static std::unique_ptr<KvCache>
  owned(int32_t vfid, size_t cacheBytes, uint32_t blockBytes,
        uint64_t pinGranularity = kPinGranularity) {
    if (blockBytes == 0 || blockBytes % (64 * kCardChannels) != 0 ||
        blockBytes >= (1ULL << kMaxBlockBytesBits)) {
      throw std::invalid_argument("Block bytes must be > 0, a multiple of 64 * "
                                  "(card channels) and fit in " +
                                  std::to_string(kMaxBlockBytesBits) + " bits");
    }

    auto ownerLock =
        detail::FileLock::acquire(detail::ownerLockPath(vfid, kFpgaDevice));

    // Any set count works, not only powers of two
    size_t sets = std::min(cacheBytes / (blockBytes * kAssoc), kMaxSets);
    if (sets == 0)
      throw std::invalid_argument(
          "HBM cannot fit a single set, increase cacheBytes");

    auto thread =
        std::make_unique<coyote::cThread>(vfid, getpid(), kFpgaDevice);

    FpgaBuffer buffer{thread.get(), cacheBytes};

    setCsr(*thread, Register{GlobalRegister::HBMAddr},
           reinterpret_cast<uintptr_t>(buffer.data()));
    setCsr(*thread, Register{GlobalRegister::Ctid}, thread->getCtid());

    setCsr(*thread, Register{GlobalRegister::BlockBytes}, blockBytes);
    setCsr(*thread, Register{GlobalRegister::NumSets}, sets);

    setCsr(*thread, Register{GlobalRegister::PinGranularity}, pinGranularity);

    // new: make_unique cannot reach the private constructor
    return std::unique_ptr<KvCache>{new KvCache{std::move(thread), blockBytes,
                                                std::move(buffer), true,
                                                std::move(ownerLock), vfid}};
  }

  static std::unique_ptr<KvCache>
  attach(int32_t vfid, std::optional<uint32_t> blockBytesOpt = std::nullopt) {
    if (!detail::FileLock::isReady(detail::ownerLockPath(vfid, kFpgaDevice))) {
      throw std::runtime_error("There is no ready KvCache owner");
    }

    auto thread =
        std::make_unique<coyote::cThread>(vfid, getpid(), kFpgaDevice);
    uint32_t blockBytes = blockBytesOpt.value_or(
        detail::getCsr(*thread, Register{GlobalRegister::BlockBytes}));

    return std::unique_ptr<KvCache>{new KvCache{std::move(thread), blockBytes,
                                                std::nullopt, false,
                                                std::nullopt, vfid}};
  }

  KvCache(const KvCache &) = delete;
  KvCache &operator=(const KvCache &) = delete;
  // Not movable: owned() and attach() hand out a std::unique_ptr
  KvCache(KvCache &&) = delete;
  KvCache &operator=(KvCache &&) = delete;

  ~KvCache() { registry_->close(); }

  KvBuffer registerBuffer(void *ptr, size_t size) {
    if (size == 0)
      throw std::invalid_argument("Cannot register a 0-size buffer");
    return KvBuffer{registry_, ptr, size};
  }

  struct GetRequest {
    Key key;
    const KvBuffer *buffer;
    bool pin;
  };

  std::vector<bool> get_many(const std::vector<GetRequest> &requests) {
    for (const auto &req : requests)
      checkBuffer(*req.buffer);
    return doMany(
        requests,
        [](const GetRequest &req) -> detail::KvQueue::SubmissionRequest {
          return {.cmd = detail::Command::Get,
                  .key = req.key,
                  .vaddr = req.buffer->asSpan().data(),
                  .pin = req.pin};
        });
  }

  bool get(const Key key, const KvBuffer &buffer) {
    checkBuffer(buffer);
    return doOne(detail::KvQueue::SubmissionRequest{
        detail::Command::Get, key, buffer.asSpan().data(), false});
  }

  struct PutRequest {
    Key key;
    const KvBuffer *buffer;
  };
  std::vector<bool> put_many(const std::vector<PutRequest> &requests) {
    for (const auto &req : requests)
      checkBuffer(*req.buffer);
    return doMany(
        requests,
        [](const PutRequest &req) -> detail::KvQueue::SubmissionRequest {
          return {.cmd = detail::Command::Put,
                  .key = req.key,
                  .vaddr = req.buffer->asSpan().data(),
                  .pin = false};
        });
  }
  bool put(const Key key, const KvBuffer &buffer) {
    checkBuffer(buffer);
    return doOne(detail::KvQueue::SubmissionRequest{
        detail::Command::Put, key, buffer.asSpan().data(), false});
  }

  bool exists(const Key key, bool pin = false) {
    return doOne(detail::KvQueue::SubmissionRequest{detail::Command::Exists,
                                                    key, nullptr, pin});
  }
  bool remove(const Key key) {
    return doOne(detail::KvQueue::SubmissionRequest{detail::Command::Remove,
                                                    key, nullptr, false});
  }

  bool clear() const {
    std::lock_guard guard{mutex_};

    if (!owned_)
      throw std::invalid_argument(
          "Clear cannot be called on a non-owner KvCache");

    detail::setCsr(*thread_, Register{GlobalRegister::AdminCommand},
                   detail::AdminOperation::Clear);

    detail::Status status;
    while ((status = static_cast<detail::Status>(detail::getCsr(
                *thread_, Register{GlobalRegister::AdminStatus}))) ==
           detail::Status::Busy)
      ;

    return status == detail::Status::Ok;
  }
};

} // namespace kvcache
