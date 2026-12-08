"""Correctness check of the FPGA offloading connector (fpga_offload.py) in vLLM.

Based on vLLM's own offloading test (tests/v1/kv_connector/unit/test_offloading_connector.py): run a prompt cold
(its KV is stored to the tier), wait for the store and reset the GPU prefix cache, run it again so its prefix is
loaded from the tier. vLLM compares with the cold run within 1e-2; on our MI210 setup the GPU prefix cache alone
moved first-token logprobs by up to 0.066 against the cold run (run of 7 Dec 2026). So the reference here is the run
with the prefix in the GPU prefix cache, and the check is exact: KV loaded from the FPGA must give the same tokens
and logprobs, bit for bit.

Per prompt (random tokens: PREFIX_CHUNKS whole chunks + TAIL tokens):
  gpu      second run right after the cold one: prefix from the GPU prefix cache. The reference.
  fpga     after a GPU reset: the whole prefix loaded from the FPGA.
  partial  after a GPU reset and a run of the first HALF tokens only: those come from the GPU, the rest of chunk 0
           (from block HALF/16 on) and the other chunks from the FPGA.
Prefill steps are HALF tokens (max_num_batched_tokens), so the HALF-token run computes blocks 0..HALF/16-1 in the
same step shape as the cold run; with deterministic kernels its KV is the same bytes. num_cached_tokens must equal
the prefix length in all three.

Then the concurrent case, CONCURRENT other prompts at once: many store and load jobs in flight in the transfer thread.
  1. All CONCURRENT prompts submitted together: their stores run concurrently.
  2. Each run alone: prefix from the GPU prefix cache. The references.
  3. GPU reset, then all CONCURRENT prompts submitted together with NEW unseen prompts: CONCURRENT loads in flight,
     interleaved with the NEW prompts' stores. Each stored prompt must have num_cached_tokens = prefix length.
  4. Each stored prompt run alone: its prefix comes from the GPU blocks that step 3 loaded from the FPGA. Must match
     its reference exactly. Step 3's own outputs are not compared: a batch of several requests can change the
     numerics, a run alone cannot.

kv_load_failure_policy is "fail", so a failed load fails the request instead of being recomputed unnoticed.

    PYTHONPATH=~/fpga-kv/vllm-connector:<folder with kvcache*.so> python check_fpga_offload.py
Exit code 0 only if every check passed.
"""
import sys
import time

import numpy as np
from vllm import LLM, SamplingParams, TokensPrompt
from vllm.config import KVTransferConfig

MODEL = "Qwen/Qwen3-8B"
BLOCK = 16  # GPU block, tokens
CHUNK = 256  # offload chunk = FPGA block, tokens
PREFIX_CHUNKS = 4
TAIL = 10  # tokens after the prefix; the last prompt token is always computed
HALF = 128  # partial case: tokens of chunk 0 held by the GPU
PROMPTS = 8
CONCURRENT = 16  # prompts loaded at once in the concurrent case
NEW = 8  # unseen prompts submitted with them, so stores run during the loads

greedy = SamplingParams(max_tokens=8, temperature=0.0, logprobs=5)


def wait_reset(llm: LLM) -> None:
    """Reset the GPU prefix cache. It fails while stores still hold GPU blocks; a one-token request makes the engine
    step and collect finished transfers (vLLM's test does the same)."""
    deadline = time.monotonic() + 60
    while not llm.reset_prefix_cache():
        assert time.monotonic() < deadline, "reset_prefix_cache did not succeed in 60 s: offload stuck?"
        llm.generate([TokensPrompt(prompt_token_ids=[0])], SamplingParams(max_tokens=1), use_tqdm=False)


def run(llm: LLM, tokens: list[int]):
    [out] = llm.generate([TokensPrompt(prompt_token_ids=tokens)], greedy, use_tqdm=False)
    return out


def run_all(llm: LLM, prompts: list[list[int]]):
    return llm.generate([TokensPrompt(prompt_token_ids=t) for t in prompts], greedy, use_tqdm=False)


