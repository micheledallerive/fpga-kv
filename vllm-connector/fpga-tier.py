import time
from collections.abc import Iterable
from random import getrandbits
from typing import override

import numpy as np
from kvcache import KvCache
from vllm.v1.kv_offload.base import (
    LookupResult,
    OffloadingSpec,
    OffloadKey,
    ReqContext,
    RequestOffloadingContext,
)
from vllm.v1.kv_offload.tiering.backpressure import BackpressureDetector
from vllm.v1.kv_offload.tiering.base import JobResult, SecondaryTierManager, TransferJob


class FPGASecondaryTier(SecondaryTierManager):
    def __init__(self,
                 offloading_spec: OffloadingSpec,
                 primary_kv_view: memoryview,
                 tier_type: str,
                 vfid: int,
                 total_memory: int,
                 batched_mode: bool = True,
                 backpressure_detector: BackpressureDetector | None = None):
        super().__init__(
            offloading_spec, primary_kv_view, tier_type, backpressure_detector
        )
        self._offload_key_to_key: dict[OffloadKey, int] = {}
        self._used_keys: set[int] = set()
        print(f"block_size_bytes={self.block_size_bytes} total_memory={total_memory} batched_mode={batched_mode}", flush=True)
        self._cache: KvCache = KvCache(vfid=vfid, cache_bytes=total_memory, block_bytes=self.block_size_bytes)
        # (num_chunks, block_size_bytes) int8 -> uint8 for the binding (noconvert)
        self._primary = np.asarray(primary_kv_view).view(np.uint8)
        # One registered buffer per CPU-tier chunk; the FPGA DMAs to and from it directly
        self._bufs = [self._cache.register_buffer(self._primary[c])
                      for c in range(self._primary.shape[0])]
        self._finished: list[JobResult] = []
        self._batched_mode : bool = batched_mode

    def generate_key(self, okey: OffloadKey) -> int:
        if okey in self._offload_key_to_key:
            return self._offload_key_to_key[okey]
        val = getrandbits(64)
        while val in self._used_keys:
            val = getrandbits(64)
        self._offload_key_to_key[okey] = val
        self._used_keys.add(val)
        return val

    @override
    def lookup(self, key: OffloadKey, req_context: ReqContext) -> LookupResult:
        if key not in self._offload_key_to_key:
            return LookupResult.MISS
        kvkey = self._offload_key_to_key[key]
        ok = self._cache.exists(kvkey, pin=True)
        return LookupResult.HIT if ok else LookupResult.MISS

    @override
    def submit_store(self, job_metadata: TransferJob) -> None:
        start = time.perf_counter()
        nbytes = 0
        success = True

        if self._batched_mode:
            data = [(self.generate_key(key), chunk)
                    for key, chunk in zip(job_metadata.keys, job_metadata.chunk_ids)]
            data = [(k, c) for k, c in data if not self._cache.exists(k)]
            oks = self._cache.put_many([k for k, _ in data], [self._bufs[c] for _, c in data])
            nbytes = oks.count(True) * self.block_size_bytes
            success = all(oks)
        else:
            for key, chunk in zip(job_metadata.keys, job_metadata.chunk_ids):
                kvkey = self.generate_key(key)
                if self._cache.exists(kvkey):
                    continue
                if self._cache.put(kvkey, self._bufs[chunk]):
                    nbytes += self.block_size_bytes
                else:
                    success = False

        self._finished.append(JobResult(
            job_id=job_metadata.job_id,
            success=success,
            transfer_time=time.perf_counter() - start,
            transfer_bytes=nbytes,
        ))

    @override
    def submit_load(self, job_metadata: TransferJob) -> None:
        print(f"load job: {len(job_metadata.keys)} chunks", flush=True)
        start = time.perf_counter()

        data = [(key, self._offload_key_to_key.get(key), chunk)
                for key, chunk in zip(job_metadata.keys, job_metadata.chunk_ids)]
        data = [(key, k, c) for key, k, c in data if k is not None]

        if self._batched_mode:
            oks = self._cache.get_many([k for _, k, _ in data], [self._bufs[c] for _, _, c in data])
        else:
            oks = [self._cache.get(k, self._bufs[c]) for _, k, c in data]

        loaded = [key for (key, _, _), ok in zip(data, oks) if ok]
        success = len(loaded) == len(job_metadata.keys)
        self._finished.append(JobResult(
            job_id=job_metadata.job_id,
            success=success,
            successful_keys=None if success else loaded,
            transfer_time=time.perf_counter() - start,
            transfer_bytes=len(loaded) * self.block_size_bytes,
        ))

    @override
    def get_finished_jobs(self) -> Iterable[JobResult]:
        result = self._finished
        self._finished = []
        return result

    @override
    def on_new_request(self, req_context: ReqContext) -> RequestOffloadingContext:
        return RequestOffloadingContext()

    @override
    def drain_jobs(self) -> None:
        # synchronous: every job finished inside submit_*()
        return
