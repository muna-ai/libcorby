/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <cuda_runtime_api.h>

#include "memory/discardable.h"

namespace {

constexpr size_t MIB = 1024 * 1024;

void require(
    bool condition,
    const char* message
) {
    if (!condition)
        throw std::runtime_error(message);
}

void check(cudaError_t status) {
    if (status != cudaSuccess)
        throw std::runtime_error(cudaGetErrorString(status));
}

struct Provider {
    uint32_t allocations = 0;
    uint32_t releases = 0;
};

cor_status_t backing_allocate(
    void* context,
    size_t bytes,
    void** data
) {
    auto& provider = *static_cast<Provider*>(context);
    if (cudaHostAlloc(data, bytes, cudaHostAllocDefault) != cudaSuccess)
        return COR_OUT_OF_MEMORY;
    ++provider.allocations;
    return COR_OK;
}

cor_status_t backing_release(
    void* context,
    void* data,
    size_t bytes
) {
    (void)bytes;
    if (cudaFreeHost(data) != cudaSuccess)
        return COR_INTERNAL;
    ++static_cast<Provider*>(context)->releases;
    return COR_OK;
}

struct Allocation {
    cor_memory_ref_t* reference = nullptr;
    cor_memory_access_t* access = nullptr;

    void close() {
        require(cor_memory_free(reference) == COR_OK, "free reference");
        reference = nullptr;
        require(cor_memory_unlock(access) == COR_OK, "unlock access");
        access = nullptr;
    }
};

struct Test {
    Provider provider;
    cor_memory_pool_t* pool = nullptr;
    std::array<cor_memory_owner_t*, 2> owners{};
    std::array<Allocation, 8> allocations{};
    cudaStream_t stream = nullptr;
    void* device = nullptr;

    cor_status_t allocate(
        size_t slot,
        size_t owner,
        size_t bytes,
        size_t alignment = 64
    ) {
        const cor_discardable_alloc_request_v1_t options{
            .size = sizeof(options), .abi_version = COR_ABI_VERSION,
            .bytes = bytes, .alignment = alignment
        };
        return cor_memory_alloc(owners[owner], &options,
                                &allocations[slot].reference, &allocations[slot].access);
    }

    void round_trip(
        size_t source,
        size_t destination,
        size_t bytes
    ) {
        auto* input = static_cast<uint8_t*>(cor_memory_data(allocations[source].access));
        auto* output = static_cast<uint8_t*>(cor_memory_data(allocations[destination].access));
        for (size_t i = 0; i < bytes; ++i)
            input[i] = static_cast<uint8_t>((i * 37) ^ (i >> 8));
        std::memset(output, 0, bytes);
        check(cudaMemcpyAsync(device, input, bytes, cudaMemcpyHostToDevice, stream));
        check(cudaMemcpyAsync(output, device, bytes, cudaMemcpyDeviceToHost, stream));
        check(cudaStreamSynchronize(stream));
        require(!std::memcmp(input, output, bytes), "registered suballocation DMA mismatch");
    }

    ~Test() noexcept {
        // A failed assertion must still drain work before returning storage.
        if (stream)
            (void)cudaStreamSynchronize(stream);
        for (auto& allocation : allocations) {
            (void)cor_memory_free(allocation.reference);
            (void)cor_memory_unlock(allocation.access);
        }
        for (auto* owner : owners)
            (void)cor_memory_owner_destroy(owner);
        (void)cor_memory_pool_destroy(pool);
        if (device)
            (void)cudaFree(device);
        if (stream)
            (void)cudaStreamDestroy(stream);
    }
};

} // namespace

int main() {
    try {
        Test test;
        check(cudaStreamCreateWithFlags(&test.stream, cudaStreamNonBlocking));
        check(cudaMalloc(&test.device, 20 * MIB));
        const cor_memory_backend_t backend{
            .context = &test.provider, .allocate = backing_allocate,
            .release = backing_release, .destroy = nullptr, .granularity = 4096
        };
        require(cor_memory_pool_create(48 * MIB, &backend, &test.pool) == COR_OK, "create pinned arena");
        for (auto& owner : test.owners)
            require(cor_memory_owner_create(test.pool, &owner) == COR_OK, "create owner");
        require(test.allocate(0, 0, 20 * MIB) == COR_OK, "allocate A");
        require(test.allocate(1, 1, 20 * MIB) == COR_OK, "allocate B");
        require(test.allocate(2, 1, 20 * MIB) == COR_BUSY, "protected admission must fail");
        test.round_trip(0, 1, 20 * MIB);
        require(cor_memory_unlock(test.allocations[0].access) == COR_OK, "unlock A");
        test.allocations[0].access = nullptr;
        require(test.allocate(2, 1, 8 * MIB) == COR_OK, "split and reassign A");
        cor_memory_access_t* stale = nullptr;
        require(cor_memory_lock(test.allocations[0].reference, &stale) == COR_NOT_FOUND && !stale,
                "evicted identity must miss");
        require(test.allocate(3, 0, 11 * MIB) == COR_OK, "split remainder");
        test.round_trip(2, 1, 8 * MIB);
        test.allocations[2].close();
        test.allocations[3].close();
        require(test.allocate(4, 1, 19 * MIB) == COR_OK, "coalesce and reassign");
        test.round_trip(4, 1, 19 * MIB);
        // Small logical allocations share the one imported arena, avoiding
        // overlapping cudaHostRegister calls on individual OS pages.
        require(test.allocate(5, 0, 127, 1) == COR_OK, "sub-page allocation");
        test.round_trip(5, 1, 127);
        require(test.provider.allocations == 1 && !test.provider.releases, "backing must stay registered");
        for (auto& allocation : test.allocations)
            allocation.close();
        cor_discardable_memory_stats_t stats{ .size = sizeof(stats), .abi_version = COR_ABI_VERSION };
        require(cor_memory_stats(test.pool, &stats) == COR_OK, "pool accounting");
        require(!stats.resident_bytes && !stats.protected_bytes, "allocation charges leaked");
        require(stats.committed_bytes == stats.free_bytes + stats.overhead_bytes, "arena accounting");
        for (auto& owner : test.owners) {
            require(cor_memory_owner_destroy(owner) == COR_OK, "destroy owner");
            owner = nullptr;
        }
        require(cor_memory_pool_destroy(test.pool) == COR_OK, "release arena");
        test.pool = nullptr;
        require(test.provider.releases == 1, "release backing exactly once");
        std::puts("PINNED_ARENA_PASS: one import, cross-engine reassignment, splitting/coalescing, sub-page allocations and exact DMA");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "PINNED_ARENA_FAIL: %s\n", error.what());
        return 1;
    }
}
