/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>
#include <cuda_runtime_api.h>
#include <omp.h>

#include "../memory/discardable.h"
#include "pageable_pool.hpp"

namespace {

using Clock = std::chrono::steady_clock;
constexpr size_t BYTES = size_t{ 4 } << 30;
constexpr int32_t TRIALS = 3;

void check(
    cudaError_t status,
    const char* operation
) {
    if (status != cudaSuccess)
        throw std::runtime_error(std::string(operation) + ": " + cudaGetErrorString(status));
}

void require(
    bool condition,
    const char* operation
) {
    if (!condition)
        throw std::runtime_error(operation);
}

double elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

uint64_t pattern(size_t index) {
    return (static_cast<uint64_t>(index) * UINT64_C(0x9e3779b97f4a7c15)) ^ UINT64_C(0xa75909e6b331c482);
}

void fill(void* pointer) {
    auto* words = static_cast<uint64_t*>(pointer);
    for (size_t index = 0; index < BYTES / sizeof(uint64_t); ++index)
        words[index] = pattern(index);
}

void verify(void* pointer) {
    const auto* words = static_cast<const uint64_t*>(pointer);
    for (size_t index = 0; index < BYTES / sizeof(uint64_t); ++index) {
        if (words[index] != pattern(index))
            throw std::runtime_error("payload mismatch at word " + std::to_string(index));
    }
    std::puts("PAYLOAD_PASS bytes=4294967296");
    std::fflush(stdout);
}

void cpu_copy(
    void* destination,
    const void* source,
    size_t bytes,
    int32_t workers
) {
    if (workers == 1) {
        std::memcpy(destination, source, bytes);
        return;
    }
    // OpenMP retains workers across chunks. Each worker has a disjoint range;
    // memcpy cannot throw across the parallel-region boundary.
    #pragma omp parallel for num_threads(workers) schedule(static)
    for (int32_t worker = 0; worker < workers; ++worker) {
        const size_t begin = bytes * worker / workers;
        const size_t end = bytes * (worker + 1) / workers;
        std::memcpy(static_cast<uint8_t*>(destination) + begin,
                    static_cast<const uint8_t*>(source) + begin, end - begin);
    }
}

struct Slot {
    void* host = nullptr;
    cudaEvent_t begin = nullptr;
    cudaEvent_t end = nullptr;
    bool pending = false;
};

struct Ring {
    std::array<Slot, 2> slots{};
    cudaStream_t stream = nullptr;
    cudaEvent_t span_begin = nullptr;
    cudaEvent_t span_end = nullptr;
    size_t chunk = 0;
    double setup_ms = 0;

    void open(size_t chunk_bytes) {
        chunk = chunk_bytes;
        check(cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking), "copy stream");
        check(cudaEventCreate(&span_begin), "span start");
        check(cudaEventCreate(&span_end), "span end");
        const auto start = Clock::now();
        for (auto& slot : slots) {
            check(cudaHostAlloc(&slot.host, chunk, cudaHostAllocDefault), "staging allocation");
            check(cudaEventCreate(&slot.begin), "slot start");
            check(cudaEventCreate(&slot.end), "slot end");
            std::memset(slot.host, 0, chunk);
        }
        setup_ms = elapsed(start);
        std::printf("SETUP kind=ring chunk=%zu slots=2 pinned_bytes=%zu wall_ms=%.6f\n", chunk, 2 * chunk, setup_ms);
        std::fflush(stdout);
    }

    ~Ring() noexcept {
        if (stream)
            (void)cudaStreamSynchronize(stream);
        for (auto& slot : slots) {
            if (slot.host)
                (void)cudaFreeHost(slot.host);
            if (slot.begin)
                (void)cudaEventDestroy(slot.begin);
            if (slot.end)
                (void)cudaEventDestroy(slot.end);
        }
        if (span_begin)
            (void)cudaEventDestroy(span_begin);
        if (span_end)
            (void)cudaEventDestroy(span_end);
        if (stream)
            (void)cudaStreamDestroy(stream);
    }
};

struct Resources {
    void* device = nullptr;
    void* registered_host = nullptr;
    cudaStream_t stream = nullptr;
    cudaEvent_t begin = nullptr;
    cudaEvent_t end = nullptr;

