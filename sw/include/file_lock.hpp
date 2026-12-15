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

inline std::string lockPath(int32_t vfid, uint32_t device,
                            const std::string &suffix = "") {
  return "/dev/shm/kvcache_v" + std::to_string(vfid) + "_d" +
         std::to_string(device) + suffix;
}

inline std::string ownerLockPath(int32_t vfid, uint32_t device) {
  return lockPath(vfid, device);
}
inline std::string opsLockPath(int32_t vfid, uint32_t device) {
  return lockPath(vfid, device, "_ops");
}
inline std::string queueLockPath(int32_t vfid, uint32_t device, int qid) {
  return lockPath(vfid, device, "_q" + std::to_string(qid));
}

class FileLock {
private:
  using PidFile = std::unique_ptr<pidfh, decltype(&pidfile_remove)>;
  PidFile pidFile_;

  explicit FileLock(PidFile pidFile, bool ready = false)
      : pidFile_{std::move(pidFile)} {
    if (ready)
      markReady();
  }

public:
  static FileLock acquire(const std::string &path, bool ready = false) {
    pid_t other;
    PidFile pidfile{pidfile_open(path.c_str(), 0644, &other), &pidfile_remove};
    if (!pidfile) {
      if (errno == EEXIST)
        throw std::runtime_error("KvCache owner already running, pid " +
                                 std::to_string(other));
      throw std::system_error(errno, std::generic_category(), "pidfile_open");
    }
    return FileLock{std::move(pidfile), ready};
  }

  void markReady() {
    if (pidfile_write(pidFile_.get()) != 0)
      throw std::system_error(errno, std::generic_category(), "pidfile_write");
  }

  static bool isReady(const std::string &path) {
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
class Flock {
private:
  int fd_{-1};
  std::mutex mutex_;

public:
  Flock(const std::string &path) {
    fd_ = ::open(path.c_str(), O_RDONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd_ < 0)
      throw std::system_error(errno, std::generic_category(), "open " + path);
  }

  Flock(const Flock &) = delete;
  Flock &operator=(const Flock &) = delete;

  ~Flock() { ::close(fd_); }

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
