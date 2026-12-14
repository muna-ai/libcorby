/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <cuda_runtime_api.h>
#include <unistd.h>

#include "corby/discardable_memory.hpp"
#ifdef CORBY_TEST_RUNTIME
#include "corby/runtime.h"
#endif

namespace {

using Clock = std::chrono::steady_clock;
#ifdef CORBY_TEST_RUNTIME
constexpr const char* MODE = "runtime";
#else
constexpr const char* MODE = "standalone";
#endif

void require(
    bool condition,
    const char* message
) {
    if (!condition)
        throw std::runtime_error(message);
}

void check(
    cor_status_t status,
    const char* operation
) {
    if (status != COR_OK)
        throw std::runtime_error(std::string(operation) + ": Corby status " + std::to_string(status));
}

void cuda_check(
    cudaError_t status,
    const char* operation
) {
    if (status != cudaSuccess)
        throw std::runtime_error(std::string(operation) + ": " + cudaGetErrorString(status));
}

void cuda_cleanup(
    cudaError_t status,
    const char* operation
) noexcept {
    if (status != cudaSuccess)
        std::fprintf(stderr, "CUDA cleanup %s: %s\n", operation, cudaGetErrorString(status));
}

struct Domain {
    cor_context_t* context = nullptr;
#ifdef CORBY_TEST_RUNTIME
    cor_runtime_t* runtime = nullptr;
#endif

    void open(uint64_t limit) {
#ifdef CORBY_TEST_RUNTIME
        const cor_runtime_options_t runtime_options{
            .size = sizeof(runtime_options),
            .abi_version = COR_ABI_VERSION,
            .scope = COR_SCOPE_PROCESS,
            .host_memory_limit_bytes = limit
        };
        check(cor_runtime_start(&runtime_options, &runtime), "runtime start");
        const cor_context_options_t options{
            .size = sizeof(options),
            .abi_version = COR_ABI_VERSION,
            .required_features = COR_FEATURE_DISCARDABLE_MEMORY,
            .mode = COR_CONTEXT_PROCESS
        };
        check(cor_context_create(&options, &context), "context attach");
#else
        const cor_context_options_t options{
            .size = sizeof(options),
            .abi_version = COR_ABI_VERSION,
            .required_features = COR_FEATURE_DISCARDABLE_MEMORY,
            .mode = COR_CONTEXT_STANDALONE,
            .host_memory_limit_bytes = limit
        };
        check(cor_context_create(&options, &context), "standalone context");
#endif
    }

    void close() {
        check(cor_context_destroy(context), "context destroy");
        context = nullptr;
#ifdef CORBY_TEST_RUNTIME
        check(cor_runtime_destroy(runtime), "runtime destroy");
        runtime = nullptr;
#endif
    }

    ~Domain() noexcept {
        (void)cor_context_destroy(context);
#ifdef CORBY_TEST_RUNTIME
        (void)cor_runtime_destroy(runtime);
#endif
    }
};

struct Transfer {
    std::atomic<bool> proceed = false;
    cudaStream_t h2d = nullptr;
    cudaStream_t d2h = nullptr;
    std::array<cudaEvent_t, 4> events{};
    void* device = nullptr;
    void* source = nullptr;
    void* destination = nullptr;
    double source_query_us = 0;
    double destination_query_us = 0;

    void initialize(
        void* input,
        void* output,
        size_t bytes
    ) {
        source = input;
        destination = output;
        cuda_check(cudaStreamCreateWithFlags(&h2d, cudaStreamNonBlocking), "create H2D stream");
        cuda_check(cudaStreamCreateWithFlags(&d2h, cudaStreamNonBlocking), "create D2H stream");
        for (auto& event : events)
            cuda_check(cudaEventCreate(&event), "create event");
        cuda_check(cudaMalloc(&device, bytes), "device allocation");
        const auto source_start = Clock::now();
        cudaPointerAttributes source_attributes{};
        cuda_check(cudaPointerGetAttributes(&source_attributes, source), "source attributes");
        require(source_attributes.type == cudaMemoryTypeHost, "Corby source must already be pinned");
        source_query_us = std::chrono::duration<double, std::micro>(Clock::now() - source_start).count();
        const auto destination_start = Clock::now();
        cudaPointerAttributes destination_attributes{};
        cuda_check(cudaPointerGetAttributes(&destination_attributes, destination), "destination attributes");
        require(destination_attributes.type == cudaMemoryTypeHost, "Corby destination must already be pinned");
        destination_query_us = std::chrono::duration<double, std::micro>(Clock::now() - destination_start).count();
    }

    static void CUDART_CB gate(void* opaque) noexcept {
        // The callback makes pending DMA deterministic. It invokes no CUDA APIs.
        auto& transfer = *static_cast<Transfer*>(opaque);
        while (!transfer.proceed.load(std::memory_order_acquire))
            std::this_thread::yield();
    }

