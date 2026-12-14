/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>

#include "memory/backend.h"
#include "memory/gpu_abi.h"

#define CHECK(expr) do {                                                                           \
    if (!(expr)) {                                                                                 \
        fprintf(stderr, "line %d: %s\n", __LINE__, #expr);                                         \
        return __LINE__;                                                                           \
    }                                                                                              \
} while (0)

typedef struct Fake {
    bool cuda;
    bool hip;
    bool versioned_hip;
    bool legacy_release;
    const char* missing;
    int32_t init_error;
    int32_t cuda_devices;
    int32_t hip_devices;
    int32_t allocation_error;
    int32_t release_error;
    int32_t retain_error;
    uint32_t sets;
    uint32_t fail_set_call;
    void* last_allocation;
    uint32_t opens;
    uint32_t closes;
    uint32_t allocations;
    uint32_t releases;
    uint32_t retains;
    uint32_t primary_releases;
    uint32_t flags;
    CorCudaContext current;
    CorCudaContext allocation_context;
    bool live;
} Fake;

static Fake* active;
static int cuda_library, hip_library, primary_context, caller_context;

static int32_t initialize(uint32_t flags) {
    return flags ? 1 : active->init_error;
}

static int32_t cuda_count(int32_t* count) {
    *count = active->cuda_devices;
    return 0;
}

static int32_t hip_count(int32_t* count) {
    *count = active->hip_devices;
    return 0;
}

static int32_t device_get(int32_t* device, int32_t ordinal) {
    *device = ordinal;
    return 0;
}

static int32_t context_get(CorCudaContext* context) {
    *context = active->current;
    return 0;
}

static int32_t context_set(CorCudaContext context) {
    if (++active->sets == active->fail_set_call)
        return 999;
    active->current = context;
    return 0;
}

static int32_t retain(CorCudaContext* context, int32_t device) {
    (void)device;
    if (active->retain_error)
        return active->retain_error;
    *context = (CorCudaContext)&primary_context;
    ++active->retains;
    return 0;
}

static int32_t release_primary(int32_t device) {
    (void)device;
    if (active->live)
        return 999;
    ++active->primary_releases;
    return 0;
}

static int32_t allocate_host(void** data, size_t bytes, uint32_t flags) {
    *data = NULL;
    if (active->allocation_error)
        return active->allocation_error;
    active->flags = flags;
    active->allocation_context = active->current;
    *data = malloc(bytes);
    if (!*data)
        return COR_GPU_OUT_OF_MEMORY;
    active->last_allocation = *data;
    ++active->allocations;
    active->live = true;
    return 0;
}

static int32_t release_host(void* data) {
    if (active->release_error)
        return active->release_error;
    ++active->releases;
    active->live = false;
    free(data);
    return 0;
}

static void* open_library(void* context, const char* name) {
    Fake* fake = context;
    if (fake->cuda && !strcmp(name, "libcuda.so.1")) {
        ++fake->opens;
        return &cuda_library;
    }
    if (fake->hip && !strcmp(name, fake->versioned_hip ? "libamdhip64.so.7" : "libamdhip64.so")) {
        ++fake->opens;
        return &hip_library;
    }
    return NULL;
}

static void close_library(void* context, void* library) {
    (void)library;
    ++((Fake*)context)->closes;
}

static void* symbol(void* context, void* library, const char* name) {
    Fake* fake = context;
    if (fake->missing && !strcmp(name, fake->missing))
        return NULL;
    if (!strcmp(name, "cuInit") || !strcmp(name, "hipInit"))
        return (void*)initialize;
    if (!strcmp(name, "cuDeviceGetCount"))
        return (void*)cuda_count;
    if (!strcmp(name, "hipGetDeviceCount"))
        return (void*)hip_count;
    if (!strcmp(name, "cuDeviceGet"))
        return (void*)device_get;
    if (!strcmp(name, "cuCtxGetCurrent"))
        return (void*)context_get;
    if (!strcmp(name, "cuCtxSetCurrent"))
        return (void*)context_set;
    if (!strcmp(name, "cuDevicePrimaryCtxRetain"))
        return (void*)retain;
    if (!strcmp(name, fake->legacy_release ? "cuDevicePrimaryCtxRelease" : "cuDevicePrimaryCtxRelease_v2"))
        return (void*)release_primary;
    if (!strcmp(name, "cuMemHostAlloc") || !strcmp(name, "hipHostMalloc"))
        return (void*)allocate_host;
    if (!strcmp(name, "cuMemFreeHost") || !strcmp(name, "hipHostFree"))
        return (void*)release_host;
    (void)library;
    return NULL;
}