def compare(name: str, out, ref, prefix_len: int) -> bool:
    """Whole prefix cached; if ref is given, the same tokens and the same top-5 ids and logprobs at every position."""
    problems = []
    if out.num_cached_tokens != prefix_len:
        problems.append(f"num_cached_tokens {out.num_cached_tokens}, expected {prefix_len}")
    if ref is not None:
        a, b = out.outputs[0], ref.outputs[0]
        if list(a.token_ids) != list(b.token_ids):
            problems.append(f"tokens {list(a.token_ids)} != gpu {list(b.token_ids)}")
        for pos, (lp, ref_lp) in enumerate(zip(a.logprobs, b.logprobs)):
            got = {t: p.logprob for t, p in lp.items()}
            want = {t: p.logprob for t, p in ref_lp.items()}
            if got != want:
                problems.append(f"position {pos}: top-5 {got} != gpu {want}")
                break
    print(f"  {name:8} {'ok' if not problems else 'FAIL: ' + '; '.join(problems)}", flush=True)
    return not problems


def main() -> int:
    llm = LLM(
        model=MODEL,
        block_size=BLOCK,
        max_model_len=8192,
        max_num_seqs=CONCURRENT + NEW,  # single-prompt cases submit one request at a time, so they run alone
        max_num_batched_tokens=HALF,  # prefill in HALF-token steps, see the docstring
        gpu_memory_utilization=0.5,
        attention_config={"backend": "TRITON_ATTN"},
        kv_transfer_config=KVTransferConfig(
            kv_connector="OffloadingConnector",
            kv_role="kv_both",
            kv_load_failure_policy="fail",
            kv_connector_extra_config={
                "spec_name": "FpgaOffloadingSpec",
                "spec_module_path": "fpga_offload",
                "block_size": CHUNK,
                "fpga_cache_bytes": 16 << 30,
            },
        ),
    )
    vocab = llm.get_tokenizer().vocab_size
    rng = np.random.default_rng(0)
    prefix_len = PREFIX_CHUNKS * CHUNK
    ok = True
    for i in range(PROMPTS):
        tokens = rng.integers(1000, vocab, size=prefix_len + TAIL).tolist()
        print(f"prompt {i}", flush=True)
        try:
            run(llm, tokens)  # cold: computes the prefix and stores it to the FPGA
            gpu = run(llm, tokens)
            ok &= compare("gpu", gpu, None, prefix_len)

            wait_reset(llm)
            ok &= compare("fpga", run(llm, tokens), gpu, prefix_len)

            wait_reset(llm)
            # Fewer than CHUNK tokens: stores nothing, leaves blocks 0..HALF/BLOCK-1 of the prompt in the GPU cache
            run(llm, tokens[:HALF] + rng.integers(1000, vocab, size=60).tolist())
            ok &= compare("partial", run(llm, tokens), gpu, prefix_len)
        except Exception as e:  # a failed load fails the request
            print(f"  FAIL: {type(e).__name__}: {e}", flush=True)
            ok = False

    print(f"concurrent: {CONCURRENT} loads + {NEW} stores", flush=True)
    try:
        prompts = [rng.integers(1000, vocab, size=prefix_len + TAIL).tolist() for _ in range(CONCURRENT)]
        run_all(llm, prompts)  # concurrent stores
        refs = [run(llm, t) for t in prompts]
        for ref in refs:
            ok &= compare("gpu", ref, None, prefix_len)
        wait_reset(llm)
        new = [rng.integers(1000, vocab, size=prefix_len + TAIL).tolist() for _ in range(NEW)]
        loaded = run_all(llm, prompts + new)[:CONCURRENT]
        bad = [i for i, out in enumerate(loaded) if out.num_cached_tokens != prefix_len]
        print(f"  {'loads':8} {'ok' if not bad else f'FAIL: num_cached_tokens != {prefix_len} for prompts {bad}'}",
              flush=True)
        ok &= not bad
        for t, ref in zip(prompts, refs):
            ok &= compare("loaded", run(llm, t), ref, prefix_len)
    except Exception as e:
        print(f"  FAIL: {type(e).__name__}: {e}", flush=True)
        ok = False
    print("all checks passed" if ok else "some checks FAILED", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
