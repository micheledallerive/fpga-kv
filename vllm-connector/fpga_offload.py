"""Proof of concept: the FPGA KV cache as vLLM's primary offloading tier.

One offload chunk (blocks_per_chunk GPU blocks of every layer) is one FPGA cache block. The FPGA moves a whole
chunk between its HBM and a GPU staging buffer (P2P); a Triton kernel copies between the staging buffer and vLLM's
per-layer KV pages.

  scheduler (manager): lookup = exists(pin=True), so a hit is leased (5 s by default) until the worker loads it.
                       No eviction tracking: the FPGA evicts on its own.
  worker:              one transfer thread runs the jobs in submit order, two staging slots.

Limits of this version: one KV cache group, world_size 1, no recovery if a process dies mid-transfer.
Run with kv_load_failure_policy="recompute": a lease that runs out makes the Get miss and the load fail.

    vllm serve Qwen/Qwen3-8B --kv-transfer-config '{"kv_connector": "OffloadingConnector", "kv_role": "kv_both",
      "kv_load_failure_policy": "recompute", "kv_connector_extra_config": {"spec_name": "FpgaOffloadingSpec",
      "spec_module_path": "fpga_offload", "block_size": 256, "fpga_cache_bytes": 17179869184}}'

with this folder and the folder of the kvcache Python module on PYTHONPATH.
"""
import hashlib
import queue
import threading
import time
from collections.abc import Collection

import numpy as np
import torch
from kvcache import KvCache
from vllm.platforms import current_platform
from vllm.triton_utils import tl, triton
from vllm.utils.math_utils import round_up
from vllm.v1.kv_offload.base import (
    CanonicalKVCaches,
    DevicePointers,
    LoadStoreSpec,
    LookupResult,
    OffloadingManager,
    OffloadingSpec,
    OffloadingWorker,
    OffloadKey,
    PrepareStoreOutput,
    ReqContext,
    RequestOffloadingContext,
    TransferResult,
)
from vllm.v1.kv_offload.config import OffloadingConfig
from vllm.v1.kv_offload.pointer_utils import iter_pointer_groups

NUM_SLOTS = 2  # staging buffers: the FPGA fills one while the GPU copies out of the other

# The cache the worker owns, when the scheduler runs in the same process (uni executor): the manager uses it
# instead of attaching a second handle
_owned_cache: KvCache | None = None


def fpga_key(key: OffloadKey) -> int:
    """64-bit FPGA key of a vLLM offload key (block hash + group index). Deterministic across processes."""
    return int.from_bytes(hashlib.blake2b(key, digest_size=8).digest(), "little")


class FpgaLoadStoreSpec(LoadStoreSpec):
    """FPGA keys of the chunks of one job, in the job's chunk order."""

    def __init__(self, keys: list[int]):
        self.keys = keys

    def __repr__(self) -> str:
        return f"FpgaLoadStoreSpec({self.keys})"


class FpgaOffloadingManager(OffloadingManager):
    def __init__(self, cache: KvCache):
        self.cache = cache

    def lookup(self, key: OffloadKey, req_context: ReqContext) -> LookupResult:
        return LookupResult.HIT if self.cache.exists(fpga_key(key), pin=True) else LookupResult.MISS

    def prepare_load(self, keys: Collection[OffloadKey], req_context: ReqContext) -> LoadStoreSpec:
        # The lease from lookup() protects the chunks; nothing to do in complete_load()
        return FpgaLoadStoreSpec([fpga_key(k) for k in keys])

    def prepare_store(self, keys: Collection[OffloadKey], req_context: ReqContext) -> PrepareStoreOutput:
        # Skip chunks already in the cache: a second Put moves the whole chunk again and clears its lease
        new = [k for k in keys if not self.cache.exists(fpga_key(k))]
        return PrepareStoreOutput(
            keys_to_store=new,
            store_spec=FpgaLoadStoreSpec([fpga_key(k) for k in new]),
            evicted_keys=[],
        )

    def on_new_request(self, req_context: ReqContext) -> RequestOffloadingContext:
        return RequestOffloadingContext()


@triton.jit
def _copy_kernel(src_addrs, dst_addrs, sizes, n_copies, WORDS: tl.constexpr):
    """Copy i: sizes[i] bytes (a multiple of 8) from src_addrs[i] to dst_addrs[i]."""
    pid = tl.program_id(0)
    num_progs = tl.num_programs(0)
    offsets = tl.arange(0, WORDS)
    i = pid
    while i < n_copies:
        src = tl.load(src_addrs + i).to(tl.pointer_type(tl.int64))
        dst = tl.load(dst_addrs + i).to(tl.pointer_type(tl.int64))
        words = tl.load(sizes + i) // 8
        for start in range(0, words, WORDS):
            idx = start + offsets
            mask = idx < words
            tl.store(dst + idx, tl.load(src + idx, mask=mask), mask=mask)
        i += num_progs


