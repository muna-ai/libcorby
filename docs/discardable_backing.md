# Automatic discardable backing

Implemented December 9, 2026. The existing allocation API and ABI version are
unchanged. Configure only the host budget; backend selection is a system property.

On Linux, Corby loads the CUDA driver or HIP runtime dynamically and obtains one
portable pinned arena at pool creation. CUDA uses `cuMemHostAlloc`, retaining a
primary context and preserving the caller's current context. HIP uses
`hipHostMalloc`. The loader reference survives until arena teardown. There is
no GPU SDK/header requirement or CUDA/HIP link dependency in Corby. CPU-only
systems and macOS use anonymous mmap without mlock. Standalone and runtime pools
share the same selection logic.

Logical allocations reuse the existing dlmalloc arena. Free, LRU eviction,
splitting/coalescing and cross-engine reassignment do not register, unpin or
reallocate physical backing. All visible GPUs in a process can use the same
portable host region; the budget is shared rather than multiplied per GPU.
Engines must keep an access token until every CPU/GPU use completes, and must
not register or unregister individual Corby ranges.

Creation reports GPU initialization, missing-symbol and allocation errors rather
than silently using pageable backing. No visible devices selects native backing.
A failed arena release preserves the pool for retry. If unpublished backing
cannot be cleaned up after a fatal context failure, its backing, context and
loader are quarantined together; the allocation is never published. This may
leak resources until process exit rather than unload code behind live storage.

## Qualification

| Gate | Result |
| --- | --- |
| macOS runtime/client CTest | 11 passed; 2 GPU tests skipped |
| macOS Rust | 27 passed |
| Clippy, all targets, warnings denied | Passed |
| macOS ASan + UBSan, runtime disabled | 5 passed; 1 GPU test skipped |
| Linux, 2× H100 80 GB, Ubuntu 24.04, CUDA toolkit 13.2 | 16 CTest + 27 Rust passed |
| GPU library dependencies in runtime and driver-only test binaries | None |

[Modal run](https://modal.com/apps/fxnai/main/ap-E4UFdWpNdz8n3hgbQxVAQV).
[Full output, binary dependencies and uploaded source hashes](discardable_backing_results.json).
Only public-header documentation was clarified after that GPU run.

The driver-only test uses no GPU SDK headers or linked GPU libraries. Both
runtime and standalone variants copy from one protected source to independent
outputs through nonblocking streams on both H100s, verify exact bytes, protect
access lifetimes during DMA, preserve the caller's current context and reclaim
all logical allocations. The arena remains 12,648,448 bytes total for both GPUs.

The functional CUDA tests cover 127-byte, 4 KiB, 65,553-byte and 64 MiB payloads,
including 64-byte/sub-page and 64 KiB alignments, pressure during pending DMA,
freeing weak references in flight and exact transfers after storage reassignment.
The pressure fixture reserves a larger source chunk so reclaimed storage can
satisfy dlmalloc's temporary over-allocation for aligned admission; fragmented
free bytes alone do not guarantee admission.

Loader mocks cover CUDA/HIP selection, native backing with RLIMIT_MEMLOCK=0,
absent/empty/broken drivers, missing symbols, HIP versioned SONAME fallback,
legacy CUDA primary-release fallback, portable flags, context preservation,
allocation failure, teardown retry, failed context switches/restoration,
unpublished-allocation cleanup and retained loader dependencies after cleanup
failure. They verify one backing allocation across cross-engine eviction/reuse.

Historical registration/staging benchmarks now explicitly use a private native
pool for pageable controls, since public allocations are already imported. They
compile in the Linux gate; the large benchmark sweeps were not rerun here.
The touched Rust file passes rustfmt. Repository-wide `cargo fmt --check` still
reports pre-existing blank-line differences in scheduler/lease.rs and
scheduler/memory.rs; those unrelated files were left unchanged.

## Remaining scope

- HIP has mock coverage, not AMD hardware qualification.
- Systems with both usable CUDA and HIP runtimes return `COR_UNSUPPORTED` until
  one region can be safely imported into both. There is no public selector.
- NUMA placement, multiple topology-aware arenas, physical shrinking and sharing
  across processes are deferred. Portable memory does not eliminate PCIe/root
  complex, NUMA or host-bandwidth contention.
- The full GPU host budget is pinned at startup. Driver/context overhead and
  separately allocated bookkeeping are outside allocator charge counters.
- Model-engine integration and serving-load benchmarks are separate work.
  Streams remain deferred.