    void enqueue(size_t bytes) {
        cuda_check(cudaLaunchHostFunc(h2d, gate, this), "enqueue CPU gate");
        cuda_check(cudaEventRecord(events[0], h2d), "record H2D start");
        cuda_check(cudaMemcpyAsync(device, source, bytes, cudaMemcpyHostToDevice, h2d), "H2D");
        cuda_check(cudaEventRecord(events[1], h2d), "record H2D completion");
        cuda_check(cudaStreamWaitEvent(d2h, events[1], 0), "D2H dependency");
        cuda_check(cudaEventRecord(events[2], d2h), "record D2H start");
        cuda_check(cudaMemcpyAsync(destination, device, bytes, cudaMemcpyDeviceToHost, d2h), "D2H");
        cuda_check(cudaEventRecord(events[3], d2h), "record D2H completion");
    }

    void finish() {
        proceed.store(true, std::memory_order_release);
        cuda_check(cudaEventSynchronize(events[3]), "wait for DMA completion");
    }

    ~Transfer() noexcept {
        // Drain before releasing access tokens on every error path, too. Host
        // accesses are declared before this object, so their destruction is later.
        proceed.store(true, std::memory_order_release);
        if (h2d)
            cuda_cleanup(cudaStreamSynchronize(h2d), "drain H2D");
        if (d2h)
            cuda_cleanup(cudaStreamSynchronize(d2h), "drain D2H");
        if (device)
            cuda_cleanup(cudaFree(device), "device free");
        for (auto event : events) {
            if (event)
                cuda_cleanup(cudaEventDestroy(event), "event destroy");
        }
        if (h2d)
            cuda_cleanup(cudaStreamDestroy(h2d), "H2D stream destroy");
        if (d2h)
            cuda_cleanup(cudaStreamDestroy(d2h), "D2H stream destroy");
    }
};

corby::Engine register_engine(
    cor_context_t* context,
    const char* label
) {
    const int32_t device = 0;
    const cor_engine_options_t options{
        .size = sizeof(options),
        .abi_version = COR_ABI_VERSION,
        .label = label,
        .device_ids = &device,
        .device_count = 1,
        .weight = 1,
        .capabilities = COR_CAP_COOPERATIVE_YIELD
    };
    cor_engine_t* engine = nullptr;
    check(cor_engine_register(context, &options, &engine), "register engine");
    return corby::Engine(engine);
}

corby::discardable::Allocation allocate(
    cor_engine_t* engine,
    uint64_t bytes,
    const cor_discardable_alloc_options_t& geometry
) {
    auto result = corby::discardable::allocate(engine, bytes, &geometry);
    check(result.status, "host allocation");
    return std::move(result.value);
}

void exercise(
    size_t bytes,
    size_t alignment,
    bool free_reference_in_flight
) {
    const uint64_t page = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
    const uint64_t charge = (bytes + alignment - 1 + page - 1) & ~(page - 1);
    Domain domain;
    domain.open(4 * charge + 65536);
    auto producer = register_engine(domain.context, "producer");
    auto consumer = register_engine(domain.context, "consumer");
    const cor_discardable_alloc_options_t geometry{
        .size = sizeof(geometry),
        .abi_version = COR_ABI_VERSION,
        .alignment = alignment
    };
    // Leave enough space in the reclaimed source chunk for dlmalloc's temporary
    // over-allocation during aligned admission, even with a fragmented full pool.
    auto source = allocate(producer.get(), 2 * (bytes + alignment + 64), geometry);
    auto destination = allocate(consumer.get(), bytes, geometry);
    std::vector<corby::discardable::Allocation> fillers;
    for (;;) {
        auto extra = corby::discardable::allocate(consumer.get(), bytes, &geometry);
        if (extra.status == COR_BUSY)
            break;
        check(extra.status, "fill remaining arena capacity");
        fillers.push_back(std::move(extra.value));
    }
    auto second = source.reference.lock();
    check(second.status, "second source access");
    void* input = source.access.data();
    void* output = destination.access.data();
    require(reinterpret_cast<uintptr_t>(input) % alignment == 0, "source alignment");
    require(reinterpret_cast<uintptr_t>(output) % alignment == 0, "destination alignment");
    std::vector<uint8_t> expected(bytes);
    for (size_t index = 0; index < bytes; ++index)
        expected[index] = static_cast<uint8_t>((index * 37) ^ (index >> 8) ^ 0xa7);
    std::memcpy(input, expected.data(), bytes);
    std::memset(output, 0, bytes);

    Transfer transfer;
    transfer.initialize(input, output, bytes);
    transfer.enqueue(bytes);
    require(cudaEventQuery(transfer.events[3]) == cudaErrorNotReady, "DMA must still be pending");
    if (free_reference_in_flight)
        check(source.reference.close(), "free source reference during DMA");
    check(source.access.close(), "release first source access during DMA");
    require(cor_engine_unregister(producer.get()) == COR_BUSY, "source access must retain engine");
    require(second.value.data() == input, "remaining access must preserve source pointer");

    auto refused = corby::discardable::allocate(consumer.get(), bytes, &geometry);
    require(refused.status == COR_BUSY, "protected DMA backing must prevent eviction");
    require(!refused.value.reference.get() && !refused.value.access.get(), "failed outputs must be NULL");
    cor_discardable_memory_stats_t stats{
        .size = sizeof(stats), .abi_version = COR_ABI_VERSION
    };
    check(cor_context_discardable_memory_stats(domain.context, &stats), "pool snapshot");
    require(stats.protected_bytes == stats.resident_bytes && stats.protected_bytes >= 2 * bytes, "both DMA buffers must remain protected");

    transfer.finish();
    require(std::memcmp(output, expected.data(), bytes) == 0, "H2D/D2H bytes differ");
    require(std::memcmp(input, expected.data(), bytes) == 0, "DMA source changed");
    float h2d_ms = 0, d2h_ms = 0;
    cuda_check(cudaEventElapsedTime(&h2d_ms, transfer.events[0], transfer.events[1]), "H2D timing");
    cuda_check(cudaEventElapsedTime(&d2h_ms, transfer.events[2], transfer.events[3]), "D2H timing");
    check(second.value.close(), "release source after DMA");

    // Reassign storage without registering or unregistering logical ranges.
    auto replacement = allocate(consumer.get(), bytes, geometry);
    if (!free_reference_in_flight) {
        auto stale = source.reference.lock();
        require(stale.status == COR_NOT_FOUND && !stale.value.get(), "evicted source must miss");
    }
    {
        // Declared after replacement so DMA drains before its access.
        Transfer reused;
        reused.initialize(replacement.access.data(), output, bytes);
        std::memcpy(replacement.access.data(), expected.data(), bytes);
        std::memset(output, 0, bytes);
        reused.enqueue(bytes);
        reused.finish();
        require(std::memcmp(output, expected.data(), bytes) == 0, "reassigned DMA bytes differ");
    }
    fillers.clear();
    check(source.reference.close(), "release source reference");
    check(destination.reference.close(), "release destination reference");
    check(destination.access.close(), "release destination access");
    check(replacement.reference.close(), "release replacement reference");
    check(replacement.access.close(), "release replacement access");
    check(cor_context_discardable_memory_stats(domain.context, &stats), "final pool snapshot");
    require(stats.resident_bytes == 0 && stats.protected_bytes == 0, "resident backing leaked");
    check(producer.close(), "unregister producer");
    check(consumer.close(), "unregister consumer");
    domain.close();
    std::printf(
        "DMA_PASS mode=%s bytes=%zu alignment=%zu free_ref_in_flight=%d source_query_us=%.1f "
        "destination_query_us=%.1f h2d_ms=%.4f d2h_ms=%.4f\n",
        MODE, bytes, alignment, free_reference_in_flight, transfer.source_query_us,
        transfer.destination_query_us, h2d_ms, d2h_ms
    );
    std::fflush(stdout);
}

} // namespace

