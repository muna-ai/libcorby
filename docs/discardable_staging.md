# Pinned staging and reassigned backing experiment

> Historical measurements: these results predate the fixed dlmalloc arena.
> The current allocator is described and qualified in [discardable_arena.md](discardable_arena.md).

**A shared pinned backing pool works with Corby's existing allocator core.**
It can evict one engine's cache identity and reassign the same backing to another
engine without re-pinning or copying bytes. A small pinned staging ring also
works, but its extra CPU copies substantially increase latency in this experiment.

Measured December 9, 2026 (America/Los_Angeles).
[Complete Modal run](https://modal.com/apps/fxnai/main/ap-Bbml85DmXMnf3ZFwQgG3qo).
[Raw samples, environment, compiled source hashes and summaries](discardable_staging_results.json).

## Environment and method

The Modal function requested H100; the actual supplied GPU was **NVIDIA H200**,
bus `00000000:A5:00.0`. Current and maximum PCIe link queries before and throughout
execution reported **Gen5 x16**. CUDA 13.2.51, driver 620.70.06, GCC 13.3,
Ubuntu 24.04, Release CMake build. Requested resources: 8 CPU and 24 GiB memory.
The sandbox exposes synthetic CPU/NUMA/memory information, so physical NUMA
placement and host DRAM bandwidth were not established.

Every timed transfer moves exactly **4 GiB (4,294,967,296 bytes)**, matching the
attention-KV volume of 65,536 tokens at 64 KiB/token. Recurrent state is excluded.
These are transport measurements, not model TTFT or serving throughput.

The ordinary cache allocation comes from Corby's public standalone API. After
the direct-copy baseline, its CUDA registration ends and it remains pageable
throughout the staging tests. Its access token remains held so lifetime is safe.
All buffers are faulted/touched before timed transfers. For each staged
configuration, warmup clears the GPU before H2D and clears host cache storage
before D2H; a full 4 GiB comparison against an offset-dependent word pattern
catches ordering and ring-slot mistakes. Full-buffer verification also follows
the repeated pipelined trials and shared-pool DMA.

Staging uses two reusable pinned slots, one nonblocking copy stream and an event
pair per slot. H2D fills the next slot on the CPU while the GPU reads the previous
slot; a slot cannot be overwritten before its event completes. D2H initially
queues two slots, waits for the current slot, copies it into the host cache, then
queues the next device chunk into that now-free slot. Final completion includes
all CPU copies and DMA, including D2H's last CPU copy.

CPU copying uses libc `memcpy`, either one calling thread or four disjoint ranges
through persistent OpenMP workers. `OMP_WAIT_POLICY=PASSIVE` avoids spinning
workers throughout DMA waits. Ring sizes are 2 × 32 MiB and 2 × 128 MiB. No
per-chunk threads or allocations are created by the harness, although OpenMP
runtime dispatch overhead remains included. CPU preparation and pinned-buffer
creation are outside transfer timing. Each repeated cell has **three warm trials**.

## Transfer costs

Median complete host-wall latency in milliseconds; H2D means restore,
D2H means write-back. Rates use decimal GB and complete wall time, including
staging's CPU copies. Samples are sequential on the same GPU/container.

| Method | Pinned backing | CPU copy workers | H2D ms | D2H ms | H2D GB/s | D2H GB/s |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Direct, registration retained | 4 GiB | 0 | 77.46 | 81.59 | 55.45 | 52.64 |
| Serial staging, 32 MiB chunks | 64 MiB | 1 | 930.99 | 774.04 | 4.61 | 5.55 |
| Pipelined staging, 32 MiB chunks | 64 MiB | 1 | 914.48 | 906.91 | 4.70 | 4.74 |
| Serial staging, 32 MiB chunks | 64 MiB | 4 | 442.57 | 321.16 | 9.70 | 13.37 |
| Pipelined staging, 32 MiB chunks | 64 MiB | 4 | 275.39 | 256.09 | 15.60 | 16.77 |
| Pipelined staging, 128 MiB chunks | 256 MiB | 1 | 449.80 | 439.77 | 9.55 | 9.77 |
| Pipelined staging, 128 MiB chunks | 256 MiB | 4 | 286.24 | 219.72 | 15.00 | 19.55 |
| Direct after shared-pool reassignment | 4 GiB | 0 | 77.44 | 77.67 | 55.46 | 55.30 |

The strongest tested H2D ring is 2 × 32 MiB with four copy workers; D2H is
2 × 128 MiB with four workers. These are different configurations, not one
configuration achieving both minima. For the single 64 MiB ring configuration,
staging adds **197.93 ms H2D** and **174.50 ms D2H** over the direct baseline.
Compared with serial staging using the same chunk size and worker count,
pipelining reduces median H2D by 37.8% and D2H by 20.3%.

CPU scheduling and memory-copy times vary. For example, the four-worker 128 MiB
H2D samples span 263.74–363.46 ms, and D2H spans 217.04–304.85 ms. The three-trial
medians are a focused prototype measurement, not a stable performance guarantee.

### Where the time goes

| Pipelined configuration | Direction | Total wall ms | CPU-copy section wall ms | Exposed slot-wait ms | Sum of DMA event intervals ms |
| --- | --- | ---: | ---: | ---: | ---: |
| 32 MiB, 4 workers | H2D | 275.39 | 271.46 | 1.47 | 83.24 |
| 32 MiB, 4 workers | D2H | 256.09 | 253.20 | 1.04 | 83.74 |
| 128 MiB, 4 workers | H2D | 286.24 | 281.97 | 2.93 | 79.75 |
| 128 MiB, 4 workers | D2H | 219.72 | 216.65 | 2.56 | 78.27 |

DMA runs concurrently with CPU copies, so its event intervals must not be added
to CPU wall time. The CPU measurement includes memcpy, OpenMP dispatch and any
host scheduling delay; it is not a CPU-cycle profile. The ring hides most DMA
latency, but leaves CPU copying as the dominant elapsed component. Using four
workers helps substantially; increasing chunks alone does not eliminate the
cost. This localizes the problem to host staging rather than slow PCIe DMA.
It does **not** establish a hardware DRAM bandwidth ceiling. NUMA binding,
non-temporal/vectorized copy routines, CPU allocation and ring depth could change
these results; they were not swept. No inference compute or colocated engine
load was present.

One-time pinned setup (single observation): 22.21 ms for the 64 MiB ring and
80.51 ms for the 256 MiB ring, including event creation within the slot loop and
CPU initialization. Neither is incurred per request. The direct baseline's
already touched 4 GiB allocation registered in 82.97 ms on this host, illustrating
again why previous hosts' 337–895 ms registration observations are not portable.
The separate shared 4 GiB pinned backing allocation took 720.33 ms.

## Shared pinned pool: tested ownership reassignment

The allocator already accepts a **private backing-provider interface** with
allocate/release callbacks. This benchmark supplies a test-only implementation
using `cudaHostAlloc`/`cudaFreeHost` instead of changing the production `mmap`
provider. CUDA dependencies stay in the optional benchmark executable.

The test creates a pool limited to one 4 GiB backing chunk and two internal
owners representing engines A and B:

1. A allocates and protects the chunk. B's request returns Busy.
2. A releases its access but retains its weak reference.
3. B allocates. Corby evicts A's identity and reuses the same pointer/backing.
4. A's old reference returns NotFound permanently. A's resident/protected charges
   become zero; B's charges become 4 GiB each.
5. Alternate ownership and repeat A-to-B measurements five times. The provider
   allocation count stays **one** and its release count stays **zero** through
   all reassignments: no repinning or physical release occurs.
6. Perform and verify direct H2D/D2H on B's reassigned backing.

The A-to-B allocation/eviction/accounting operation takes a median **0.306 µs**,
range **0.157–0.915 µs**, in these five uncontended, hot-metadata observations.
Timing excludes the preceding unlock and following diagnostic checks. This is
not a prediction of loaded runtime, locking or large-cache-index latency. No
old data is preserved for A: reassignment discards its cached contents. New
contents still require initialization and publication before a cache hit can
serve them. Existing tests cover in-flight-DMA protection; this small provider
experiment checks held-access pressure, reassignment, stale identities and DMA
validity, not a new concurrent serving integration.

This is the user's proposed fixed-pool design, and it works. The missing piece
is who owns the registration, not a need for an engine callback on logical
cache eviction:

```text
host process / backing provider:
    allocate bounded slab
    establish its GPU import once
    keep backing and import alive together

Corby:
    allocate block to A; protect during use/DMA
    when unprotected and needed by B:
        invalidate A's old identity
        reassign backing to B; update accounting
        leave backing and registration intact

physical slab shrink or shutdown:
    ensure no block accesses/DMA remain
    end import
    release physical backing
```

Logical eviction and physical release are separate operations. The production
core already distinguishes them: fitting free chunks are reused, while some
undersized free chunks can be physically released. A provider that owns both
allocation and GPU import can safely end that import in its release callback.
A future slab provider would need to retain the entire imported slab until all
of its suballocations are safe to release; that suballocator is not built here.

For a fixed node-level pool, **reclamation means giving capacity to another
engine**, while the node's pinned RSS remains fixed. Returning memory to the OS
would instead require unregistering/freeing whole safe extents and would incur
physical-release costs. Engines can continue to use alloc/lock/unlock/free;
registration ownership belongs to pool backing, independently of an engine's
logical allocation identity. The public setup/selection of a backing provider
is not implemented by this experiment. Default allocations remain pageable,
and existing consumer-owned imports must still obey their current lifetime
rules; engines cannot assume all existing Corby pointers are already pinned.

Corby's core can stay GPU-independent, with the host process selecting a CUDA
or HIP backing provider. Production qualification must establish device/context
coverage and teardown ownership. For example, CUDA explicitly provides portable
host allocations for access across contexts; see the
[official CUDA memory API](https://docs.nvidia.com/cuda/cuda-runtime-api/cuda_runtime_api/group__CUDART__MEMORY.html).
The experiment uses one GPU and the default CUDA primary context.

## Recommendation and scope

Use the shared registered backing pool as the primary design to develop. It
matches fixed-pool inference allocators while coordinating capacity across
engines. Keep staging as a possible fallback for pageable storage or other
memory tiers, rather than requiring its extra copy for all retained KV.

No production Corby API, allocator policy, model engine or memory contract was
changed. This is an optional benchmark and provider proof, not a shipped shared
pinned allocator or a serving throughput qualification.

Run from the Corby checkout:

```sh
modal run tools/discardable_staging_modal.py
```

The existing `CORBY_BUILD_CUDA_TESTS` option builds the standalone benchmark
`corby_discardable_staging_bench`; it additionally requires OpenMP for the CPU
copy experiment. The benchmark is deliberately not registered as an automatic
CTest because it needs substantial memory and measures performance. The Modal
runner records source hashes, reports actual GPU/link identity, streams logs
in the CLI and Terminal, and writes `/tmp/corby-discardable-staging-results.json`.
