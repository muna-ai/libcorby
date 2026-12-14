/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#pragma once

#include "corby/corby.h"

/*!
 @header streams.h

 @abstract Weighted scheduling of deferred device submissions.

 @discussion Proposed API for review. These declarations have no implementation
 or dispatch entries yet; the runtime MUST NOT advertise this feature yet.
 Engines submit enqueue callbacks; Corby selects ready work before invoking them
 on managed device workers. Physical streams remain owned by Corby.
 One callback is an indivisible submission group on its selected stream, not
 exclusive GPU ownership, transactional execution, or a preemptible GPU task.
 Compute fairness uses existing engine weights and bounded outstanding work.
 Upload/download progress is coordinated separately from compute admission.
 Initial support is CUDA in the runtime's own process, with one device per engine.
 Multi-device registrations are rejected until coordinated group submission is
 available. Native pointers and callbacks never cross the System IPC transport.
 Legacy leases and stream submissions MUST share one admission authority:
 prior managed work drains before an overlapping compute lease is granted, and
 managed compute cannot bypass an overlapping held compute lease. Shared host
 reservations and device-memory growth remain separate resource domains.
*/

#ifdef __cplusplus
extern "C" {
#endif

#pragma region --Constants--
/*!
 @defined COR_FEATURE_STREAM_SUBMISSION

 @abstract Provider supports deferred device submission and completion tracking.

 @discussion Proposed feature bit. Require this bit when attaching a context
 before using these functions. It is not advertised by existing providers.
*/
#define COR_FEATURE_STREAM_SUBMISSION UINT64_C(128)

/*!
 @defined COR_DEVICE_ERROR

 @abstract A device backend operation failed.

 @discussion Proposed status extension. A device error never authorizes free-run
 fallback, device reset, or releasing storage still reachable by outstanding work.
 Uncertain completion quarantines the submission and resources until supervisor
 recovery; Corby MUST NOT signal safe retirement or permit their release early.
*/
#define COR_DEVICE_ERROR INT32_C(14)

/*!
 @defined COR_STREAM_COMPUTE

 @abstract Compute scheduling lane, governed by the engine's existing weight.
*/
#define COR_STREAM_COMPUTE UINT32_C(0)

/*!
 @defined COR_STREAM_UPLOAD

 @abstract Upload scheduling lane, allowing host-to-device work to overlap compute.

 @discussion A queue-selection hint, not a restriction on permitted operations
 or a guarantee of hardware overlap or a dedicated physical copy engine.
*/
#define COR_STREAM_UPLOAD UINT32_C(1)

/*!
 @defined COR_STREAM_DOWNLOAD

 @abstract Download scheduling lane with bounded backlog and write-back progress.

 @discussion A queue-selection hint, not a restriction on permitted operations
 or a guarantee of hardware overlap or a dedicated physical copy engine.
*/
#define COR_STREAM_DOWNLOAD UINT32_C(2)

/*!
 @defined COR_BACKEND_CUDA

 @abstract Native handle is a CUDA stream.
*/
#define COR_BACKEND_CUDA UINT32_C(1)
#pragma endregion


#pragma region --Types--
/*!
 @struct cor_submission

 @abstract Owned submission handle, also usable as a completion dependency.

 @discussion Represents queued, dispatched or retired work. Acceptance does not
 imply dispatch or GPU completion. Dependencies reference its internal state,
 independently of the lifetime of this public handle. Copying a handle does not
 retain it. Release through `cor_submission_release` after safe retirement.
 Outstanding submissions prevent their work scope from ending and their engine
 from unregistering. Synchronize consuming calls against all other handle uses.
*/
typedef struct cor_submission cor_submission_t;

/*!
 @struct cor_native_stream

 @abstract Borrowed native execution resource provided to an enqueue callback.

 @field size
 Provider's known structure size. The callback may only read covered fields.

 @field abi_version
 Provider ABI version, currently `COR_ABI_VERSION`.

 @field device_id
 Registered physical device. Its CUDA context is current on the callback worker.

 @field backend
 Native handle interpretation. Initially only `COR_BACKEND_CUDA` is supported.

 @field handle
 CUDA: cast to `cudaStream_t`. Created with non-blocking stream semantics.
 Borrowed only for this callback; MUST NOT be retained, destroyed, synchronized,
 captured, or used for launches after the callback returns. Replay of an already
 prepared executable graph is allowed; graph recording is outside this API.
*/
typedef struct cor_native_stream {
    uint32_t size;
    uint32_t abi_version;
    int32_t device_id;
    uint32_t backend;
    void* handle;
} cor_native_stream_t;

/*!
 @struct cor_submission_options

 @abstract Device, scheduling lane and prerequisites for one submission group.

 @field size
 Structure size in bytes. Initialize to `sizeof(cor_submission_options_t)`.

 @field abi_version
 Initialize to `COR_ABI_VERSION`.

 @field device_id
 Device belonging to the work's engine. Initially the engine must have one device.

 @field role
 One of `COR_STREAM_COMPUTE`, `COR_STREAM_UPLOAD`, or `COR_STREAM_DOWNLOAD`.
 Roles select coordinated lanes; they do not constrain CUDA operation kinds.

 @field dependencies
 Submission handles from the same runtime and device. The array and its handle
 values are copied on acceptance; internal dependency references are retained.
 May be `NULL` when `dependency_count` is zero. Corby cannot infer tensor hazards.

 @field dependency_count
 Number of prerequisite submissions. Every dependency must already be accepted,
 though its enqueue callback need not have run yet. No forward references.

 @field reserved
 MUST be zero.

 @field estimated_gpu_ns
 Advisory service-time estimate, excluding queue and dependency wait time.
 Zero asks Corby to estimate. Corby accounts estimated cost at admission and
 corrects it using completion timing; this hint never overrides engine weight.
*/
typedef struct cor_submission_options {
    uint32_t size;
    uint32_t abi_version;
    int32_t device_id;
    uint32_t role;
    const cor_submission_t* const* dependencies;
    uint32_t dependency_count;
    uint32_t reserved;
    uint64_t estimated_gpu_ns;
} cor_submission_options_t;

/*!
 @typedef cor_enqueue_fn

 @abstract Encode one bounded group of asynchronous device operations.

 @discussion Invoked at most once, after Corby selects this group. Runs on a
 Corby-managed device worker outside scheduler locks, with no caller-thread
 affinity. This is an ordinary host call, not a CUDA stream host function.
 All covered operations MUST use the supplied stream. The callback MUST NOT wait
 for GPU completion or other queued callbacks, enter stream capture, acquire a
 legacy compute lease, or throw across C. Thread-local library state must be
 prepared for this worker; operations cannot assume the submitting thread's state.
 Corby serializes enqueue callbacks belonging to the same engine. Commands from
 another group are not inserted within this group's sequence on its stream;
 work on other streams may still overlap.

 @param stream
 Borrowed native stream descriptor, valid only during this invocation.

 @param context
 Engine-owned state prepared before submission, kept alive through retirement.

 @returns `COR_OK` after successful enqueue, never as a claim of GPU completion.
 Return a terminal error such as `COR_DEVICE_ERROR` on failure, not `COR_PENDING`.
 Failure may follow partial enqueue: storage stays live until Corby has drained
 that work, or quarantined it when safe retirement cannot be established.
*/
typedef cor_status_t (*cor_enqueue_fn)(
    const cor_native_stream_t* stream,
    void* context
);

/*!
 @typedef cor_submission_handler_fn

 @abstract Notification that a submission has safely retired.

 @discussion Query `cor_submission_status` for its terminal outcome. Delivery
 runs outside scheduler locks, possibly inline during late registration, otherwise
 on a Corby completion worker. Return promptly; do not block or throw across C.
 Queued cancellation and dependency failure also produce retirement notifications.
 A failure with uncertain outstanding accesses is quarantined, not notified as
 safe retirement. The submission cannot be consumed from inside this callback.

 @param submission
 Borrowed submission handle, valid throughout the callback.

 @param context
 User context supplied when the handler was registered.
*/
typedef void (*cor_submission_handler_fn)(
    const cor_submission_t* submission,
    void* context
);
#pragma endregion


#pragma region --Submission--
/*!
 @function cor_stream_submit

 @abstract Submit deferred device work for scheduling by Corby.

 @discussion Returns after acceptance, without waiting for dispatch or device
 completion. Copies options and retains internal dependency/work references.
 Invokes the enqueue callback on a device worker, never inline on the submitting
 thread; dispatch may race this function's return. The caller must prepare its
 callback state first. A rejected submission never invokes its callbacks.
 Corby orders prerequisite completion and records this group's completion after
 enqueue. It MUST NOT wait on an unrecorded CUDA event. Work without explicit
 dependencies may be reordered; even submissions from one engine are not an
 implicit FIFO. Failed prerequisites suppress the dependent enqueue callback;
 their failure propagates, with cancellation producing `COR_CANCELLED`.
 Corby retains bounded outstanding work and snapshots the engine's weight at
 compute admission. Native launches cannot be reordered after dispatch starts.
 The caller MUST NOT submit while holding a legacy compute lease for this engine.

 @param work
 Live `COR_RESOURCE_COMPUTE` work scope supplying engine identity and cancellation.
 `cor_work_cancel` also cancels its undispatched submissions. Dispatched groups
 drain normally; their GPU commands are not preempted by cancellation.

 @param options
 Required initialized submission options. Unknown roles or nonzero reserved
 fields are rejected. Multi-device engines and cross-device dependencies are
 initially unsupported rather than independently admitted.

 @param enqueue
 Required callback to enqueue one bounded group on the supplied stream.

 @param context
 Borrowed engine state, valid from acceptance through safe retirement. It must
 retain launch arguments, host allocations, device storage and required scratch.

 @param result
 Owned submission handle on acceptance; `NULL` on rejection. The caller owns its
 context in either case. Corby does not invoke a destructor for this context.

 @returns `COR_OK` if accepted; `COR_BUSY` if the software queue is full;
 `COR_CANCELLED` for a cancelled work scope; `COR_RETIRED` for a retired engine;
 `COR_CONFLICT` for incompatible legacy lease ownership; `COR_UNSUPPORTED` for
 unavailable backend, transport or group support; `COR_DEVICE_ERROR` for a failed
 device lane; or `COR_INVALID_ARGUMENT` for invalid options or handles.
*/
cor_status_t cor_stream_submit(
    const cor_work_t* work,
    const cor_submission_options_t* options,
    cor_enqueue_fn enqueue,
    void* context,
    cor_submission_t** result
);

/*!
 @function cor_submission_status

 @abstract Poll for a submission's safe retirement and terminal outcome.

 @discussion Enqueue success alone is insufficient. Returns `COR_PENDING` while
 queued or executing, and while uncertain device completion is quarantined.
 Safe terminal failures are reported only after partial work has drained.
 A cancelled or failed group can safely retire without its callback being invoked.

 @param submission
 Live submission to inspect.

 @returns `COR_PENDING` until safe retirement; `COR_OK` after successful execution;
 `COR_CANCELLED` if cancelled before dispatch; or the retired failure outcome.
 Invalid arguments or loss of the coordinator do not prove retirement; on
 `COR_INVALID_ARGUMENT`, `COR_UNAVAILABLE` or `COR_INTERNAL`, preserve outstanding
 storage and follow the coordinator's failure/recovery contract.
*/
cor_status_t cor_submission_status(const cor_submission_t* submission);

/*!
 @function cor_submission_wait

 @abstract Wait for a submission to safely retire.

 @discussion CPU wait only. Does not cancel work or release a handle. MUST NOT
 be called while holding compute permission needed by this or another engine,
 or from an enqueue/completion callback whose worker must make progress.

 @param submission
 Live submission to await.

 @param timeout_ns
 Relative monotonic wait budget. Zero polls once; `COR_WAIT_FOREVER` waits
 indefinitely. A wait timeout leaves the submission queued or executing.

 @returns The safely retired outcome, or `COR_TIMEOUT` when the wait budget
 expires. `COR_TIMEOUT` alone does not establish retirement; poll status before
 reclaiming storage. Coordinator/argument errors likewise do not prove retirement.
*/
cor_status_t cor_submission_wait(
    const cor_submission_t* submission,
    uint64_t timeout_ns
);

/*!
 @function cor_submission_cancel

 @abstract Prevent dispatch of a queued submission.

 @discussion Cancellation never removes commands already sent to the device.
 Success on a queued submission guarantees its enqueue callback will not run.
 Cancelling a submission does not cancel its prerequisites. Dependents observe
 its cancelled outcome. An already retired submission keeps its original outcome.

 @param submission
 Live submission. Cancellation may race scheduling and status queries.

 @returns `COR_OK` if cancelled before dispatch or already safely retired;
 `COR_BUSY` if dispatch has started, leaving the submission to drain normally;
 or `COR_INVALID_ARGUMENT` for invalid arguments.
*/
cor_status_t cor_submission_cancel(cor_submission_t* submission);

/*!
 @function cor_submission_register_handler

 @abstract Register one safe-retirement notification for a submission.

 @discussion Exactly one handler may be registered; a second registration is
 rejected. Late registration is supported and may deliver inline. Otherwise
 delivery occurs on a completion worker outside scheduler locks. Accepted
 delivery occurs once unless a successful release suppresses a callback that
 has not started. Registration and handle destruction MUST NOT race.

 @param submission
 Live submission, including one which has already safely retired.

 @param handler
 Required retirement callback. Not called merely because enqueue has returned.

 @param context
 Borrowed context kept valid until callback delivery has finished or successful
 submission release has suppressed delivery. Separate from the enqueue context.

 @returns `COR_OK` if registered; `COR_CONFLICT` if a handler already exists;
 or `COR_INVALID_ARGUMENT` for invalid arguments.
*/
cor_status_t cor_submission_register_handler(
    cor_submission_t* submission,
    cor_submission_handler_fn handler,
    void* context
);

/*!
 @function cor_submission_release

 @abstract Release a safely retired submission handle.

 @discussion Success consumes the public handle and fences or suppresses handler
 delivery. Previously accepted dependents retain their own internal references.
 This operation never cancels or waits for outstanding GPU work. `COR_BUSY`
 preserves the handle while work is outstanding, uncertain, or its handler is
 executing. `cor_work_end` is busy until its submissions have safely retired and
 their handles are released; retiring an engine alone never releases them.

 @param submission
 Submission to consume. May be `NULL`.

 @returns `COR_OK` if released or `NULL`; `COR_BUSY` if release is unsafe;
 otherwise the handle remains valid.
*/
cor_status_t cor_submission_release(cor_submission_t* submission);
#pragma endregion

#ifdef __cplusplus
}
#endif
