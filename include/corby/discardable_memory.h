/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#pragma once

#include "corby/corby.h"

/*!
 @header discardable_memory.h

 @abstract Shared discardable host memory.

 @discussion A runtime owns one host arena shared by its engines and devices.
 Set `cor_runtime_options_t.host_memory_limit_bytes` to bound its allocated backing;
 zero disables the arena. Standalone contexts own separate explicitly bounded
 arenas and require no runtime. Neither discovery failure nor runtime loss
 automatically creates a standalone context.
 Backing is selected automatically during arena creation: portable pinned host
 memory on usable Linux CUDA or HIP systems, ordinary pageable mappings on
 CPU-only systems and macOS. GPU libraries are discovered and loaded at runtime; GPU SDK headers
 and link-time GPU dependencies are unnecessary. There is no backend selector.
 The entire backing region is acquired once and retained until arena destruction.
 Logical allocations split and coalesce inside it; eviction reuses already pinned
 storage without device registration. GPU initialization or pinning failures are
 reported rather than silently substituting pageable backing.

 Allocation atomically returns a weak reference and its first protected access.
 Each allocation is one contiguous virtual address range of the requested size
 and alignment; physical DRAM pages need not be contiguous. The address is
 obtained from the access token through `cor_discardable_data`.
 Corby may discard backing only while no access protects it. Later locks either
 protect the existing backing or report a miss; they never recreate lost data.
 Reclamation requires no engine callback. Eviction policy belongs to Corby.

 Access protects storage lifetime only. Initialization, content synchronization,
 cache readiness, keys and tenant isolation belong to callers. Keep an access
 alive through every CPU/GPU use, including queued work and asynchronous DMA.
 Do not separately register or unregister Corby-owned ranges: logical ranges
 can share OS pages, and the arena owns their device import for its full lifetime.
 On supported GPU systems a protected pointer is ready for asynchronous host/device
 copies. Access tokens retain storage, not GPU work: complete DMA before unlocking.
 Passing a pointer to a stream does not itself retain access.

 Handles and pointers are process-local; remote System clients are unsupported.
 Initialize `size` and `abi_version` on versioned structures. Accounting queries
 write only the caller's known prefix and report the implementation's known size.
 Consuming operations MUST be synchronized against uses of the same handle.
 Distinct handles may be used concurrently; copying a handle does not retain it.
*/