    void open() {
        check(cudaMalloc(&device, BYTES), "device allocation");
        check(cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking), "direct stream");
        check(cudaEventCreate(&begin), "direct start");
        check(cudaEventCreate(&end), "direct end");
    }

    ~Resources() noexcept {
        if (stream)
            (void)cudaStreamSynchronize(stream);
        if (registered_host)
            (void)cudaHostUnregister(registered_host);
        if (device)
            (void)cudaFree(device);
        if (begin)
            (void)cudaEventDestroy(begin);
        if (end)
            (void)cudaEventDestroy(end);
        if (stream)
            (void)cudaStreamDestroy(stream);
    }
};

void direct(
    Resources& resources,
    void* host,
    bool h2d,
    const char* mode,
    int32_t trial
) {
    const auto start = Clock::now();
    check(cudaEventRecord(resources.begin, resources.stream), "direct begin");
    check(cudaMemcpyAsync(h2d ? resources.device : host, h2d ? host : resources.device,
                          BYTES, h2d ? cudaMemcpyHostToDevice : cudaMemcpyDeviceToHost,
                          resources.stream), "direct copy");
    check(cudaEventRecord(resources.end, resources.stream), "direct end");
    check(cudaEventSynchronize(resources.end), "direct wait");
    const double wall = elapsed(start);
    float event_ms = 0;
    check(cudaEventElapsedTime(&event_ms, resources.begin, resources.end), "direct duration");
    std::printf("SAMPLE mode=%s direction=%s trial=%d chunk=0 workers=0 bytes=%zu wall_ms=%.6f cpu_ms=0 wait_ms=0 dma_ms=%.6f gpu_span_ms=%.6f\n",
                mode, h2d ? "h2d" : "d2h", trial, BYTES, wall, event_ms, event_ms);
    std::fflush(stdout);
}

void staged(
    Ring& ring,
    Resources& resources,
    void* host,
    bool h2d,
    bool pipeline,
    int32_t workers,
    int32_t trial
) {
    double cpu_ms = 0, wait_ms = 0, dma_ms = 0;
    const size_t chunks = BYTES / ring.chunk;
    auto enqueue = [&](size_t index) {
        auto& slot = ring.slots[index % 2];
        check(cudaEventRecord(slot.begin, ring.stream), "slot begin");
        auto* device = static_cast<uint8_t*>(resources.device) + index * ring.chunk;
        check(cudaMemcpyAsync(h2d ? device : slot.host, h2d ? slot.host : device,
                              ring.chunk, h2d ? cudaMemcpyHostToDevice : cudaMemcpyDeviceToHost,
                              ring.stream), "staged DMA");
        check(cudaEventRecord(slot.end, ring.stream), "slot end");
        slot.pending = true;
    };
    auto wait = [&](Slot& slot) {
        if (!slot.pending)
            return;
        const auto start = Clock::now();
        check(cudaEventSynchronize(slot.end), "slot wait");
        wait_ms += elapsed(start);
        float duration = 0;
        check(cudaEventElapsedTime(&duration, slot.begin, slot.end), "slot duration");
        dma_ms += duration;
        slot.pending = false;
    };
    auto copy = [&](size_t index) {
        auto& slot = ring.slots[index % 2];
        auto* cache = static_cast<uint8_t*>(host) + index * ring.chunk;
        const auto start = Clock::now();
        cpu_copy(h2d ? slot.host : cache, h2d ? cache : slot.host, ring.chunk, workers);
        cpu_ms += elapsed(start);
    };
    const auto start = Clock::now();
    check(cudaEventRecord(ring.span_begin, ring.stream), "pipeline begin");
    if (!pipeline) {
        for (size_t index = 0; index < chunks; ++index) {
            if (h2d)
                copy(index);
            enqueue(index);
            wait(ring.slots[index % 2]);
            if (!h2d)
                copy(index);
        }
    } else if (h2d) {
        for (size_t index = 0; index < chunks; ++index) {
            wait(ring.slots[index % 2]);
            copy(index);
            enqueue(index);
        }
        for (auto& slot : ring.slots)
            wait(slot);
    } else {
        enqueue(0);
        enqueue(1);
        for (size_t index = 0; index < chunks; ++index) {
            wait(ring.slots[index % 2]);
            copy(index);
            if (index + 2 < chunks)
                enqueue(index + 2);
        }
    }
    check(cudaEventRecord(ring.span_end, ring.stream), "pipeline end");
    check(cudaEventSynchronize(ring.span_end), "pipeline drain");
    const double wall_ms = elapsed(start);
    float span = 0;
    check(cudaEventElapsedTime(&span, ring.span_begin, ring.span_end), "pipeline span");
    std::printf("SAMPLE mode=%s direction=%s trial=%d chunk=%zu workers=%d bytes=%zu wall_ms=%.6f cpu_ms=%.6f wait_ms=%.6f dma_ms=%.6f gpu_span_ms=%.6f\n",
                pipeline ? "ring_pipeline" : "ring_serial", h2d ? "h2d" : "d2h", trial,
                ring.chunk, workers, BYTES, wall_ms, cpu_ms, wait_ms, dma_ms, span);
    std::fflush(stdout);
}

