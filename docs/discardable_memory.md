# Discardable host memory

Corby owns bounded, reclaimable host backing. Engines keep cache
indexes and weak references; Corby owns admission, protection and eviction.
There are no cache keys, GPU events or GPU SDK types in this API.
Optional per-allocation discard callbacks report reclamation without controlling it. The public contract is [discardable_memory.h](../include/corby/discardable_memory.h).

## Discard callbacks

Set `on_discard` and `discard_context` in allocation options to receive one
notification if Corby evicts the allocation. Providers must advertise
`COR_FEATURE_DISCARDABLE_CALLBACKS`; requesting a callback on an older provider
returns `COR_UNSUPPORTED`. Null options and older options prefixes disable callbacks.

Backing is invalidated and can be reused before notification. Callbacks run on the
allocating thread, outside allocator locks, and must return promptly without
throwing across the C ABI. Distinct allocations can notify concurrently. Explicit
free, including final unlock after free, does not notify. Notification still runs
if a pressure allocation ultimately fails after evicting other allocations.

Keep callback state alive until `cor_discardable_free` succeeds. Free returns
`COR_BUSY` while notification is pending or running, including free from inside
that allocation's callback. Retry after notification completes. A successful free
fences all future callbacks. A callback may query or allocate through Corby, but
must not wait for an operation that needs its own callback to finish.

## Runtime-backed and standalone contexts

Configure `cor_runtime_options_t.host_memory_limit_bytes` or Rust
`RuntimeOptions::host_memory_limit_bytes` before starting a runtime. Zero,
including an older C options prefix, disables the arena. Creation obtains one
fixed backing region, rounded down to the provider's granularity, within the
configured ceiling. It is retained until arena destruction. All native clients of the runtime,
including independently statically linked model DSOs, share this one arena.
Attach with `COR_FEATURE_DISCARDABLE_MEMORY` in `required_features`. A disabled
arena rejects that requirement. System-scope clients in the hosting process
can use native dispatch; remote socket clients cannot use this pointer API.

A consumer that elects to run without a runtime calls
`cor_context_create` with `mode = COR_CONTEXT_STANDALONE` and a nonzero
`host_memory_limit_bytes`. This needs only `Corby::client`, no Rust build,
runtime, endpoint or runtime discovery. Backing discovery is automatic in both
modes. Each context owns
an isolated pool; combined limits are not coordinated. Standalone registrations
support allocation, retirement, metadata and teardown, but not work/compute
leases or supervisor inventory. The consumer chooses unscheduled execution
explicitly. Failure to attach never triggers an automatic fallback.

## Lifetime and use

Allocation size is a required argument. Pass NULL options for default alignment
suitable for `max_align_t`; supplied options with zero alignment use the same default.

Allocation atomically grants a weak reference and the first protected access.
Every successful lock grants another distinct access; lock does not copy bytes
or acquire a content mutex. A reference that misses permanently misses until
freed. Never recreate backing behind an old identity.

```c
cor_discardable_alloc_options_t options = {
    .size = sizeof(options),
    .abi_version = COR_ABI_VERSION,
    .alignment = 64
};
cor_discardable_ref_t* reference = NULL;
cor_discardable_access_t* access = NULL;
cor_status_t status = cor_discardable_alloc(engine, block_bytes, &options, &reference, &access);
if (status != COR_OK)
    return status;
void* data = cor_discardable_data(access);
/* Fill data and establish content readiness before publishing to readers. */
status = cor_discardable_unlock(access);
if (status != COR_OK)
    return status;
/* Store reference in the engine's own cache index. */

status = cor_discardable_lock(reference, &access);
if (status == COR_OK) {
    data = cor_discardable_data(access);
    /* Use contents, then finish every use before unlocking. */
    status = cor_discardable_unlock(access);
} else if (status == COR_NOT_FOUND) {
    /* Remove the stale index entry and recompute. */
}
/* Consume the reference when removing the index entry, even after a miss. */
cor_status_t cleanup_status = cor_discardable_free(reference);
```

A live access protects its entire contiguous virtual range. Freeing the weak
reference does not invalidate existing accesses. Last unlock makes backing
evictable, or discards it immediately if its reference has been freed. A pointer
borrowed from a consumed token is invalid even if another token keeps backing
resident. Tokens protect lifetime only: consumers synchronize reads/writes and
publish cached contents only after their write-back completes. Engines provide
model/version/layout/tokenizer/tenant keys; Corby does not inspect contents.

All reference and access handles retain their engine registration. Unregister
returns `COR_BUSY` until they are consumed. Context release is safe while children
remain. Retirement rejects new allocations but allows locks and cleanup.
Synchronize consumption against any other use of the same handle. Distinct
access tokens can be consumed independently on different threads.

## Automatic device backing

On Linux, pool creation probes CUDA (`libcuda.so.1`) and HIP
(`libamdhip64.so`, then supported SONAMEs `.so.7` / `.so.6`) with `dlopen`/`dlsym`.
macOS uses native backing. There are no GPU SDK headers, linked GPU libraries,
environment overrides or
public backend selectors. No library or no visible devices selects native mmap.
Broken GPU initialization, required symbols or pinning fail creation explicitly;
Corby does not hide a broken GPU setup with a pageable allocation. Systems with
both usable CUDA and HIP runtimes currently return `COR_UNSUPPORTED`; importing
one arena into both vendors is deferred.