#ifdef __cplusplus
extern "C" {
#endif

#pragma region --Constants--
/*!
 @defined COR_FEATURE_DISCARDABLE_MEMORY

 @abstract Provider supports shared discardable host memory.

 @discussion Require this feature bit when attaching a context before using
 these functions. A runtime with its host arena disabled rejects that requirement.
 Socket clients do not support this process-local extension.
*/
#define COR_FEATURE_DISCARDABLE_MEMORY UINT64_C(64)

/*!
 @defined COR_LIMIT_EXCEEDED

 @abstract Request cannot fit within the configured host memory limit.

 @discussion Retrying the same request cannot succeed under the current limit,
 even if every other allocation is reclaimed.
*/
#define COR_LIMIT_EXCEEDED INT32_C(12)

/*!
 @defined COR_OUT_OF_MEMORY

 @abstract Allocator could not obtain backing or bookkeeping storage.

 @discussion Capacity under Corby's limit does not guarantee that the OS or
 memory subsystem can supply host backing.
*/
#define COR_OUT_OF_MEMORY INT32_C(13)
#pragma endregion


#pragma region --Types--
/*!
 @struct cor_discardable_ref

 @abstract Owned weak reference to a reclaimable allocation.

 @discussion Keeps allocation identity and bookkeeping alive, not its backing.
 Reclaimed references remain valid and continue to miss until freed. Corby never
 reuses a live reference's identity for another allocation. Call
 `cor_discardable_free` even after a miss. References and accesses prevent engine
 unregistration.
*/
typedef struct cor_discardable_ref cor_discardable_ref_t;

/*!
 @struct cor_discardable_access

 @abstract Owned protection for an allocation's resident backing.

 @discussion Obtained by allocation or a successful lock, and consumed by
 `cor_discardable_unlock`. While any access exists, backing cannot be reclaimed,
 moved or reused. Each successful acquisition returns a distinct owned token
 that must be unlocked exactly once. Copying its pointer does not create another
 access. Multiple accesses may coexist; they do not serialize reads or writes.
 An access remains valid even if the allocation's weak reference is freed.
*/
typedef struct cor_discardable_access cor_discardable_access_t;

/*!
 @struct cor_standalone_options

 @abstract Configuration for a standalone discardable-memory context.

 @field size
 Initialize to `sizeof(cor_standalone_options_t)`.

 @field abi_version
 Initialize to `COR_ABI_VERSION`.

 @field required_features
 Required capabilities. Only `COR_FEATURE_DISCARDABLE_MEMORY` is supported.

 @field host_memory_limit_bytes
 Nonzero ceiling for this context's backing, obtained during creation and rounded
 down to the backing provider's granularity. Includes arena bookkeeping, so not
 all of this capacity is available for payloads. Independent contexts do not
 share an arena or coordinate their combined limits.
*/
typedef struct cor_standalone_options {
    uint32_t size;
    uint32_t abi_version;
    uint64_t required_features;
    uint64_t host_memory_limit_bytes;
} cor_standalone_options_t;

/*!
 @struct cor_discardable_alloc_options

 @abstract Allocation geometry.

 @field size
 Structure size in bytes. Initialize to `sizeof(cor_discardable_alloc_options_t)`.

 @field abi_version
 Initialize to `COR_ABI_VERSION`.

 @field bytes
 Requested logical size in bytes. Must be nonzero.

 @field alignment
 Required alignment of the allocation's base address, in bytes. Must be a nonzero
 power of two.
*/
typedef struct cor_discardable_alloc_options {
    uint32_t size;
    uint32_t abi_version;
    uint64_t bytes;
    uint64_t alignment;
} cor_discardable_alloc_options_t;

/*!
 @struct cor_discardable_memory_stats

 @abstract Consistent snapshot of shared backing and allocation residency.

 @field size
 Structure size in bytes. Initialize to `sizeof(cor_discardable_memory_stats_t)`.

 @field abi_version
 Initialize to `COR_ABI_VERSION`.

 @field limit_bytes
 Configured ceiling for backing, including allocator overhead charged to the arena.

 @field committed_bytes
 Allocated backing; equals resident, free and overhead bytes. This is an allocator
 charge, not measured OS RSS or pinned bytes. Never exceeds `limit_bytes`.

 @field resident_bytes
 Sum of allocation charges still associated with live contents, including chunk
 headers and unsplittable padding. Includes backing whose weak reference was freed while an access
 still protects it. Residency here means Corby has not discarded the allocation;
 the selected provider determines physical residency and pinning.

 @field protected_bytes
 Subset of resident bytes protected by at least one access, counted once per
 allocation. Resident minus protected bytes is immediately reclaimable.

 @field free_bytes
 Sum of free chunk sizes within the arena. Fragmentation and alignment can prevent
 one contiguous allocation from using all of it. Logical reclamation returns
 space here; backing is retained until arena destruction.

 @field overhead_bytes
 Fixed arena control structures and end padding inside the backing, not
 attributed to resident or free storage. Separately allocated bookkeeping, including evicted references, is
 excluded.
*/
typedef struct cor_discardable_memory_stats {
    uint32_t size;
    uint32_t abi_version;
    uint64_t limit_bytes;
    uint64_t committed_bytes;
    uint64_t resident_bytes;
    uint64_t protected_bytes;
    uint64_t free_bytes;
    uint64_t overhead_bytes;
} cor_discardable_memory_stats_t;
#pragma endregion


#pragma region --Standalone--
/*!
 @function cor_context_create_standalone

 @abstract Create an isolated discardable-memory context without a runtime.

 @discussion Explicit opt-in. Does not discover a Corby runtime, read `CORBY_ENDPOINT`,
 publish a provider or coordinate with other contexts. Engines registered here
 support discardable memory, retirement and teardown. Compute scheduling, work
 leases and supervisor inventory are unsupported; unscheduled execution remains
 a consumer policy. Uses the same automatic backing discovery as runtime pools.
 Children retain the context's arena after context destruction.

 @param options
 Required capabilities and local backing-memory limit.

 @param result
 Required output. Receives an owned context, or NULL on failure.

 @returns `COR_OK` if created; `COR_UNSUPPORTED` for unsupported capabilities or
 an incompatible backing provider; `COR_UNAVAILABLE` if GPU initialization fails;
 `COR_OUT_OF_MEMORY` if allocation
 fails; `COR_LIMIT_EXCEEDED` if the limit cannot accommodate arena bookkeeping;
 `COR_INVALID_ARGUMENT` for invalid options or a zero limit.
*/
cor_status_t cor_context_create_standalone(
    const cor_standalone_options_t* options,
    cor_context_t** result
);
#pragma endregion


#pragma region --Allocations--
/*!
 @function cor_discardable_alloc

 @abstract Allocate discardable backing with its first access already held.

 @discussion Synchronously allocates inside the fixed arena, reclaiming unprotected
 allocations as needed. Does not wait for other engines to release accesses or for GPU work
 to finish, and does not queue admission. Mutex and bookkeeping allocation may block.
 Success atomically returns both a weak reference and one ordinary access, so
 backing is immediately usable and cannot be reclaimed until that access is
 unlocked. Initial contents are unspecified. No initialization or publication
 state is tracked. Compute weight does not specify a memory quota.

 @param engine
 Engine charged for the allocation. Must not be retired.

 @param options
 Required geometry. Initialize all fields.

 @param reference
 Required output. Receives an owned weak reference, or NULL on failure.

 @param access
 Required output. Receives the first owned access token, or NULL on failure.
 Both outputs are granted together or neither is granted. Obtain the pointer
 with `cor_discardable_data` and unlock this token exactly once, just like a
 token obtained through locking.

 @returns `COR_OK` if allocated; `COR_BUSY` if protected allocations or fragmentation
 prevent contiguous admission; `COR_LIMIT_EXCEEDED` if the allocation cannot fit even in
 an otherwise empty arena; `COR_OUT_OF_MEMORY` if backing or metadata allocation
 fails; `COR_RETIRED` if the engine is retired; `COR_UNSUPPORTED` if the feature
 is unavailable or disabled; `COR_INVALID_ARGUMENT` for invalid arguments.
*/
cor_status_t cor_discardable_alloc(
    const cor_engine_t* engine,
    const cor_discardable_alloc_options_t* options,
    cor_discardable_ref_t** reference,
    cor_discardable_access_t** access
);

/*!
 @function cor_discardable_free

 @abstract Consume a weak reference and discard its allocation when unprotected.

 @discussion Successful release consumes the reference, including an already
 reclaimed reference. Existing accesses remain valid; their backing stays
 charged to the engine until the last access is unlocked. Does not wait for
 those accesses or for GPU work. Synchronize this call against all uses of this
 reference; accessing a consumed handle is invalid.

 @param reference
 Weak reference to consume, or NULL for a successful no-op.

 @returns `COR_OK` if consumed. On failure, the reference remains owned by the
 caller and may not be discarded.
*/
cor_status_t cor_discardable_free(cor_discardable_ref_t* reference);
#pragma endregion


#pragma region --Access--
/*!
 @function cor_discardable_lock

 @abstract Protect resident backing or report a cache miss.

 @discussion Atomically races reclamation: either an access protects all of the
 backing or the call returns `COR_NOT_FOUND` without exposing any storage.
 Never waits for another access, allocates replacement backing or restores data.
 A reclaimed allocation permanently misses. Success says nothing about content
 initialization or readiness. Callers coordinate writes, reads and completion
 of asynchronous work before serving their data to other users.

 @param reference
 Live weak reference. Multiple threads may lock the same reference concurrently.

 @param access
 Required output. Receives a new owned access token, or NULL on failure.
 Unlock each successful token exactly once after all of its uses finish.

 @returns `COR_OK` if protected; `COR_NOT_FOUND` if reclaimed;
 `COR_OUT_OF_MEMORY` if access bookkeeping allocation fails;
 `COR_UNSUPPORTED` if the feature is unavailable; `COR_INVALID_ARGUMENT` for
 invalid arguments. A miss leaves the reference valid and owned by the caller.
*/
cor_status_t cor_discardable_lock(
    const cor_discardable_ref_t* reference,
    cor_discardable_access_t** access
);

/*!
 @function cor_discardable_data

 @abstract Get the contiguous host pointer protected by an access token.

 @discussion This is a local, nonallocating query that neither acquires another
 access nor contacts the runtime. The returned range contains the requested
 number of bytes at the requested alignment. Its address remains stable until
 this access is unlocked, including if the allocation's weak reference is freed.
 Keep this token alive through every use of the pointer, including queued work
 and asynchronous DMA. Calling this function does not establish content readiness.

 @param access
 Required live access token. Synchronize unlocking it against this query and
 all CPU/GPU uses that rely on its protection.

 @returns Non-NULL base address of the protected host allocation, borrowed
 until this token is unlocked. Initial contents are unspecified. Passing NULL
 or a consumed token is invalid.
*/
void* cor_discardable_data(const cor_discardable_access_t* access);

/*!
 @function cor_discardable_unlock

 @abstract Consume an access and remove its protection.

 @discussion Does not synchronize CPU work, wait for device events or defer release
 until a stream finishes. Call only after every use relying on this access has
 completed. The last unlock makes backing immediately reclaimable, or discards
 it if its weak reference was freed. Pointers borrowed through this token must
 not be used afterward, even if another access keeps the allocation resident.

 @param access
 Access to consume, or NULL for a successful no-op.

 @returns `COR_OK` if consumed. On failure, the access remains owned by the caller
 and continues to protect the backing.
*/
cor_status_t cor_discardable_unlock(cor_discardable_access_t* access);
#pragma endregion


#pragma region --Accounting--
/*!
 @function cor_context_discardable_memory_stats

 @abstract Get shared host arena statistics across all engines and devices.

 @discussion Reports one snapshot of the runtime's shared arena, or the isolated
 standalone arena. Device filters do not create separate host pools. Protected
 bytes are a subset of residency and must not be added to it when computing a total.

 @param context
 Attached context.

 @param result
 Required output. Initialize `size` and `abi_version`.

 @returns `COR_OK` if read; `COR_UNSUPPORTED` if the arena is unavailable or
 disabled; `COR_INVALID_ARGUMENT` for invalid arguments.
*/
cor_status_t cor_context_discardable_memory_stats(
    const cor_context_t* context,
    cor_discardable_memory_stats_t* result
);

/*!
 @function cor_engine_discardable_memory_usage

 @abstract Get an engine's resident and protected host allocation charges.

 @discussion Reads both values from one snapshot. Includes protected backing
 whose weak reference has been freed. Reclaimed references have no resident charge.
 Arena free space and backing overhead are reported by the context query instead.

 @param engine
 Registered engine, including a retired engine draining existing accesses.

 @param resident_bytes
 Required output for resident allocation charges.

 @param protected_bytes
 Required output for the protected subset, counted once per allocation.

 @returns `COR_OK` if read; `COR_UNSUPPORTED` if the arena is unavailable or
 disabled; `COR_INVALID_ARGUMENT` for invalid arguments.
*/
cor_status_t cor_engine_discardable_memory_usage(
    const cor_engine_t* engine,
    uint64_t* resident_bytes,
    uint64_t* protected_bytes
);
#pragma endregion

#ifdef __cplusplus
}
#endif