def _copy(src: np.ndarray, dst: np.ndarray, sizes: np.ndarray, device: torch.device) -> None:
    """Launch the copies on the current stream. src, dst: addresses (uint64); sizes: bytes."""
    n = len(src)
    if n == 0:
        return
    table = torch.from_numpy(np.stack([src.view(np.int64), dst.view(np.int64), sizes.astype(np.int64)])).to(device)
    _copy_kernel[(min(n, 1024),)](table[0], table[1], table[2], n, WORDS=1024)


class _Job:
    def __init__(self, job_id: int, load: bool, keys: list[int], chunks: list, after: torch.Event, nbytes: int):
        self.job_id = job_id
        self.load = load
        self.keys = keys
        self.chunks = chunks  # per chunk: (offsets in the staging slot, device addresses, sizes)
        self.after = after  # compute-stream point the job's GPU copies must follow
        self.nbytes = nbytes


class FpgaOffloadingWorker(OffloadingWorker):
    def __init__(self, kv_caches: CanonicalKVCaches, blocks_per_chunk: int, vfid: int, cache_bytes: int):
        assert len(kv_caches.group_data_refs) == 1, "PoC: one KV cache group"
        self.refs = kv_caches.group_data_refs[0]
        self.blocks_per_chunk = blocks_per_chunk
        self.device = kv_caches.tensors[0].tensor.device

        # Chunk layout in a staging slot, as in vLLM's CPU tier: per KV tensor, its blocks_per_chunk pages
        pages = [t.page_size_bytes for t in kv_caches.tensors]
        self.tensor_pages = np.array(pages, dtype=np.uint64)
        self.tensor_offsets = np.cumsum([0] + [p * blocks_per_chunk for p in pages], dtype=np.uint64)[:-1]
        assert all(ref.page_size_bytes % 8 == 0 for ref in self.refs)
        # FPGA block: a multiple of 64 bytes x card channels
        self.chunk_bytes = round_up(sum(pages) * blocks_per_chunk, 4096)

        self.cache = KvCache(vfid=vfid, cache_bytes=cache_bytes, block_bytes=self.chunk_bytes)
        self.staging = [torch.empty(self.chunk_bytes, dtype=torch.int8, device=self.device) for _ in range(NUM_SLOTS)]
        self.bufs = [self.cache.register_buffer(ptr=s.data_ptr(), size=self.chunk_bytes) for s in self.staging]
        self.slot_free = [torch.cuda.Event() for _ in range(NUM_SLOTS)]  # recorded after the last copy from/to a slot
        self.next_slot = 0
        self.stream = torch.cuda.Stream(self.device)

        self.queue: queue.Queue[_Job | None] = queue.Queue()
        self.cond = threading.Condition()
        self.pending: set[int] = set()  # submitted, transfer thread not done
        self.done: dict[int, tuple[torch.Event, bool, int, float]] = {}  # job -> (end event, ok, bytes, seconds)
        self.thread = threading.Thread(target=self._run, name="fpga-offload", daemon=True)
        self.thread.start()

    def _plan(self, device_ptrs: DevicePointers) -> tuple[list, int]:
        """Split a job's page copies by chunk. Returns per chunk (slot offsets, device addresses, sizes), and the
        bytes copied."""
        groups = list(iter_pointer_groups(device_ptrs, self.blocks_per_chunk))
        if not groups:
            return [], 0
        (g,) = groups
        # GPU block k of the job is page `sub` of chunk `chunk`; the first chunk may start at page g.skip
        chunk, sub = np.divmod(np.arange(g.group_size, dtype=np.uint64) + np.uint64(g.skip),
                               np.uint64(self.blocks_per_chunk))
        offs, devs, sizes = [], [], []
        for d, ref in enumerate(self.refs):
            start = g.dev_ptr_offset + d * g.group_size
            devs.append(device_ptrs.ptrs[start : start + g.group_size])
            offs.append(self.tensor_offsets[ref.tensor_idx] + sub * self.tensor_pages[ref.tensor_idx])
            sizes.append(np.full(g.group_size, ref.page_size_bytes, dtype=np.uint64))
        chunks = np.tile(chunk, len(self.refs))
        offs, devs, sizes = np.concatenate(offs), np.concatenate(devs), np.concatenate(sizes)
        plan = [(offs[m], devs[m], sizes[m]) for m in (chunks == c for c in range(g.n_chunks))]
        return plan, int(sizes.sum())

    def _submit(self, job_id: int, load: bool, spec: LoadStoreSpec, device_ptrs: DevicePointers) -> bool:
        assert isinstance(spec, FpgaLoadStoreSpec)
        chunks, nbytes = self._plan(device_ptrs)
        assert len(chunks) == len(spec.keys), f"job {job_id}: {len(chunks)} chunks, {len(spec.keys)} keys"
        # Stores read KV the model is still writing; loads write blocks that may still be zeroed
        after = torch.cuda.Event()
        after.record(current_platform.current_stream())
        with self.cond:
            self.pending.add(job_id)
        self.queue.put(_Job(job_id, load, spec.keys, chunks, after, nbytes))
        return True

    def submit_store(self, job_id: int, device_ptrs: DevicePointers, dst_spec: LoadStoreSpec) -> bool:
        return self._submit(job_id, False, dst_spec, device_ptrs)

    def submit_load(
        self, job_id: int, src_spec: LoadStoreSpec, device_ptrs: DevicePointers, expedited: bool = False
    ) -> bool:
        return self._submit(job_id, True, src_spec, device_ptrs)

    def _run(self) -> None:
        torch.cuda.set_device(self.device)
        while (job := self.queue.get()) is not None:
            t0 = time.perf_counter()
            ok = True
            with torch.cuda.stream(self.stream):
                self.stream.wait_event(job.after)
                for key, (offs, devs, sizes) in zip(job.keys, job.chunks):
                    slot = self.next_slot
                    self.next_slot = (slot + 1) % NUM_SLOTS
                    self.slot_free[slot].synchronize()  # the last copy from/to this slot is done
                    base = np.uint64(self.staging[slot].data_ptr())
                    if job.load:
                        if not self.cache.get(key, self.bufs[slot]):  # miss: lease ran out and the chunk was evicted
                            ok = False
                            break
                        _copy(base + offs, devs, sizes, self.device)
                        self.slot_free[slot].record(self.stream)
                    else:
                        _copy(devs, base + offs, sizes, self.device)
                        self.slot_free[slot].record(self.stream)
                        self.slot_free[slot].synchronize()
                        if not self.cache.put(key, self.bufs[slot]):  # every way of the set is leased
                            ok = False
                end = torch.cuda.Event()
                end.record(self.stream)
            with self.cond:
                self.done[job.job_id] = (end, ok, job.nbytes, time.perf_counter() - t0)
                self.pending.discard(job.job_id)
                self.cond.notify_all()

    def get_finished(self) -> list[TransferResult]:
        results = []
        with self.cond:
            for job_id, (end, ok, nbytes, seconds) in list(self.done.items()):
                if not end.query():
                    continue
                del self.done[job_id]
                results.append(TransferResult(job_id=job_id, success=ok, transfer_size=nbytes if ok else None,
                                              transfer_time=seconds))
        return results

    def wait(self, job_ids: set[int]) -> None:
        with self.cond:
            self.cond.wait_for(lambda: not (self.pending & job_ids))
            ends = [self.done[j][0] for j in job_ids if j in self.done]
        for end in ends:
            end.synchronize()

    def shutdown(self) -> None:
        self.queue.put(None)
        self.thread.join()


class FpgaOffloadingSpec(OffloadingSpec):
    def __init__(self, config: OffloadingConfig):
        super().__init__(config)
        assert config.parallel.world_size == 1, "PoC: one worker owns the FPGA"
        self.vfid = int(self.extra_config.get("fpga_vfid", 0))
        self.cache_bytes = int(self.extra_config["fpga_cache_bytes"])
        self._manager: FpgaOffloadingManager | None = None
        self._worker: FpgaOffloadingWorker | None = None

    def get_manager(self) -> OffloadingManager:
        # vLLM creates the worker first (in the executor), so the worker owns the cache and the manager uses it
        if self._manager is None:
            cache = _owned_cache if _owned_cache is not None else KvCache.attach(self.vfid)
            self._manager = FpgaOffloadingManager(cache)
        return self._manager

    def get_worker(self, kv_caches: CanonicalKVCaches) -> OffloadingWorker:
        global _owned_cache
        if self._worker is None:
            self._worker = FpgaOffloadingWorker(kv_caches, self.blocks_per_chunk, self.vfid, self.cache_bytes)
            _owned_cache = self._worker.cache
        return self._worker
