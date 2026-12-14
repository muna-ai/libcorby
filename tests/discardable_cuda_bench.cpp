/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <cuda_runtime_api.h>

#include "pageable_pool.hpp"

namespace {

using Clock = std::chrono::steady_clock;
constexpr size_t BYTES = size_t{ 4 } << 30;
constexpr int32_t TRIALS = 5;

void check(
    cudaError_t status,
    const char* operation
) {
    if (status != cudaSuccess)
        throw std::runtime_error(std::string(operation) + ": " + cudaGetErrorString(status));
}

void require(
    cor_status_t status,
    const char* operation
) {
    if (status != COR_OK)
        throw std::runtime_error(std::string(operation) + ": Corby status " + std::to_string(status));
}

double elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

void metric(
    const char* mode,
    const char* operation,
    int32_t trial,
    double wall_ms,
    double event_ms = 0
) {
    std::printf("SAMPLE mode=%s operation=%s trial=%d bytes=%zu wall_ms=%.6f event_ms=%.6f\n",
                mode, operation, trial, BYTES, wall_ms, event_ms);
    std::fflush(stdout);
}

// Declared after the protecting access; all DMA and registrations end first.
struct Transfers {
    void* host = nullptr;
    void* device = nullptr;
    bool registered = false;
    bool allocated = false;
    cudaStream_t h2d = nullptr;
    cudaStream_t d2h = nullptr;
    cudaEvent_t begin = nullptr;
    cudaEvent_t end = nullptr;

    void open() {
        check(cudaStreamCreateWithFlags(&h2d, cudaStreamNonBlocking), "H2D stream");
        check(cudaStreamCreateWithFlags(&d2h, cudaStreamNonBlocking), "D2H stream");
        check(cudaEventCreate(&begin), "start event");
        check(cudaEventCreate(&end), "end event");
        check(cudaMalloc(&device, BYTES), "device allocation");
        check(cudaMemsetAsync(device, 0xa7, BYTES, d2h), "initialize device");
        check(cudaStreamSynchronize(d2h), "device initialization completion");
    }

    double register_host() {
        const auto start = Clock::now();
        check(cudaHostRegister(host, BYTES, cudaHostRegisterDefault), "register host");
        registered = true;
        return elapsed(start);
    }

    double unregister_host() {
        const auto start = Clock::now();
        check(cudaHostUnregister(host), "unregister host");
        registered = false;
        return elapsed(start);
    }

    void copy(
        bool to_device,
        const char* mode,
        int32_t trial
    ) {
        auto stream = to_device ? h2d : d2h;
        const auto start = Clock::now();
        check(cudaEventRecord(begin, stream), "copy start");
        check(cudaMemcpyAsync(
            to_device ? device : host,
            to_device ? host : device,
            BYTES,
            to_device ? cudaMemcpyHostToDevice : cudaMemcpyDeviceToHost,
            stream
        ), "copy");
        check(cudaEventRecord(end, stream), "copy end");
        check(cudaEventSynchronize(end), "copy completion");
        const double wall_ms = elapsed(start);
        float event_ms = 0;
        check(cudaEventElapsedTime(&event_ms, begin, end), "copy elapsed");
        metric(mode, to_device ? "h2d" : "d2h", trial, wall_ms, event_ms);
    }

