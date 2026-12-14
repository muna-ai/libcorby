# Fixed discardable arena

Implemented December 9, 2026. The public C/C++ allocation functions and ABI
version are unchanged. This replaces the original whole-mapping reuse allocator.

Each pool obtains one contiguous backing region at creation, within its configured
limit, and retains it until destruction. dlmalloc 2.8.6 mspaces suballocate
variable-size aligned ranges, split free chunks and coalesce adjacent frees.
Corby owns weak identities, access counts, per-engine charges and shared LRU
policy. Eviction/free changes logical ownership without releasing backing.
Arena creation can fail for limits too small to hold allocator bookkeeping.

**Historical qualification:** the following describes the initial arena provider.
Automatic GPU backing is now implemented; see [the current contract](discardable_memory.md)
and [new qualification](discardable_backing.md).

The native provider uses ordinary pageable anonymous mmap. Corby does not depend
on CUDA/HIP or pin memory. A private backing provider can import the entire arena
once and release that import at teardown; logical allocations never call it.
The public allocation API does not yet expose that provider selection, and no
model engine integration is included in this change. Physical shrinking/NUMA
policy remain deferred. The arena mutex remains the synchronization boundary.

The dlmalloc translation unit has internal symbols and cannot obtain more memory
through mmap/morecore or replace process malloc. Detected allocator errors return
`COR_INTERNAL` and quarantine the arena instead of aborting the hosting process.
Arbitrary memory corruption is not recoverable by this mechanism.

Accounting includes occupied chunk sizes and in-arena bookkeeping:
`committed = resident + free + overhead <= limit`. Protected is a subset of
resident. Free bytes may be fragmented. Metadata for handles is separately
allocated and excluded from the configured backing limit.

## Qualification

| Gate | Result |
| --- | --- |
| macOS native/runtime CTest | 10/10 passed |
| macOS Rust tests | 27/27 passed |
| Clippy, all targets, warnings denied | Passed |
| macOS ASan + UBSan, runtime disabled | 4/4 passed |
| Modal H100 80 GB, Ubuntu 24.04, CUDA 13.2 | 13/13 native + 27/27 Rust passed |

The H100 [run](https://modal.com/apps/fxnai/main/ap-Kf9hoXU1T00PpTV8QYc5Ri)
and [full results/source hashes](discardable_arena_results.json) record the GPU
qualification. Subsequent documentation/formatting changes and an additional CPU
assertion that oversized admission preserves existing contents do not alter the
qualified allocator behavior.

CPU tests cover split/coalesce reuse, protected fragmentation, LRU order,
cross-engine accounting, impossible admission without eviction, access/reference
lifetimes, concurrent lock/eviction races, independent statically linked clients,
backing failures, ABI prefixes and retirement. The arena stress runs 32,768
mixed-size/alignment replacement operations across eight independently created
arenas, also exercising concurrent dlmalloc initialization. ASan/UBSan pass.

The new pinned-provider GPU test creates one 48 MiB arena, then:

1. Allocates two protected 20 MiB ranges for different engines; another 20 MiB
   request correctly returns `COR_BUSY`.
2. Verifies exact H2D/D2H bytes.
3. Unlocks A, reassigns its storage to another engine as 8 MiB + 11 MiB ranges,
   and checks that A's old identity permanently misses.
4. Frees those ranges, allocates 19 MiB from their coalesced space, and verifies
   DMA again. It also verifies DMA for a 127-byte logical allocation.
5. Confirms exactly one backing allocation and no release during the entire
   sequence, balanced accounting after logical cleanup, and one release at teardown.

Existing standalone/runtime GPU tests also pass exact DMA and pressure during
pending asynchronous work, with imports released before their protecting access.
Those tests request OS-page alignment to avoid independently registering
allocations that share a page; the arena-wide import test supports sub-page
logical allocations without overlapping registrations.

This is allocator/DMA qualification, not a new serving-throughput benchmark.
The earlier 4 GiB and staging-ring numbers remain historical measurements.
