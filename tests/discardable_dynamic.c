/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "corby/discardable_memory.h"
#ifdef CORBY_TEST_RUNTIME
#include "corby/runtime.h"
#endif
#include "memory/gpu_abi.h"

#define CHECK(expr) do {                                                                           \
    if (!(expr)) {                                                                                 \
        fprintf(stderr, "line %d: %s\n", __LINE__, #expr);                                         \
        result = 1;                                                                                \
        goto cleanup;                                                                              \
    }                                                                                              \
} while (0)
#define LOAD(field, name) do {                                                                     \
    void* address = dlsym(library, name);                                                           \
    memcpy(&(field), &address, sizeof(address));                                                   \
    CHECK(field);                                                                                 \
} while (0)

#define MAX_DEVICES 32
#define BYTES ((size_t)4 * 1024 * 1024)

typedef struct Driver {
    CorCudaApi core;
    int32_t (*host_flags)(uint32_t* flags, void* data);
    int32_t (*device_allocate)(uint64_t* data, size_t bytes);
    int32_t (*device_release)(uint64_t data);
    int32_t (*stream_create)(void** stream, uint32_t flags);
    int32_t (*stream_synchronize)(void* stream);
    int32_t (*stream_destroy)(void* stream);
    int32_t (*h2d)(uint64_t destination, const void* source, size_t bytes, void* stream);
    int32_t (*d2h)(void* destination, uint64_t source, size_t bytes, void* stream);
} Driver;

typedef struct Rank {
    int32_t device;
    CorCudaContext context;
    void* stream;
    uint64_t device_buffer;
    cor_discardable_ref_t* reference;
    cor_discardable_access_t* access;
    cor_discardable_access_t* source_access;
} Rank;

int main(void) {
    int result = 0;
    void* library = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        puts("DYNAMIC_GPU_SKIP: no CUDA driver");
        return 77;
    }
    Driver driver = {0};
    int32_t count = 0;
    Rank ranks[MAX_DEVICES] = {0};
    uint8_t* expected = NULL;
    cor_context_t* context = NULL;
#ifdef CORBY_TEST_RUNTIME
    cor_runtime_t* runtime = NULL;
#endif
    cor_engine_t *producer = NULL, *consumer = NULL;
    cor_discardable_ref_t *source_ref = NULL, *joined_ref = NULL;
    cor_discardable_access_t *source_access = NULL, *joined_access = NULL;
    CorCudaContext original = NULL;
    LOAD(driver.core.init, "cuInit");
    LOAD(driver.core.device_count, "cuDeviceGetCount");
    const int32_t init_status = driver.core.init(0);
    if (init_status == COR_GPU_NO_DEVICE) {
        puts("DYNAMIC_GPU_SKIP: no CUDA device");
        dlclose(library);
        return 77;
    }
    CHECK(init_status == COR_GPU_SUCCESS);
    CHECK(driver.core.device_count(&count) == COR_GPU_SUCCESS);
    if (count == 0) {
        puts("DYNAMIC_GPU_SKIP: no CUDA device");
        dlclose(library);
        return 77;
    }
    CHECK(count > 0 && count <= MAX_DEVICES);
    LOAD(driver.core.device_get, "cuDeviceGet");
    LOAD(driver.core.context_get, "cuCtxGetCurrent");
    LOAD(driver.core.context_set, "cuCtxSetCurrent");
    LOAD(driver.core.primary_retain, "cuDevicePrimaryCtxRetain");
    LOAD(driver.core.primary_release, "cuDevicePrimaryCtxRelease_v2");
    LOAD(driver.host_flags, "cuMemHostGetFlags");
    LOAD(driver.device_allocate, "cuMemAlloc_v2");
    LOAD(driver.device_release, "cuMemFree_v2");
    LOAD(driver.stream_create, "cuStreamCreate");
    LOAD(driver.stream_synchronize, "cuStreamSynchronize");
    LOAD(driver.stream_destroy, "cuStreamDestroy_v2");
    LOAD(driver.h2d, "cuMemcpyHtoDAsync_v2");
    LOAD(driver.d2h, "cuMemcpyDtoHAsync_v2");
    CHECK(!driver.core.context_get(&original));
    int32_t devices[MAX_DEVICES];
    for (int32_t i = 0; i < count; ++i) {
        devices[i] = i;
        CHECK(!driver.core.device_get(&ranks[i].device, i));
        CHECK(!driver.core.primary_retain(&ranks[i].context, ranks[i].device));
    }
    CHECK(!driver.core.context_set(ranks[count - 1].context));
    const uint64_t limit = (uint64_t)(count + 1) * BYTES + 65536;
    unsetenv("CORBY_ENDPOINT");
