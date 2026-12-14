# Compatibility boundaries

The stable predictor contract is the `cor_*` C API. Predictors statically link
`Corby::client`; hosts start a Rust `Runtime` independently. A runtime-backed client contains
transport and local handles, never scheduling state or policy. An explicitly
created standalone context owns only an isolated discardable-memory arena. Updating the
host updates scheduling for existing compatible predictors after host restart.
Live replacement of a provider with outstanding objects is unsupported.

## C and direct dispatch

C scalar widths, calling conventions, exported API names and existing field
offsets are fixed within ABI major 1. Public structs begin with size and ABI
major. Original minimum prefixes remain accepted; additions must be appended,
read only when fully covered, and given explicit defaults when absent. Required
features are negotiated at context attachment. Unknown required features,
capability/reserved bits or ABI majors fail closed. Snapshot writes never exceed
the caller's size, and report the runtime's known size. Callers reinitialize
size before reusing an older short snapshot buffer.

Context modes are Standalone (0), Process (1), and System (2). A zero-initialized
mode field selects Standalone; its backing limit must be nonzero.
The mode and standalone backing limit are appended fields; missing fields default
to Process and zero. Process discovery never consults `CORBY_ENDPOINT`; only
System mode uses an endpoint or that environment variable. The client selects
transport locally and sends the frozen 16-byte feature prefix to the native
provider, so provider dispatch layout and existing runtimes do not change.
Standalone is private memory-only creation through the same public function,
not a fallback after failed attachment.

`dispatch.h` is an immutable native C table shared only within one process.
Its original required prefix ends at lease_release; optional entries may be
appended, never reordered. New stubs must preserve that minimum and negotiate
features before accessing additional entries. All pointed-to code stays loaded
for the host process's lifetime. Only the provider interprets backend handles.

The process rendezvous is `/tmp/corby-<uid>/process-<pid>.provider`, beneath a
0700 owned directory. An owned 0600 file is exclusively flocked for the runtime
lifetime and contains `CORBY1 <pid> <hex-table-address>`. Clients verify owner,
mode, regular-file identity, owning PID, a live exclusive lock and the table's
ABI/size. A stale file without a live lock returns Unavailable before dereference.
Pointers in this file are deliberately process-local, never used for IPC. A
runtime removes only its own publication/socket identity. The Rust singleton
and OS lock reject duplicate owners, including separately linked providers.

Client implementation symbols are hidden in predictor DSOs so RTLD_GLOBAL does
not interpose one stub over another. The backend's C dispatch callbacks are not
exported under predictor `cor_*` names. The optional host library exports only
its distinct `cor_runtime_*` startup/lifecycle interface.

## IPC

The System transport uses the separate versioned message protocol, with no C,
Rust, pthread or STL object layout on the wire. The host owns all handles and
maps session-local IDs to backend objects. Supervisor registration IDs refer to
the runtime incarnation, are not pointers, and do not retain registrations.
A stale ID returns NotFound. Different incarnations never share sessions.

Same-user socket credentials and unpredictable session tokens authenticate
connections. One control connection carries asynchronous yield, acquisition and memory notifications;
RPCs have independent streams so a pending acquire never obstructs cancel or
release. Current limits are 64 KiB per frame, 4096 engines/devices per group,
4096-byte UTF-8 labels, and 128 concurrent server connections (including control
connections). IPC request/reply connection setup is not performance tuned.

Do not reclaim permission when a client connection closes. Cancel waits; retain
uncertain holders and their demand until external fencing and GPU cleanup.
The current implementation quarantines those registrations until runtime/worker
group restart. Runtime shutdown retires admission, reports Busy while any engine
remains, and never revokes a held lease. A missing runtime never becomes a
per-predictor fallback or an inactive lease.

## Ownership and execution

A successful consuming call destroys its handle; Busy leaves it valid. NULL
teardown is allowed. Other pointers must be valid, aligned and cover the stated
sizes. Synchronize destruction with every use of that handle. Cancellation may
race acquire; work_end may not. Multiple work scopes per engine are supported,
but only one acquisition or lease may be outstanding per resource domain. Rust frontend lifetimes
prevent normal work/lease parent destruction; C/C++ callers obey this explicitly.