    ~Transfers() noexcept {
        if (h2d)
            (void)cudaStreamSynchronize(h2d);
        if (d2h)
            (void)cudaStreamSynchronize(d2h);
        if (registered)
            (void)cudaHostUnregister(host);
        if (allocated)
            (void)cudaFreeHost(host);
        if (device)
            (void)cudaFree(device);
        if (begin)
            (void)cudaEventDestroy(begin);
        if (end)
            (void)cudaEventDestroy(end);
        if (h2d)
            (void)cudaStreamDestroy(h2d);
        if (d2h)
            (void)cudaStreamDestroy(d2h);
    }
};

void verify(void* host) {
    const auto* words = static_cast<const uint64_t*>(host);
    for (size_t index = 0; index < BYTES / sizeof(uint64_t); ++index) {
        if (words[index] != UINT64_C(0xa7a7a7a7a7a7a7a7))
            throw std::runtime_error("full-buffer payload mismatch at word " + std::to_string(index));
    }
    std::puts("PAYLOAD_PASS bytes=4294967296");
    std::fflush(stdout);
}

void benchmark() {
    unsetenv("CORBY_ENDPOINT");
    check(cudaSetDevice(0), "select GPU");
    check(cudaFree(nullptr), "CUDA initialization");
    PageablePool memory(BYTES + 65536);
    const cor_discardable_alloc_request_v1_t geometry{
        .size = sizeof(geometry),
        .abi_version = COR_ABI_VERSION,
        .bytes = BYTES,
        .alignment = 1
    };
    {
        const auto start = Clock::now();
        memory.allocate(geometry);
        metric("pageable_control", "alloc_untouched", 0, elapsed(start));
        Transfers transfer;
        transfer.host = memory.data();
        transfer.open();
        metric("pageable_control_untouched", "register", 0, transfer.register_host());
        metric("pageable_control_untouched", "unregister", 0, transfer.unregister_host());
        const auto touch = Clock::now();
        std::memset(transfer.host, 0xa7, BYTES);
        metric("pageable_control", "cpu_fill_after_cold_register", 0, elapsed(touch));
        for (int32_t trial = 0; trial < TRIALS; ++trial) {
            metric("pageable_control_resident", "register", trial, transfer.register_host());
            metric("pageable_control_resident", "unregister", trial, transfer.unregister_host());
        }
        metric("pageable_control_persistent", "register", 0, transfer.register_host());
        check(cudaMemsetAsync(transfer.device, 0, BYTES, transfer.h2d), "clear device before round trip");
        transfer.copy(true, "pageable_control_warmup", 0);
        std::memset(transfer.host, 0, BYTES);
        transfer.copy(false, "pageable_control_warmup", 0);
        verify(transfer.host);
        for (int32_t trial = 0; trial < TRIALS; ++trial) {
            transfer.copy(true, "pageable_control_persistent", trial);
            transfer.copy(false, "pageable_control_persistent", trial);
        }
        verify(transfer.host);
        metric("pageable_control_persistent", "unregister", 0, transfer.unregister_host());
        for (int32_t trial = 0; trial < TRIALS; ++trial) {
            auto cycle = Clock::now();
            metric("pageable_control_per_use_h2d", "register", trial, transfer.register_host());
            transfer.copy(true, "pageable_control_per_use_h2d", trial);
            metric("pageable_control_per_use_h2d", "unregister", trial, transfer.unregister_host());
            metric("pageable_control_per_use_h2d", "total", trial, elapsed(cycle));
            cycle = Clock::now();
            metric("pageable_control_per_use_d2h", "register", trial, transfer.register_host());
            transfer.copy(false, "pageable_control_per_use_d2h", trial);
            metric("pageable_control_per_use_d2h", "unregister", trial, transfer.unregister_host());
            metric("pageable_control_per_use_d2h", "total", trial, elapsed(cycle));
        }
        verify(transfer.host);
    }
    {
        PageablePool fresh_memory(BYTES + 65536);
        const auto start = Clock::now();
        fresh_memory.allocate(geometry);
        metric("pageable_control_fresh", "alloc_untouched", 0, elapsed(start));
        const auto touch = Clock::now();
        std::memset(fresh_memory.data(), 0xa7, BYTES);
        metric("pageable_control_fresh", "cpu_first_touch", 0, elapsed(touch));
        Transfers transfer;
        transfer.host = fresh_memory.data();
        transfer.open();
        metric("pageable_control_fresh_touched", "register", 0, transfer.register_host());
        metric("pageable_control_fresh_touched", "unregister", 0, transfer.unregister_host());
    }
    {
        Transfers transfer;
        transfer.open();
        const auto start = Clock::now();
        check(cudaHostAlloc(&transfer.host, BYTES, cudaHostAllocDefault), "pinned allocation control");
        transfer.allocated = true;
        metric("cuda_host_alloc", "allocate", 0, elapsed(start));
        std::memset(transfer.host, 0xa7, BYTES);
        check(cudaMemsetAsync(transfer.device, 0, BYTES, transfer.h2d), "clear device before round trip");
        transfer.copy(true, "cuda_host_alloc_warmup", 0);
        std::memset(transfer.host, 0, BYTES);
        transfer.copy(false, "cuda_host_alloc_warmup", 0);
        verify(transfer.host);
        for (int32_t trial = 0; trial < TRIALS; ++trial) {
            transfer.copy(true, "cuda_host_alloc", trial);
            transfer.copy(false, "cuda_host_alloc", trial);
        }
        verify(transfer.host);
        const auto release = Clock::now();
        check(cudaFreeHost(transfer.host), "free pinned allocation control");
        transfer.allocated = false;
        metric("cuda_host_alloc", "free", 0, elapsed(release));
    }
    std::puts("BENCHMARK_PASS");
}

} // namespace

int main() {
    try {
        benchmark();
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "BENCHMARK_FAIL: %s\n", error.what());
        return 1;
    } catch (...) {
        std::fprintf(stderr, "BENCHMARK_FAIL: unknown exception\n");
        return 1;
    }
}