int main() {
    try {
        unsetenv("CORBY_ENDPOINT");
        cuda_check(cudaSetDevice(0), "select device");
        cuda_check(cudaFree(nullptr), "initialize CUDA");
        cudaDeviceProp properties{};
        cuda_check(cudaGetDeviceProperties(&properties, 0), "device properties");
        int32_t runtime = 0, driver = 0, host_registration = 0, host_page_tables = 0;
        cuda_check(cudaRuntimeGetVersion(&runtime), "runtime version");
        cuda_check(cudaDriverGetVersion(&driver), "driver version");
        cuda_check(cudaDeviceGetAttribute(&host_registration, cudaDevAttrHostRegisterSupported, 0), "registration capability");
        cuda_check(cudaDeviceGetAttribute(&host_page_tables, cudaDevAttrPageableMemoryAccessUsesHostPageTables, 0), "page table capability");
        std::printf("GPU name=%s cuda_runtime=%d cuda_driver=%d host_register=%d host_page_tables=%d\n",
                    properties.name, runtime, driver, host_registration, host_page_tables);
        require(host_registration != 0, "device cannot register host memory");
        exercise(127, 64, false);
        exercise(4096, 1, true);
        exercise(65536 + 17, 65536, false);
        exercise(64 * 1024 * 1024, 1, true);
        std::puts("CUDA_DISCARDABLE_PASS: exact DMA, event ordering, protected pressure, reference lifetime, eviction and pinned-arena reuse");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "CUDA_DISCARDABLE_FAIL: %s\n", error.what());
        return 1;
    } catch (...) {
        std::fprintf(stderr, "CUDA_DISCARDABLE_FAIL: unknown exception\n");
        return 1;
    }
}