Releasing compute permission means every associated device stream has drained.
Releasing memory permission means backing allocation calls have finished. Corby cannot verify
this and does not depend on CUDA. TP engines acquire/release the whole group
from one coordinator rank, synchronizing ranks before release and after grant.
Do not block compute holders behind a memory lease they must help reclaim;
use memory-before-compute ordering when both resources are needed. Cooperative
capabilities are engine promises; a client that ignores yield requests can
prevent progress. No forced GPU permission reclamation is attempted.

Core mutex poisoning and panics fail closed. Panics are contained at C/RPC
boundaries; ordinary Busy, Timeout, Cancelled and Unsupported statuses are
recoverable. Allocation exhaustion/process-fatal failures are outside recovery.
Internal transport failures preserve uncertain ownership. If the runtime dies,
clients must stop new GPU admission and drain; a supervisor fences old workers
before a replacement can grant permission safely.

## Optional memory/async extensions

The ABI-v1 dispatch table appends resource-specific work, extended acquisition,
acquisition query/callback and reclamation operations after the frozen original
prefix. Slot size and negotiated feature bits are both checked before access.
Existing compute calls and original size prefixes remain supported. The v1
waiting/holding/grant/time snapshots retain compute semantics; memory state
is reported through its own lease/progress APIs. New flags
or intents that are not understood are rejected, not silently downgraded.

A pending lease is not permission; cancellation and deadline expiry cannot
revoke a granted lease. Successful release fences queued callbacks, while an
executing callback makes consuming release busy. All callbacks execute outside
scheduler locks and must return promptly. Reclamation recipients own opaque
tickets until completion even after requester cancellation; round IDs and
participant sets remain private. See [memory coordination](memory.md).

## Discardable host memory

Feature bit 64 and seven appended dispatch slots add the reference/access API
in `discardable_memory.h`. They are native-only: socket handshakes mask the
feature out and reject clients requiring it. The runtime's appended
`host_memory_limit_bytes` option defaults to zero for old option prefixes,
disabling the arena. Requiring the feature against a disabled arena fails.
The frozen compute prefix and existing memory-lease slots retain their offsets.
The public allocation function takes bytes separately and accepts NULL options.
The static client normalizes these into a provider request with the original
24-byte geometry prefix, preserving the dispatch-slot ABI. Optional callback and
context fields follow that prefix and are read only when covered by size. Feature
bit 128 (`COR_FEATURE_DISCARDABLE_CALLBACKS`) gates their use; older providers
reject callback requests at the client boundary. Both native-only feature bits
are masked out of socket handshakes.

Each allocation has one owned weak reference and independently owned access
tokens. Consuming one token does not release another token's protection.
Freeing a weak reference never invalidates outstanding accesses; they also retain
the engine registration and pool. Successful engine unregister requires every
reference and access to be consumed, including references whose backing was
evicted. Context release does not invalidate child handles.

Allocation reports `COR_LIMIT_EXCEEDED` (12) for impossible geometry under the
configured ceiling and `COR_OUT_OF_MEMORY` (13) for backing/bookkeeping failures.
Both outputs are NULL on allocation failure; a failed lock outputs NULL.
DMA must finish before the protecting token is consumed. Backing is selected
automatically at pool creation: portable pinned CUDA/HIP memory, or native mmap
without usable GPU hardware. Readiness, tenant isolation and cache indexing
remain consumer duties; individual arena ranges must not be registered or
unregistered by consumers. GPU libraries are runtime-loaded, with no public
backend selector, dispatch slot change or ABI version bump. Accounting measures
allocator charges rather than driver overhead or OS RSS.

The explicit standalone factory is exported by the static client and bypasses
runtime discovery; backing discovery is identical to runtime pools. It advertises only discardable memory and rejects work/compute leases
and supervisor inventory. It never becomes an implicit attach fallback.
