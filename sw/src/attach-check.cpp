// Manual check of KvCache::owned() and KvCache::attach().
// Run one process with "owned" and one with "attach" in two terminals, then
// type commands in each and compare what they see.
#include "buffers.hpp"
#include "kv_cache.hpp"
#include <cstdint>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>
#include <unistd.h>

using namespace kvcache;

static constexpr int32_t kVfid = 0;
// Both processes must use the same block size: attach() reads it from the
// card, the buffers here are sized with this constant
static constexpr size_t kBlockSize = 36 * 1024 * 1024;
static constexpr size_t kCacheSize = 16ULL * 1024 * 1024 * 1024;

static std::unique_ptr<KvCache> open(const std::string &mode) {
  if (mode == "owned")
    return KvCache::owned(kVfid, kCacheSize, kBlockSize);
  if (mode == "attach")
    return KvCache::attach(kVfid);
  throw std::invalid_argument("mode must be owned or attach");
}

int main(int argc, char **argv) try {
  if (argc != 2) {
    std::cerr << "usage: " << argv[0] << " owned|attach" << std::endl;
    return 1;
  }
  auto cache = open(argv[1]);
  HostBuffer in{kBlockSize, true}, out{kBlockSize, true};
  KvBuffer inKv = cache->registerBuffer(in.data(), in.size());
  KvBuffer outKv = cache->registerBuffer(out.data(), out.size());

  std::cout << std::boolalpha << argv[1] << " ready, pid " << getpid()
            << "\ncommands: put <key> <val> | get <key> | exists <key> [pin]"
               " | remove <key> | clear | quit"
            << std::endl;

  std::string line;
  while (std::cout << "> " << std::flush, std::getline(std::cin, line)) {
    std::istringstream ss{line};
    std::string cmd;
    Key key = 0;
    ss >> cmd >> key;

    if (cmd == "put") {
      // val goes in the first and last 8 bytes of the block
      uint64_t val = 0;
      ss >> val;
      std::memset(in.data(), 0, kBlockSize);
      std::memcpy(in.data(), &val, sizeof(val));
      std::memcpy(in.data() + kBlockSize - sizeof(val), &val, sizeof(val));
      std::cout << "put(" << key << ", " << val << ")=" << cache->put(key, inKv)
                << std::endl;
    } else if (cmd == "get") {
      std::memset(out.data(), 0, kBlockSize);
      bool ok = cache->get(key, outKv);
      std::cout << "get(" << key << ")=" << ok;
      if (ok) {
        uint64_t head, tail;
        std::memcpy(&head, out.data(), sizeof(head));
        std::memcpy(&tail, out.data() + kBlockSize - sizeof(tail),
                    sizeof(tail));
        std::cout << " head=" << head << " tail=" << tail;
      }
      std::cout << std::endl;
    } else if (cmd == "exists") {
      std::string pin;
      ss >> pin;
      std::cout << "exists(" << key << ")=" << cache->exists(key, pin == "pin")
                << std::endl;
    } else if (cmd == "remove") {
      std::cout << "remove(" << key << ")=" << cache->remove(key) << std::endl;
    } else if (cmd == "clear") {
      std::cout << "clear()=" << cache->clear() << std::endl;
    } else if (cmd == "quit") {
      break;
    } else if (!cmd.empty()) {
      std::cout << "unknown command: " << cmd << std::endl;
    }
  }
  return 0;
} catch (const std::exception &e) {
  std::cerr << "error: " << e.what() << std::endl;
  return 1;
}