struct Provider {
    int32_t allocations = 0;
    int32_t releases = 0;

    static cor_status_t allocate(
        void* context,
        size_t bytes,
        void** result
    ) noexcept {
        auto& provider = *static_cast<Provider*>(context);
        if (cudaHostAlloc(result, bytes, cudaHostAllocDefault) != cudaSuccess)
            return COR_OUT_OF_MEMORY;
        ++provider.allocations;
        return COR_OK;
    }

    static cor_status_t release(
        void* context,
        void* pointer,
        size_t bytes
    ) noexcept {
        (void)bytes;
        auto& provider = *static_cast<Provider*>(context);
        if (cudaFreeHost(pointer) != cudaSuccess)
            return COR_INTERNAL;
        ++provider.releases;
        return COR_OK;
    }
};

// Test-only provider: registration lifetime belongs to pool backing, not engine
// references. The production provider remains ordinary mmap and CUDA-independent.
struct SharedPool {
    Provider provider;
    cor_memory_pool_t* pool = nullptr;
    cor_memory_owner_t* owner_a = nullptr;
    cor_memory_owner_t* owner_b = nullptr;
    cor_memory_ref_t* ref_a = nullptr;
    cor_memory_ref_t* ref_b = nullptr;
    cor_memory_access_t* access_a = nullptr;
    cor_memory_access_t* access_b = nullptr;

    ~SharedPool() noexcept {
        (void)cor_memory_unlock(access_b);
        (void)cor_memory_unlock(access_a);
        (void)cor_memory_free(ref_b);
        (void)cor_memory_free(ref_a);
        (void)cor_memory_owner_destroy(owner_b);
        (void)cor_memory_owner_destroy(owner_a);
        (void)cor_memory_pool_destroy(pool);
    }
};

void shared_reassignment(Resources& resources) {
    SharedPool shared;
    const cor_memory_backend_t backend{
        .context = &shared.provider,
        .allocate = Provider::allocate,
        .release = Provider::release,
        .destroy = nullptr,
        .granularity = 4096
    };
    require(cor_memory_pool_create(BYTES + 65536, &backend, &shared.pool) == COR_OK, "shared pool");
    require(cor_memory_owner_create(shared.pool, &shared.owner_a) == COR_OK, "owner A");
    require(cor_memory_owner_create(shared.pool, &shared.owner_b) == COR_OK, "owner B");
    const cor_discardable_alloc_request_v1_t geometry{
        .size = sizeof(geometry),
        .abi_version = COR_ABI_VERSION,
        .bytes = BYTES,
        .alignment = 1
    };
    const auto setup = Clock::now();
    require(cor_memory_alloc(shared.owner_a, &geometry, &shared.ref_a, &shared.access_a) == COR_OK, "A allocation");
    std::printf("SETUP kind=shared_pinned_pool pinned_bytes=%zu wall_ms=%.6f\n", BYTES + 65536, elapsed(setup));
    void* original = cor_memory_data(shared.access_a);
    fill(original);
    require(cor_memory_alloc(shared.owner_b, &geometry, &shared.ref_b, &shared.access_b) == COR_BUSY, "protected A blocks B");
    for (int32_t trial = 0; trial < 5; ++trial) {
        require(cor_memory_unlock(shared.access_a) == COR_OK, "release A protection");
        shared.access_a = nullptr;
        const auto start = Clock::now();
        require(cor_memory_alloc(shared.owner_b, &geometry, &shared.ref_b, &shared.access_b) == COR_OK, "reassign to B");
        const double metadata_ms = elapsed(start);
        require(cor_memory_data(shared.access_b) == original, "physical backing reused");
        cor_memory_access_t* stale = nullptr;
        require(cor_memory_lock(shared.ref_a, &stale) == COR_NOT_FOUND, "old identity misses");
        uint64_t resident_a = 0, protected_a = 0, resident_b = 0, protected_b = 0;
        require(cor_memory_usage(shared.owner_a, &resident_a, &protected_a) == COR_OK, "usage A");
        require(cor_memory_usage(shared.owner_b, &resident_b, &protected_b) == COR_OK, "usage B");
        require(resident_a == 0 && protected_a == 0 && resident_b >= BYTES && protected_b == resident_b, "ownership accounting");
        require(shared.provider.allocations == 1 && shared.provider.releases == 0, "no repinning on reassignment");
        std::printf("REASSIGN trial=%d bytes=%zu wall_ms=%.6f provider_allocations=%d provider_releases=%d\n",
                    trial, BYTES, metadata_ms, shared.provider.allocations, shared.provider.releases);
        require(cor_memory_free(shared.ref_a) == COR_OK, "free stale A reference");
        shared.ref_a = nullptr;
        if (trial == 4)
            break;
        require(cor_memory_unlock(shared.access_b) == COR_OK, "release B protection");
        shared.access_b = nullptr;
        require(cor_memory_alloc(shared.owner_a, &geometry, &shared.ref_a, &shared.access_a) == COR_OK, "reassign to A");
        require(cor_memory_free(shared.ref_b) == COR_OK, "free stale B reference");
        shared.ref_b = nullptr;
    }
    for (int32_t trial = 0; trial < TRIALS; ++trial) {
        direct(resources, original, true, "shared_pool_reassigned", trial);
        direct(resources, original, false, "shared_pool_reassigned", trial);
    }
    verify(original);
    std::puts("REASSIGN_PASS protected_pressure=1 stale_miss=1 backing_reused=1 accounting=1 repinning=0");
}