#ifdef CORBY_TEST_RUNTIME
    const cor_runtime_options_t config = {
        .size = sizeof(config), .abi_version = COR_ABI_VERSION,
        .scope = COR_SCOPE_PROCESS, .host_memory_limit_bytes = limit
    };
    CHECK(cor_runtime_start(&config, &runtime) == COR_OK);
    const cor_context_options_t requirements = {
        .size = sizeof(requirements), .abi_version = COR_ABI_VERSION,
        .required_features = COR_FEATURE_DISCARDABLE_MEMORY
    };
    CHECK(cor_context_create(&requirements, &context) == COR_OK);
#else
    const cor_standalone_options_t config = {
        .size = sizeof(config), .abi_version = COR_ABI_VERSION,
        .required_features = COR_FEATURE_DISCARDABLE_MEMORY, .host_memory_limit_bytes = limit
    };
    CHECK(cor_context_create_standalone(&config, &context) == COR_OK);
#endif
    CorCudaContext after = NULL;
    CHECK(!driver.core.context_get(&after) && after == ranks[count - 1].context);
    const cor_engine_options_t registration = {
        .size = sizeof(registration), .abi_version = COR_ABI_VERSION,
        .label = "dynamic-DMA", .device_ids = devices, .device_count = (uint32_t)count,
        .weight = 1
    };
    CHECK(cor_engine_register(context, &registration, &producer) == COR_OK);
    CHECK(cor_engine_register(context, &registration, &consumer) == COR_OK);
    const cor_discardable_alloc_options_t geometry = {
        .size = sizeof(geometry), .abi_version = COR_ABI_VERSION, .bytes = BYTES, .alignment = 64
    };
    CHECK(cor_discardable_alloc(producer, &geometry, &source_ref, &source_access) == COR_OK);
    expected = malloc(BYTES);
    CHECK(expected);
    for (size_t i = 0; i < BYTES; ++i)
        expected[i] = (uint8_t)((i * 37) ^ (i >> 8));
    memcpy(cor_discardable_data(source_access), expected, BYTES);
    uint32_t flags = 0;
    CHECK(!driver.host_flags(&flags, cor_discardable_data(source_access)));
    CHECK(flags & COR_GPU_HOST_PORTABLE);
    for (int32_t i = 0; i < count; ++i) {
        Rank* rank = &ranks[i];
        CHECK(cor_discardable_alloc(consumer, &geometry, &rank->reference, &rank->access) == COR_OK);
        CHECK(cor_discardable_lock(source_ref, &rank->source_access) == COR_OK);
        CHECK(!driver.core.context_set(rank->context));
        CHECK(!driver.stream_create(&rank->stream, 1)); /* Non-blocking CUDA stream. */
        CHECK(!driver.device_allocate(&rank->device_buffer, BYTES));
        CHECK(!driver.h2d(rank->device_buffer, cor_discardable_data(rank->source_access), BYTES, rank->stream));
        CHECK(!driver.d2h(cor_discardable_data(rank->access), rank->device_buffer, BYTES, rank->stream));
    }
    CHECK(cor_discardable_free(source_ref) == COR_OK);
    source_ref = NULL;
    CHECK(cor_discardable_unlock(source_access) == COR_OK);
    source_access = NULL;
    CHECK(cor_engine_unregister(producer) == COR_BUSY);
    for (int32_t i = 0; i < count; ++i) {
        Rank* rank = &ranks[i];
        CHECK(!driver.core.context_set(rank->context));
        CHECK(!driver.stream_synchronize(rank->stream));
        CHECK(!memcmp(cor_discardable_data(rank->access), expected, BYTES));
        CHECK(cor_discardable_unlock(rank->source_access) == COR_OK);
        rank->source_access = NULL;
        CHECK(cor_discardable_free(rank->reference) == COR_OK);
        rank->reference = NULL;
        CHECK(cor_discardable_unlock(rank->access) == COR_OK);
        rank->access = NULL;
    }
    cor_discardable_alloc_options_t joined = geometry;
    joined.bytes = (uint64_t)(count + 1) * BYTES;
    CHECK(cor_discardable_alloc(consumer, &joined, &joined_ref, &joined_access) == COR_OK);
    CHECK(!driver.host_flags(&flags, cor_discardable_data(joined_access)));
    CHECK(flags & COR_GPU_HOST_PORTABLE);
    CHECK(cor_discardable_free(joined_ref) == COR_OK);
    joined_ref = NULL;
    CHECK(cor_discardable_unlock(joined_access) == COR_OK);
    joined_access = NULL;
    cor_discardable_memory_stats_t stats = {.size = sizeof(stats), .abi_version = COR_ABI_VERSION};
    CHECK(cor_context_discardable_memory_stats(context, &stats) == COR_OK);
    CHECK(!stats.resident_bytes && !stats.protected_bytes && stats.committed_bytes <= limit);
    CHECK(stats.committed_bytes == stats.free_bytes + stats.overhead_bytes);
    CHECK(cor_engine_unregister(producer) == COR_OK);
    producer = NULL;
    CHECK(cor_engine_unregister(consumer) == COR_OK);
    consumer = NULL;
    CHECK(cor_context_destroy(context) == COR_OK);
    context = NULL;