static cor_status_t discover(Fake* fake, cor_memory_backend_t* backend) {
    active = fake;
    const cor_memory_loader_t loader = {
        .context = fake, .open = open_library, .symbol = symbol, .close = close_library
    };
    return cor_memory_discover_backend(&loader, backend);
}

static int exercise(bool cuda) {
    Fake fake = {
        .cuda = cuda, .hip = !cuda, .versioned_hip = !cuda, .legacy_release = cuda,
        .cuda_devices = 8, .hip_devices = 4, .current = (CorCudaContext)&caller_context
    };
    cor_memory_backend_t backend = {0};
    CHECK(discover(&fake, &backend) == COR_OK);
    CHECK(fake.opens == 1 && !fake.closes && !fake.retains);
    cor_memory_pool_t* pool = NULL;
    CHECK(cor_memory_pool_create(65536, &backend, &pool) == COR_OK);
    CHECK(fake.flags == COR_GPU_HOST_PORTABLE && fake.allocations == 1 && !fake.closes);
    CHECK(fake.current == (CorCudaContext)&caller_context);
    CHECK(fake.allocation_context == (CorCudaContext)(cuda ? &primary_context : &caller_context));
    cor_memory_owner_t *a = NULL, *b = NULL;
    CHECK(cor_memory_owner_create(pool, &a) == COR_OK && cor_memory_owner_create(pool, &b) == COR_OK);
    const cor_discardable_alloc_request_v1_t geometry = {
        .size = sizeof(geometry),
        .abi_version = COR_ABI_VERSION,
        .bytes = 32768,
        .alignment = 64
    };
    cor_memory_ref_t *ra = NULL, *rb = NULL;
    cor_memory_access_t *ta = NULL, *tb = NULL;
    CHECK(cor_memory_alloc(a, &geometry, &ra, &ta) == COR_OK);
    CHECK(cor_memory_alloc(b, &geometry, &rb, &tb) == COR_BUSY && !rb && !tb);
    CHECK(cor_memory_unlock(ta) == COR_OK);
    CHECK(cor_memory_alloc(b, &geometry, &rb, &tb) == COR_OK);
    CHECK(cor_memory_lock(ra, &ta) == COR_NOT_FOUND && !ta);
    CHECK(fake.allocations == 1 && !fake.releases && !fake.closes);
    CHECK(cor_memory_free(ra) == COR_OK && cor_memory_free(rb) == COR_OK);
    CHECK(cor_memory_unlock(tb) == COR_OK);
    CHECK(cor_memory_owner_destroy(a) == COR_OK && cor_memory_owner_destroy(b) == COR_OK);
    fake.release_error = 999;
    CHECK(cor_memory_pool_destroy(pool) == COR_UNAVAILABLE && !fake.releases && !fake.closes);
    CHECK(fake.current == (CorCudaContext)&caller_context);
    fake.release_error = 0;
    CHECK(cor_memory_pool_destroy(pool) == COR_OK);
    CHECK(fake.releases == 1 && fake.closes == 1 && !fake.live);
    CHECK(fake.retains == (uint32_t)cuda && fake.primary_releases == (uint32_t)cuda);
    CHECK(fake.current == (CorCudaContext)&caller_context);
    return 0;
}