CUDA backing is one `cuMemHostAlloc(..., CU_MEMHOSTALLOC_PORTABLE)` region. Corby
retains device zero's primary context and restores the caller's current context
after allocation/release. It never resets a device or owns a private context.
HIP uses `hipHostMalloc(..., hipHostMallocPortable)` without deprecated HIP
context-management APIs. Library references and CUDA primary-context ownership
last through arena destruction. Native CPU backing uses anonymous mmap, without
mlock. The entire GPU capacity is pinned at creation, so startup pays allocation
and page-locking costs once. The configured budget must fit available host RAM.

All visible GPUs in one process can transfer to/from the same portable arena;
the host budget is not multiplied by GPU count. Engine device IDs do not create
host pools. NUMA-aware placement, physical shrinking and cross-process sharing
are deferred. Different standalone contexts have separate budgets and backing.

```text
access = cor_discardable_lock(reference)
copy_async(cor_discardable_data(access), device_pages, copy_stream)
wait_for_copy_completion()
cor_discardable_unlock(access)
```

Never register/unregister individual Corby ranges. Adjacent logical allocations
can share an OS page; the arena owns their import throughout reuse and eviction.
Access tokens protect against logical reuse, not incomplete DMA. Error and
cancellation paths must drain every GPU use before consuming the access.

## Policy and accounting

The shared allocator core is C11, compiled into the Rust runtime and the C++
client's standalone provider. One mutex serializes allocation, protection and
LRU metadata. Corby owns allocation identities and per-engine charges; the
vendored **dlmalloc 2.8.6 mspace** owns chunk splitting, alignment, free lists
and coalescing. All dlmalloc symbols have internal linkage; this does not replace
the process allocator. `mmap`, `morecore`, locks and OS growth are disabled inside
dlmalloc. It can allocate only inside the one caller-supplied backing region.
See [the vendored source record](../third_party/dlmalloc/README.md).

On allocation Corby first tries the arena, then evicts unprotected allocations
in LRU order until a contiguous allocation succeeds or no candidates remain.
LRU recency is the last transition to zero accesses. An eviction permanently
invalidates that weak identity; the space can immediately be split or assigned
to a different engine. Protected allocations never move. The backing provider
is called once at pool creation and once at successful teardown, never on
logical free, eviction, splitting, coalescing or cross-engine reassignment.

No engine callback, scheduler lease or compute weight controls memory admission.
Discard notifications report the result after the allocator mutex is released.
Protected pressure or fragmentation returns `COR_BUSY` without waiting for users
or GPU completion; mutex acquisition and external handle allocation can block.
A request that cannot fit into an empty arena, including alignment and allocator
requirements, returns `COR_LIMIT_EXCEEDED` without evicting anything. Backing
allocation failure occurs during pool creation; metadata allocation can still
fail later. An unsuccessful admission can have evicted earlier candidates.
There is no compaction around protected allocations.

`committed = resident + free + overhead <= limit`. Committed backing is fixed
for the arena lifetime. Overhead is the allocator control structure and end
padding inside that region. Resident charges use occupied dlmalloc chunk sizes,
including chunk headers and any unsplittable remainder. Alignment prefixes and
split remainders are available to other allocations rather than charged as whole
OS pages. Protected bytes are a subset of residency, counted once regardless of
access count. Free bytes are the sum of unused chunk sizes, not a guarantee that
one allocation can consume them all. Separately allocated handles, including
stale weak references, are excluded from the backing limit and must be freed.

Creation fails if the rounded capacity cannot hold allocator bookkeeping.
Destruction releases the entire region only after all owners drain. A failed
backing release preserves the arena and accounting for a retry. Detected
dlmalloc errors return `COR_INTERNAL` and poison that arena rather than calling
`abort`; this is fault containment, not recovery from arbitrary memory corruption.

These counters describe allocator ownership, not measured RSS, driver overhead
or an independent physical pinning budget. Native backing is pageable and lazy;
GPU backing pins the complete arena at creation. `resident` means Corby has not
discarded logical contents, while `committed` includes idle arena capacity.

## Validation scope

CPU tests cover shared native and standalone pools, independent model DSOs, LRU
eviction, all-protected admission, concurrent readers and lock/eviction races,
reference/access/context lifetimes, retirement, ABI prefixes, accounting and
injected backing failures. Arena tests exercise varied sizes/alignment, bounded
allocation, concurrent initialization, coalescing and detected-fault containment.
Socket tests verify explicit rejection. Sanitizer coverage is available with the
runtime disabled. Loader tests simulate CUDA and HIP libraries, absent hardware,
missing symbols, context preservation, allocation failure, teardown retry and
shared LRU reuse without repinning. Linux GPU gates exercise runtime/standalone
DMA and pressure while copies are pending. A driver-only test, built without
GPU headers/libraries, concurrently uses a portable arena on two H100s and
verifies exact data, access lifetimes, context preservation and shared accounting.
See [automatic backing qualification](discardable_backing.md). HIP is mock-tested;
AMD hardware qualification and model-engine integration remain separate work.
Streams are deferred.
