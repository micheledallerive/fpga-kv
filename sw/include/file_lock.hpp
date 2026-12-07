#pragma once

#include <bsd/libutil.h>
#include <cerrno>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <string>
#include <sys/file.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace kvcache::detail {

inline std::string ownerLockPath(int32_t vfid, uint32_t device) {
  return "/dev/shm/kvcache_v" + std::to_string(vfid) + "_d" +
         std::to_string(device);
}

class FileLock {
private:
  using PidFile = std::unique_ptr<pidfh, decltype(&pidfile_remove)>;
  PidFile pidFile_;

  explicit FileLock(PidFile pidFile) : pidFile_{std::move(pidFile)} {}

public:
  static FileLock acquire(int32_t vfid, uint32_t device) {
    const auto path = ownerLockPath(vfid, device);
    pid_t other;
    PidFile pidfile{pidfile_open(path.c_str(), 0644, &other), &pidfile_remove};
    if (!pidfile) {
      if (errno == EEXIST)
        throw std::runtime_error("KvCache owner already running, pid " +
                                 std::to_string(other));
      throw std::system_error(errno, std::generic_category(), "pidfile_open");
    }
    return FileLock{std::move(pidfile)};
  }

  void markReady() {
    if (pidfile_write(pidFile_.get()) != 0)
      throw std::system_error(errno, std::generic_category(), "pidfile_write");
  }

  static bool ownerReady(int32_t vfid, uint32_t device) {
    const auto path = ownerLockPath(vfid, device);
    pid_t pid;
    pidfh *pfh = pidfile_open(path.c_str(), 0644, &pid);
    if (pfh != nullptr) { // nobody holds it: no owner
      pidfile_close(pfh);
      return false;
    }
    return errno == EEXIST && pid > 0;
  }
};

// Serializes KvCache operations on one vFPGA. The card has one set of command
// registers (Key, Control, Status), so no operation may start while another
// one, from any thread or process, is between its first CSR write and its
// final status.
// flock() excludes every other open file description of the lock file, so
// other KvCache objects in this or other processes, and the kernel drops it
// when the process dies. It does not exclude threads that share this object's
// descriptor: the mutex does.
class OpLock {
private:
  int fd_{-1};
  std::mutex mutex_;

public:
  OpLock(int32_t vfid, uint32_t device) {
    const auto path = ownerLockPath(vfid, device) + "_ops";
    fd_ = ::open(path.c_str(), O_RDONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd_ < 0)
      throw std::system_error(errno, std::generic_category(), "open " + path);
  }

  OpLock(const OpLock &) = delete;
  OpLock &operator=(const OpLock &) = delete;

  ~OpLock() { ::close(fd_); }

  // BasicLockable, for std::lock_guard
  void lock() {
    mutex_.lock();
    while (::flock(fd_, LOCK_EX) != 0) {
      if (errno != EINTR) {
        int err = errno;
        mutex_.unlock();
        throw std::system_error(err, std::generic_category(), "flock");
      }
    }
  }

  void unlock() {
    ::flock(fd_, LOCK_UN);
    mutex_.unlock();
  }
};

} // namespace kvcache::detail