int main(void) {
    cor_memory_backend_t backend = {0};
    Fake absent = {0};
    CHECK(discover(&absent, &backend) == COR_OK && !backend.context);
    struct rlimit original, disabled;
    CHECK(!getrlimit(RLIMIT_MEMLOCK, &original));
    disabled = original;
    disabled.rlim_cur = 0;
    CHECK(!setrlimit(RLIMIT_MEMLOCK, &disabled));
    void* data = NULL;
    CHECK(backend.allocate(backend.context, 4096, &data) == COR_OK);
    CHECK(backend.release(backend.context, data, 4096) == COR_OK);
    CHECK(!setrlimit(RLIMIT_MEMLOCK, &original));

    Fake empty = {.cuda = true};
    CHECK(discover(&empty, &backend) == COR_OK && !backend.context && empty.opens == empty.closes);
    Fake no_device = {.cuda = true, .init_error = COR_GPU_NO_DEVICE};
    CHECK(discover(&no_device, &backend) == COR_OK && !backend.context);
    Fake broken = {.cuda = true, .init_error = 803};
    CHECK(discover(&broken, &backend) == COR_UNAVAILABLE && !backend.context && broken.closes == 1);
    Fake missing = {.cuda = true, .cuda_devices = 1, .missing = "cuMemHostAlloc"};
    CHECK(discover(&missing, &backend) == COR_UNSUPPORTED && !backend.context && missing.closes == 1);
    Fake missing_hip = {.hip = true, .hip_devices = 1, .missing = "hipHostFree"};
    CHECK(discover(&missing_hip, &backend) == COR_UNSUPPORTED && !backend.context && missing_hip.closes == 1);
    Fake mixed = {.cuda = true, .hip = true, .cuda_devices = 1, .hip_devices = 1};
    CHECK(discover(&mixed, &backend) == COR_UNSUPPORTED && mixed.opens == mixed.closes);
    CHECK(exercise(true) == 0 && exercise(false) == 0);

    Fake oom = {.cuda = true, .cuda_devices = 1, .allocation_error = COR_GPU_OUT_OF_MEMORY};
    CHECK(discover(&oom, &backend) == COR_OK);
    cor_memory_pool_t* pool = NULL;
    CHECK(cor_memory_pool_create(65536, &backend, &pool) == COR_OUT_OF_MEMORY && !pool);
    /* Explicit private providers retain their context on failed pool creation. */
    backend.destroy(backend.context);
    CHECK(oom.retains == 1 && oom.primary_releases == 1 && oom.closes == 1);
    Fake retain_failed = {.cuda = true, .cuda_devices = 1, .retain_error = 999};
    CHECK(discover(&retain_failed, &backend) == COR_OK);
    CHECK(cor_memory_pool_create(65536, &backend, &pool) == COR_UNAVAILABLE && !pool);
    backend.destroy(backend.context);
    CHECK(!retain_failed.retains && !retain_failed.primary_releases && retain_failed.closes == 1);
    Fake switch_failed = {.cuda = true, .cuda_devices = 1, .fail_set_call = 1};
    CHECK(discover(&switch_failed, &backend) == COR_OK);
    CHECK(cor_memory_pool_create(65536, &backend, &pool) == COR_UNAVAILABLE && !pool);
    backend.destroy(backend.context);
    CHECK(!switch_failed.allocations && switch_failed.primary_releases == 1 && switch_failed.closes == 1);
    Fake restore_failed = {.cuda = true, .cuda_devices = 1, .fail_set_call = 2};
    CHECK(discover(&restore_failed, &backend) == COR_OK);
    CHECK(cor_memory_pool_create(65536, &backend, &pool) == COR_UNAVAILABLE && !pool);
    backend.destroy(backend.context);
    CHECK(restore_failed.allocations == 1 && restore_failed.releases == 1 && restore_failed.closes == 1);
    CHECK(!restore_failed.current);
    Fake cleanup_failed = {.cuda = true, .cuda_devices = 1, .fail_set_call = 2, .release_error = 999};
    CHECK(discover(&cleanup_failed, &backend) == COR_OK);
    CHECK(cor_memory_pool_create(65536, &backend, &pool) == COR_UNAVAILABLE && !pool);
    backend.destroy(backend.context);
    CHECK(cleanup_failed.live && !cleanup_failed.closes && !cleanup_failed.primary_releases);
    /* The failed cleanup retained all dependencies. Explicit providers can
     * retry; automatic creation deliberately quarantines this fatal failure. */
    cleanup_failed.release_error = 0;
    CHECK(backend.release(backend.context, cleanup_failed.last_allocation, 65536) == COR_OK);
    backend.destroy(backend.context);
    CHECK(!cleanup_failed.live && cleanup_failed.closes == 1 && cleanup_failed.primary_releases == 1);
    puts("backend: discovery, absent/empty/broken drivers, portable CUDA/HIP backing, context preservation, reuse, failure cleanup and loader lifetime passed");
    return 0;
}
