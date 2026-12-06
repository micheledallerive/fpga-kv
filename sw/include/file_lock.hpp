#pragma once

#include <bsd/libutil.h>
#include <memory>

namespace kvcache::detail {

class FileLock {
private:
  using PidFile = std::unique_ptr<pidfh, decltype(&pidfile_remove)>;
  PidFile pidFile_;

  static inline std::string ownerLockPath(int32_t vfid, uint32_t device) {
    return "/dev/shm/kvcache_v" + std::to_string(vfid) + "_d" +
           std::to_string(device);
  }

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

} // namespace kvcache::detail
