import numpy as np
import kvcache

BLOCK = 8 * 1024
cache = kvcache.KvCache(0, 1 << 20, BLOCK)   # vfid, cache_bytes, block_bytes

src = np.random.randint(0, 256, BLOCK, dtype=np.uint8)
cache.put(42, src)                            # any contiguous 1-D byte buffer works

dst = np.empty(BLOCK, dtype=np.uint8)
assert cache.get(42, dst)                     # False = miss
assert np.array_equal(src, dst)

print(cache.exists(42))
cache.remove(42)
print(cache.exists(42))
