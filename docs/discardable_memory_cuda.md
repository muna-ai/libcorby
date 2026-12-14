# Linux CUDA qualification

The ordinary `mmap` backing passed real CUDA registration and DMA tests on a
Modal NVIDIA H100 80GB HBM3 on December 8, 2026 (America/Los_Angeles).
[Modal run and complete logs](https://modal.com/apps/fxnai/main/ap-5BvSEKgl0SxYsHYjkDxrJl).
No allocator or runtime fixes were needed after moving from macOS to Linux.

## Environment and repeatability

- Ubuntu 24.04 container, glibc 2.39; Modal reports Linux 4.19.0-gvisor x86_64.
- NVIDIA driver 620.70.06, CUDA runtime/toolkit 13.2 (nvcc 13.2.51).
- GCC 13.3, Rust 1.85, RelWithDebInfo CMake build.
- `cudaDevAttrHostRegisterSupported=1` and
  `cudaDevAttrPageableMemoryAccessUsesHostPageTables=0`, exercising registration
  on a device that does not use the host-page-table path.

Run from the Corby checkout:

```sh
modal run tools/discardable_cuda_modal.py
```

The runner uploads a source-only snapshot, records SHA256 hashes of the tested
files, streams complete logs, and writes `corby-discardable-gpu-results.json`
under the local temporary directory. It builds with
`CORBY_BUILD_RUNTIME=ON` and `CORBY_BUILD_CUDA_TESTS=ON`, runs verbose CTest and
then the full Rust suite. To use an existing CUDA/Linux environment directly:

```sh
cmake -S . -B build-cuda -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCORBY_BUILD_RUNTIME=ON -DCORBY_BUILD_CUDA_TESTS=ON
cmake --build build-cuda --parallel
ctest --test-dir build-cuda --output-on-failure --verbose
cargo test --offline --locked
```

CUDA tests are off by default. Only the optional test executables link cudart;
`Corby::client` and the Rust runtime retain their backend-independent dependencies.

## Correctness results

All **11 native tests** and **27 Rust tests** passed. The native suite includes
two CUDA tests, one for standalone contexts and one for runtime-backed contexts.
Each CUDA test covers four allocation geometries and repeats each round trip
after the source chunk is reclaimed and re-registered: 16 verified round trips
across both modes. Every round trip compares the complete payload byte-for-byte.

| Logical bytes | Alignment | Release source weak reference during pending DMA | Standalone | Shared runtime |
| ---: | ---: | :---: | :---: | :---: |
| 127 | 64 | No | Pass | Pass |
| 4,096 | 1 | Yes | Pass | Pass |
| 65,553 | 65,536 | No | Pass | Pass |
| 67,108,864 | 1 | Yes | Pass | Pass |

The gate exercises these boundaries:

1. Allocate ordinary Corby storage, acquire a second independent access and
   register source/destination with `cudaHostRegister`.
2. Queue H2D and D2H on distinct nonblocking streams. An event establishes the
   H2D-to-D2H dependency. A host callback gates the first stream so pending DMA
   is deterministic; it calls no CUDA APIs.
3. While copies are pending, consume the first source access and, in two cases,
   its weak reference. The second access preserves backing and engine lifetime.
   Engine unregister returns Busy, and another engine cannot allocate because
   both arena chunks are protected. The completion event remains pending.
4. Release the gate, await the final event, and verify source and destination
   bytes. Unregister both host ranges before releasing their protecting accesses.
5. Allocate from the second engine under the same tight two-chunk budget. The
   former source chunk becomes available. A surviving old weak reference now
   misses permanently. Register the replacement and verify another exact round
   trip, then check zero resident/protected charges and clean engine/domain teardown.

The same Linux run also passed the pre-existing C/C++ APIs, independent static
client DSOs, Unix-socket worker, core lifetime/accounting and concurrent CPU tests.
The ordinary CPU standalone test separately allocates with `RLIMIT_MEMLOCK=0`.

## Observed costs

These are individual correctness-run observations, not a calibrated performance
comparison. CUDA initialization and CPU payload preparation precede the measured
registration calls. Both host payloads have been touched. Registration and
unregistration use host wall time; transfers use CUDA events that exclude the
intentional host-callback gate and cross-stream dependency wait.

For a 64 MiB payload per buffer:

| Mode | Source register | Destination register | Unregister both | H2D | D2H |
| --- | ---: | ---: | ---: | ---: | ---: |
| Standalone | 1.514 ms | 2.247 ms | 0.943 ms | 2.449 ms | 2.364 ms |
| Shared runtime | 11.270 ms | 15.521 ms | 1.679 ms | 2.446 ms | 2.364 ms |

The copy rates were approximately **27.4 GB/s H2D** and **28.4 GB/s D2H**,
using decimal GB. The 127-byte to 65,553-byte cases took 84–233 microseconds
per registration and 7–17 microseconds per transfer.

The large registration variability is observed, not attributed to Corby's
runtime: the timed operation is a direct `cudaHostRegister` call in both modes.
The experiment does not isolate driver, page geometry, virtualization, NUMA or
host scheduling effects. It establishes that registration can be material and
must be measured separately from DMA. Do not treat the two rows as evidence
that one Corby mode intrinsically registers faster.

## Remaining scope

This qualifies single-GPU host registration, transfer ordering and Corby backing
lifetime in Modal's Linux environment. It does not qualify a complete model KV
cache, a shared registration manager for overlapping users, multi-GPU/context
imports, HIP, graph capture, poisoned-device recovery or throughput under serving
load. No production stream API or model-engine integration was added. Registration
must still end before the last protecting Corby access is consumed.

For repeated 4 GiB registration/DMA measurements, link-speed observations and
a `cudaHostAlloc` control, see the [bulk transport benchmark](discardable_memory_4g.md).
