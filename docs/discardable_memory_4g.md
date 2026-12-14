# 4 GiB registration and DMA benchmark

> Historical measurements: these results predate the fixed dlmalloc arena.
> The current allocator is described and qualified in [discardable_arena.md](discardable_arena.md).

A 4 GiB Corby allocation transfers at **55.2 GB/s** on a Modal H100 with a
measured PCIe **Gen5 x16** link. Registering that allocation on every use is
expensive: the complete register/H2D/unregister cycle takes **970 ms** median,
versus **77.8 ms** for the copy alone with registration retained.

Measured December 8, 2026 (America/Los_Angeles),
[complete final run](https://modal.com/apps/fxnai/main/ap-GC7RhvPbEYw59F67hz0sr6).
[Raw samples, environment, source hashes and summaries](discardable_memory_4g_results.json).
This is a transport microbenchmark, not model TTFT or a full cache implementation.

## Method and environment

- H100 80 GB HBM3, bus `00000000:1B:00.0`, CUDA toolkit 13.2.51, driver 620.70.06.
- Link queries before and throughout the benchmark report current/max Gen5 x16.
- Ubuntu 24.04, GCC 13.3, Release CMake build; Corby standalone mode uses the same
  ordinary `mmap` allocator as the shared runtime. No allocator implementation changed.
- Modal request: 8 CPU, 24 GiB container memory. The sandbox exposes 24 logical
  CPUs and synthetic memory/NUMA information; physical host DRAM capacity,
  physical CPU affinity and NUMA placement cannot be established from these readings.
- Exactly **4,294,967,296 bytes**, or 4 GiB / 4.295 decimal GB, per host/device buffer.
  This corresponds to 65,536 tokens at 64 KiB attention KV per token. The earlier
  Qwen3.6 27B 64K restore also included recurrent state and moved 4,448,911,360 bytes.
- CUDA initialization, GPU allocation, CPU preparation and verification are
  excluded from copy measurements. H2D and D2H have distinct nonblocking streams;
  directions are measured sequentially, not concurrently. Each transfer is one
  contiguous `cudaMemcpyAsync`, so this is a bulk-copy baseline, not scattered KV.
- Five trials per repeated row, after one round-trip warmup. Registration and
  unregistration use host wall time. Copy rows give CUDA-event time and also
  record enqueue-to-completion wall time. Access tokens protect the Corby storage
  until DMA finishes and registration ends.
- Warmup clears the GPU before H2D and clears the CPU buffer before D2H. Full-buffer
  comparisons verify the restored pattern. Both Corby and `cudaHostAlloc` paths
  pass, as does verification following the per-use registration trials.

## Measurements

Repeated-operation rows show median and observed range, not statistical confidence
intervals. One-time setup controls are explicitly labelled.

| Operation, 4 GiB | Trials | Median ms | Min–max ms | Payload GB/s |
| --- | ---: | ---: | ---: | ---: |
| Register already resident Corby buffer, registration-only loop | 5 | 787.99 | 771.07–856.56 | — |
| Unregister, same loop | 5 | 217.55 | 171.66–224.90 | — |
| H2D, Corby registration retained | 5 | 77.77 | 77.56–78.18 | 55.22 |
| D2H, Corby registration retained | 5 | 77.76 | 77.70–77.84 | 55.23 |
| H2D, `cudaHostAlloc` control | 5 | 77.76 | 77.74–77.97 | 55.23 |
| D2H, `cudaHostAlloc` control | 5 | 77.60 | 77.48–77.61 | 55.35 |
| Register → H2D → unregister, total wall time | 5 | 970.48 | 933.81–1,192.02 | — |
| Register → D2H → unregister, total wall time | 5 | 1,066.10 | 929.49–1,072.32 | — |

The H2D per-use cycle's component medians are 686.43 ms registration, 77.77 ms
copy wall time and 219.67 ms unregistration. D2H cycle components are 780.70 ms,
85.56 ms and 199.79 ms. Component medians do not necessarily sum to the median
of the paired total. D2H immediately following re-registration is slower than
in the persistent-registration loop; this experiment does not isolate why.

One-time controls, each measured once:

| Setup operation | ms |
| --- | ---: |
| Corby allocation returning untouched virtual memory | 0.013 |
| Register untouched Corby allocation | 1,836.35 |
| Unregister that initially untouched allocation | 363.20 |
| CPU fill after the above registration/unregistration | 1,541.79 |
| CPU first touch/fill of a separate fresh Corby pool's allocation | 1,476.11 |
| Register that CPU-prepared fresh allocation | 336.77 |
| Unregister that CPU-prepared fresh allocation | 92.35 |
| `cudaHostAlloc`, allocation and pinning | 1,313.78 |
| `cudaFreeHost` | 181.47 |

The fresh control uses a separate Corby pool so the allocator cannot return the
first pool's already resident idle chunk. First touch/fill includes writing all
4 GiB. It is an alternative preparation path: do not add its time to the
untouched-registration timing as though both were required for the same path.
The cheap Corby allocation reserves virtual backing; it does not establish that
4 GiB of physical DRAM has been faulted or pinned.

An [exploratory run on another Gen5 x16 H100](https://modal.com/apps/fxnai/main/ap-JVXiiBpiaLMuiECMHuonbd)
measured essentially identical persistent DMA (55.5 GB/s H2D, 55.2 GB/s D2H), but
509 ms resident registration and 108 ms unregistration medians. Its H2D per-use
cycle was 613 ms. Registration is substantially environment/history dependent;
these are not portable latency constants. The final run strengthens warmup
payload verification and corrects the exploratory fresh-allocation control,
which had reused resident backing; that exploratory control is excluded here.

## Comparing with PCIe headline numbers

The measured device link is Gen5, and [NVIDIA specifies Gen5 for H100](https://www.nvidia.com/en-us/data-center/h100/).
It cannot deliver PCIe Gen6 bandwidth. Furthermore, advertised aggregate
bidirectional bandwidth must not be compared directly with one H2D or D2H copy.
[PCI-SIG's 256 GB/s Gen6 x16 figure explicitly sums both directions](https://pcisig.com/blog/pcie%C2%AE-60-specification-released-members-double-bandwidth-next-generation-applications).

| Link | One-way ceiling before transaction overhead | Ideal 4 GiB copy at that ceiling |
| --- | ---: | ---: |
| Gen4 x16, including 128b/130b line coding | 31.51 GB/s | 136.3 ms |
| Gen5 x16, including 128b/130b line coding | 63.02 GB/s | 68.2 ms |
| Gen6 x16, nominal raw, before FLIT/FEC and protocol overhead | 128 GB/s | 33.6 ms |

55.2 GB/s is about **88%** of Gen5's encoded one-way ceiling. The residual gap
includes protocol/system overhead; this experiment does not assign it among
PCIe transactions, memory subsystem, topology and virtualization. It does not
establish DDR saturation. The previous 27–28 GB/s smoke run did not record its
link, so a Gen4 bottleneck there remains plausible, not proven.

Registration is different work from DMA: validating/faulting host pages,
page-locking them and establishing device DMA mappings. A 4 GiB region represents
1,048,576 base 4 KiB pages, although this test does not inspect actual huge-page
geometry or the driver's mapping granularity. PCIe link speed does not predict
registration latency. Allocation history, page geometry, NUMA, CPU scheduling,
virtualization and driver/IOMMU work were not isolated here.

## Consequences for host KV

The earlier 52–53 GB/s 64K restore used an already pinned pool, so it omitted
registration from its request path. The present 55.2 GB/s bulk-copy baseline
predicts roughly **80.6 ms** for its 4.449 GB payload, consistent with the earlier
approximately 84 ms layer-copy span. This is an extrapolation, not a rerun of
the model or a new TTFT measurement.

Importing a complete 4 GiB allocation anew for every request would introduce a
much larger CPU/driver cost than the transfer itself. Persistent registration
amortizes it, but under the current contract also requires retaining a protecting
access, preventing Corby reclamation of that storage until DMA ends and it is
unregistered. Therefore permanently protecting every retained cache allocation
would undermine reclaimability. A serving integration must deliberately choose
bounded pinned staging, amortized imports with a safe reclamation protocol, or
another measured strategy. No such engine policy is implemented by this benchmark.

## Repeatability

From the Corby checkout:

```sh
modal run tools/discardable_cuda_bench_modal.py
```

Or on a CUDA Linux machine with sufficient host/device memory:

```sh
cmake -S . -B build-cuda -DCMAKE_BUILD_TYPE=Release -DCORBY_BUILD_RUNTIME=OFF -DCORBY_BUILD_CUDA_TESTS=ON
cmake --build build-cuda --target corby_discardable_cuda_bench --parallel
./build-cuda/corby_discardable_cuda_bench
```

The benchmark target is opt-in with the existing CUDA-test flag and is deliberately
not part of automatic CTest execution because of its memory and performance scope.
Only the optional executable links cudart. The runner records source hashes,
streams full logs in the attached CLI and Terminal, monitors the negotiated link,
and writes `/tmp/corby-discardable-4g-results.json`. No new ABI or production CUDA
dependency is introduced.

## Follow-up: shared backing removes per-use registration

The [staging and shared-pool experiment](discardable_staging.md) tests a provider
that owns pinned backing for the pool lifetime. Logical eviction/reassignment
then needs no re-registration, and the existing allocator core reuses that
backing across owners. This is distinct from the consumer-owned imports discussed
above: backing-provider registration need not be tied to an engine access token.
No public provider configuration or production pinned allocator is added yet.
