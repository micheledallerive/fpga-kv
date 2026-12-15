#pragma once

#include "buffers.hpp"
#include "file_lock.hpp"
#include "kv_defs.hpp"
#include "regs.hpp"
#include <atomic>
#include <bit>
#include <cassert>
#include <coyote/cThread.hpp>
#include <map>
#include <optional>
#include <vector>
namespace kvcache::detail {

class KvQueue {
public:
  static inline constexpr size_t kSubmissionCredits = 32;

private:
  template <size_t Limit> struct CreditCounter {
    size_t credits = Limit;
    bool acquire() {
      if (credits == 0)
        return false;
      credits--;
      return true;
    }
    void release() {
      assert(credits < Limit);
      credits++;
    }
  };

  static inline constexpr size_t kCQBufferEntries = (1ULL << kCQSizeLog2);
  static inline constexpr size_t kCQBufferBytes =
      kCQBufferEntries * sizeof(KvCompletion);
  static inline constexpr size_t kSQPhaseModulo = (1ULL << kSQPhaseBits);

  CreditCounter<kSubmissionCredits> credit_{};
  int qid_;
  FileLock lock_;
  coyote::cThread *thread_;
  HostBuffer cqbuf_;

  // Completion tracking
  size_t head_{0};
  size_t expPhase_{1};
  size_t nextTag_{0};

  inline Register getRegister(QueueRegister reg) const {
    return Register{qid_, reg};
  }

  KvQueue(int qid, FileLock lock, coyote::cThread *thread)
      : qid_{qid}, lock_{std::move(lock)}, thread_{thread},
        cqbuf_{kCQBufferBytes} {
    thread_->userMap(cqbuf_.data(), cqbuf_.size(), -1, true);
    setCsr(*thread, getRegister(QueueRegister::Ctid), thread_->getCtid());
    setCsr(*thread, getRegister(QueueRegister::CqBase),
           reinterpret_cast<uintptr_t>(cqbuf_.data()));
    setCsr(*thread, getRegister(QueueRegister::CqSizeLog2), kCQSizeLog2);
  }

public:
  KvQueue(KvQueue &&other) noexcept = default;

  ~KvQueue() noexcept {
    if (cqbuf_.data() != nullptr) {
      try {
        thread_->userUnmap(cqbuf_.data());
      } catch (const std::exception &e) {
        std::cerr << "CQ unmap failed: " << e.what() << '\n';
      }
    }
  }

  template <typename... Args>
  static std::optional<KvQueue> tryAcquire(int32_t vfid, uint32_t device,
                                           int qid, Args &&...args) {
    const std::string path = queueLockPath(vfid, device, qid);
    if (FileLock::isReady(path))
      return std::nullopt;

    try {
      return KvQueue{qid, std::move(FileLock::acquire(path, true)),
                     std::forward<Args>(args)...};
    } catch (...) {
      return std::nullopt;
    }
  }

  struct SubmissionRequest {
    Command cmd;
    Key key;
    void *vaddr;
    bool pin;
  };

  std::optional<SubmissionTag> submit(SubmissionRequest request) {
    if (!credit_.acquire())
      return std::nullopt;
    const auto &[cmd, key, vaddr, pin] = request;

    RequestMetadata metadata{.pin = pin};
    metadata.tag = nextTag_++;

    setCsr(*thread_, getRegister(QueueRegister::Key), key);
    setCsr(*thread_, getRegister(QueueRegister::Addr),
           reinterpret_cast<uintptr_t>(vaddr));
    setCsr(*thread_, getRegister(QueueRegister::Metadata), metadata.encode());
    setCsr(*thread_, getRegister(QueueRegister::Cmd), cmd);
    return SubmissionTag{metadata.tag};
  }

  std::vector<KvCompletion>
  submitBatch(const std::vector<SubmissionRequest> &requests) {
    std::vector<KvCompletion> completions(requests.size());
    std::map<detail::SubmissionTag, size_t> tag_to_idx;

    size_t completed = 0;

    const auto drain = [&] {
      const auto currCompl = poll();
      for (const auto &comp : currCompl) {
        if (!tag_to_idx.contains(comp.tag))
          throw std::runtime_error(
              "Received a completion for a request that was never sent!");
        completions[tag_to_idx[comp.tag]] = comp;
        tag_to_idx.erase(comp.tag);
        ++completed;
      }
    };

    for (size_t i = 0; i < requests.size(); ++i) {
      const auto tag_opt = submit(requests[i]);
      if (!tag_opt.has_value()) {
        drain();
        --i; // retry
      } else {
        tag_to_idx[tag_opt.value()] = i;
      }
    }

    while (completed < requests.size())
      drain();

    return completions;
  }

  std::vector<KvCompletion> poll() {
    auto *cq = reinterpret_cast<KvCompletion *>(cqbuf_.data());
    std::vector<KvCompletion> completions;

    while (std::atomic_ref(cq[head_].phase).load(std::memory_order_acquire) ==
           expPhase_) {
      completions.push_back(cq[head_]);
      head_ = (head_ + 1) % kCQBufferEntries;
      if (head_ == 0)
        expPhase_ = (expPhase_ + 1) % kSQPhaseModulo;
      credit_.release();
    }
    return completions;
  }
};

} // namespace kvcache::detail