void benchmark() {
    unsetenv("CORBY_ENDPOINT");
    omp_set_dynamic(0);
    check(cudaSetDevice(0), "select GPU");
    check(cudaFree(nullptr), "CUDA initialization");
    PageablePool memory(BYTES + 65536);
    const cor_discardable_alloc_request_v1_t geometry{
        .size = sizeof(geometry),
        .abi_version = COR_ABI_VERSION,
        .bytes = BYTES,
        .alignment = 1
    };
    memory.allocate(geometry);
    void* host = memory.data();
    const auto touch = Clock::now();
    fill(host);
    std::printf("SETUP kind=cpu_first_touch bytes=%zu wall_ms=%.6f\n", BYTES, elapsed(touch));
    Resources resources;
    resources.open();
    const auto registration = Clock::now();
    check(cudaHostRegister(host, BYTES, cudaHostRegisterDefault), "direct registration");
    resources.registered_host = host;
    std::printf("SETUP kind=register_direct bytes=%zu wall_ms=%.6f\n", BYTES, elapsed(registration));
    for (int32_t trial = -1; trial < TRIALS; ++trial) {
        direct(resources, host, true, "direct_pinned", trial);
        direct(resources, host, false, "direct_pinned", trial);
    }
    check(cudaHostUnregister(host), "direct unregister");
    resources.registered_host = nullptr;
    for (size_t chunk : { size_t{ 32 } << 20, size_t{ 128 } << 20 }) {
        Ring ring;
        ring.open(chunk);
        for (int32_t workers : { 1, 4 }) {
            check(cudaMemsetAsync(resources.device, 0, BYTES, ring.stream), "clear device");
            check(cudaStreamSynchronize(ring.stream), "clear completion");
            staged(ring, resources, host, true, true, workers, -1);
            std::memset(host, 0, BYTES);
            staged(ring, resources, host, false, true, workers, -1);
            verify(host);
            for (int32_t trial = 0; trial < TRIALS; ++trial) {
                staged(ring, resources, host, true, true, workers, trial);
                staged(ring, resources, host, false, true, workers, trial);
            }
            verify(host);
            if (chunk == size_t{ 32 } << 20) {
                for (int32_t trial = 0; trial < TRIALS; ++trial) {
                    staged(ring, resources, host, true, false, workers, trial);
                    staged(ring, resources, host, false, false, workers, trial);
                }
            }
        }
    }
    shared_reassignment(resources);
    std::puts("STAGING_BENCHMARK_PASS");
}

} // namespace

int main() {
    try {
        benchmark();
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "STAGING_BENCHMARK_FAIL: %s\n", error.what());
        return 1;
    } catch (...) {
        std::fprintf(stderr, "STAGING_BENCHMARK_FAIL: unknown exception\n");
        return 1;
    }
}