#ifdef CORBY_TEST_RUNTIME
    CHECK(cor_runtime_destroy(runtime) == COR_OK);
    runtime = NULL;
#endif
    CHECK(!driver.core.context_get(&after) && after == ranks[count - 1].context);
    printf("DYNAMIC_GPU_PASS mode=%s devices=%d shared_bytes=%llu bytes_per_gpu=%zu portable=1 exact_dma=1 context_preserved=1\n",
#ifdef CORBY_TEST_RUNTIME
           "runtime",
#else
           "standalone",
#endif
           count, (unsigned long long)stats.committed_bytes, BYTES);
cleanup:
    /* Drain all devices before releasing any host access on an error path. */
    for (int32_t i = 0; i < count && i < MAX_DEVICES; ++i) {
        Rank* rank = &ranks[i];
        if (rank->context && driver.core.context_set)
            (void)driver.core.context_set(rank->context);
        if (rank->stream && driver.stream_synchronize)
            (void)driver.stream_synchronize(rank->stream);
    }
    for (int32_t i = 0; i < count && i < MAX_DEVICES; ++i) {
        Rank* rank = &ranks[i];
        if (rank->context && driver.core.context_set)
            (void)driver.core.context_set(rank->context);
        if (rank->stream && driver.stream_destroy)
            (void)driver.stream_destroy(rank->stream);
        if (rank->device_buffer && driver.device_release)
            (void)driver.device_release(rank->device_buffer);
        (void)cor_discardable_free(rank->reference);
        (void)cor_discardable_unlock(rank->access);
        (void)cor_discardable_unlock(rank->source_access);
    }
    (void)cor_discardable_free(source_ref);
    (void)cor_discardable_unlock(source_access);
    (void)cor_discardable_free(joined_ref);
    (void)cor_discardable_unlock(joined_access);
    (void)cor_engine_unregister(producer);
    (void)cor_engine_unregister(consumer);
    (void)cor_context_destroy(context);
#ifdef CORBY_TEST_RUNTIME
    (void)cor_runtime_destroy(runtime);
#endif
    if (driver.core.context_set)
        (void)driver.core.context_set(original);
    for (int32_t i = 0; i < count && i < MAX_DEVICES; ++i) {
        if (ranks[i].context && driver.core.primary_release)
            (void)driver.core.primary_release(ranks[i].device);
    }
    free(expected);
    dlclose(library);
    return result;
}
