/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "backend.h"
#include "gpu_abi.h"

typedef struct GpuBackend {
    cor_memory_loader_t loader;
    void* library;
    const char* name;
    int32_t devices;
    int32_t device;
    bool arena_live;
    CorCudaContext primary;
    CorCudaApi cuda;
    CorHipApi hip;
} GpuBackend;

static cor_status_t gpu_error(
    const GpuBackend* backend,
    const char* operation,
    int32_t error
) {
    fprintf(stderr, "Corby: %s %s failed (driver status %d)\n", backend->name, operation, error);
    return error == COR_GPU_OUT_OF_MEMORY ? COR_OUT_OF_MEMORY : COR_UNAVAILABLE;
}

static void destroy_gpu(void* context) {
    GpuBackend* backend = context;
    if (backend->arena_live) {
        fprintf(stderr, "Corby: %s arena cleanup failed; retaining backing and loader (quarantined)\n", backend->name);
        return;
    }
    if (backend->primary) {
        int32_t error = backend->cuda.primary_release(backend->device);
        if (error) {
            /* Keep the loader reference and backend alive after a failed release;
             * unloading code behind a live primary-context reference is unsafe. */
            (void)gpu_error(backend, "release primary context (quarantined)", error);
            return;
        }
    }
    backend->loader.close(backend->loader.context, backend->library);
    free(backend);
}

static cor_status_t allocate_cuda(
    void* context,
    size_t bytes,
    void** result
) {
    GpuBackend* backend = context;
    *result = NULL;
    CorCudaContext previous = NULL;
    int32_t error = backend->cuda.context_get(&previous);
    if (error)
        return gpu_error(backend, "get current context", error);
    if (!backend->primary) {
        CorCudaContext retained = NULL;
        error = backend->cuda.primary_retain(&retained, backend->device);
        if (error)
            return gpu_error(backend, "retain primary context", error);
        backend->primary = retained;
    }
    error = backend->cuda.context_set(backend->primary);
    if (error)
        return gpu_error(backend, "set allocation context", error);
    void* data = NULL;
    error = backend->cuda.host_allocate(&data, bytes, COR_GPU_HOST_PORTABLE);
    if (!error)
        backend->arena_live = true;
    int32_t restore_error = backend->cuda.context_set(previous);
    if (restore_error) {
        (void)gpu_error(backend, "restore caller context", restore_error);
        if (!error) {
            /* The allocation was not published. Clean it up while its retained
             * context is available; a failed cleanup keeps the backend loaded. */
            (void)backend->cuda.context_set(backend->primary);
            int32_t cleanup_error = backend->cuda.host_release(data);
            if (cleanup_error) {
                (void)gpu_error(backend, "cleanup unpublished arena (quarantined)", cleanup_error);
                /* Retain the backend/library/context together on this fatal
                 * cleanup path. The caller still receives no allocation. */
                backend->arena_live = true;
            }
            if (!cleanup_error)
                backend->arena_live = false;
            (void)backend->cuda.context_set(previous);
        }
        return COR_UNAVAILABLE;
    }
    if (error)
        return gpu_error(backend, "allocate portable arena", error);
    *result = data;
    fprintf(stderr, "Corby: discardable backing=cuda bytes=%zu visible_devices=%d\n", bytes, backend->devices);
    return COR_OK;
}

static cor_status_t release_cuda(
    void* context,
    void* data,
    size_t bytes
) {
    (void)bytes;
    GpuBackend* backend = context;
    CorCudaContext previous = NULL;
    int32_t error = backend->cuda.context_get(&previous);
    if (error)
        return gpu_error(backend, "get teardown context", error);
    error = backend->cuda.context_set(backend->primary);
    if (error)
        return gpu_error(backend, "set teardown context", error);
    error = backend->cuda.host_release(data);
    if (!error)
        backend->arena_live = false;
    int32_t restore_error = backend->cuda.context_set(previous);
    if (restore_error)
        (void)gpu_error(backend, "restore caller context after release", restore_error);
    /* Once host_release succeeds, ownership has ended. Returning an error only
     * for context restoration would invite a retry and double-free the arena. */
    return error ? gpu_error(backend, "release arena", error) : COR_OK;
}

static cor_status_t allocate_hip(
    void* context,
    size_t bytes,
    void** result
) {
    GpuBackend* backend = context;
    *result = NULL;
    int32_t error = backend->hip.host_allocate(result, bytes, COR_GPU_HOST_PORTABLE);
    if (error) {
        *result = NULL;
        return gpu_error(backend, "allocate portable arena", error);
    }
    backend->arena_live = true;
    /* HIP owns its runtime contexts. No deprecated context API, device switch
     * or reset is needed for a portable host allocation. */
    fprintf(stderr, "Corby: discardable backing=hip bytes=%zu visible_devices=%d\n", bytes, backend->devices);
    return COR_OK;
}

static cor_status_t release_hip(
    void* context,
    void* data,
    size_t bytes
) {
    (void)bytes;
    GpuBackend* backend = context;
    int32_t error = backend->hip.host_release(data);
    if (!error)
        backend->arena_live = false;
    return error ? gpu_error(backend, "release arena", error) : COR_OK;
}

/* dlsym returns object pointers on POSIX. Copying their representation avoids
 * aliasing a function-pointer field through void**. */
#define LOAD(api, field, symbol_name) do {                                                          \
    void* address = loader->symbol(loader->context, backend->library, symbol_name);                   \
    _Static_assert(sizeof((api).field) == sizeof(address), "POSIX function pointer representation"); \
    memcpy(&(api).field, &address, sizeof(address));                                                 \
    if (!(api).field) {                                                                             \
        fprintf(stderr, "Corby: %s missing required symbol %s\n", backend->name, symbol_name);        \
        status = COR_UNSUPPORTED;                                                                  \
        goto fail;                                                                                 \
    }                                                                                              \
} while (0)

static cor_status_t probe(
    const cor_memory_loader_t* loader,
    bool cuda,
    GpuBackend** result
) {
    *result = NULL;
    void* library = loader->open(loader->context, cuda ? "libcuda.so.1" : "libamdhip64.so");
    if (!library && !cuda) {
        /* ROCm runtime packages can ship only a versioned SONAME. Prefer the
         * unversioned library, then the explicitly supported major ABIs. */
        library = loader->open(loader->context, "libamdhip64.so.7");
        if (!library)
            library = loader->open(loader->context, "libamdhip64.so.6");
    }
    if (!library)
        return COR_NOT_FOUND;
    GpuBackend* backend = calloc(1, sizeof(*backend));
    if (!backend) {
        loader->close(loader->context, library);
        return COR_OUT_OF_MEMORY;
    }
    backend->loader = *loader;
    backend->library = library;
    backend->name = cuda ? "cuda" : "hip";
    cor_status_t status = COR_OK;
    int32_t error;
    if (cuda) {
        LOAD(backend->cuda, init, "cuInit");
        LOAD(backend->cuda, device_count, "cuDeviceGetCount");
        error = backend->cuda.init(0);
        if (!error)
            error = backend->cuda.device_count(&backend->devices);
    } else {
        LOAD(backend->hip, init, "hipInit");
        LOAD(backend->hip, device_count, "hipGetDeviceCount");
        error = backend->hip.init(0);
        if (!error)
            error = backend->hip.device_count(&backend->devices);
    }
    if (error == COR_GPU_NO_DEVICE || (!error && !backend->devices)) {
        status = COR_NOT_FOUND;
        goto fail;
    }
    if (error || backend->devices < 0) {
        status = gpu_error(backend, "initialize/enumerate", error);
        goto fail;
    }
    if (cuda) {
        LOAD(backend->cuda, device_get, "cuDeviceGet");
        LOAD(backend->cuda, context_get, "cuCtxGetCurrent");
        LOAD(backend->cuda, context_set, "cuCtxSetCurrent");
        LOAD(backend->cuda, primary_retain, "cuDevicePrimaryCtxRetain");
        /* Both exports have the same C signature. Prefer current release
         * semantics; support drivers that expose only the older symbol. */
        void* address = loader->symbol(loader->context, library, "cuDevicePrimaryCtxRelease_v2");
        if (!address)
            address = loader->symbol(loader->context, library, "cuDevicePrimaryCtxRelease");
        memcpy(&backend->cuda.primary_release, &address, sizeof(address));
        if (!backend->cuda.primary_release) {
            status = COR_UNSUPPORTED;
            goto fail;
        }
        LOAD(backend->cuda, host_allocate, "cuMemHostAlloc");
        LOAD(backend->cuda, host_release, "cuMemFreeHost");
        error = backend->cuda.device_get(&backend->device, 0);
        if (error) {
            status = gpu_error(backend, "get allocation device", error);
            goto fail;
        }
    } else {
        LOAD(backend->hip, host_allocate, "hipHostMalloc");
        LOAD(backend->hip, host_release, "hipHostFree");
    }
    *result = backend;
    return COR_OK;
fail:
    destroy_gpu(backend);
    return status;
}

cor_status_t cor_memory_discover_backend(
    const cor_memory_loader_t* loader,
    cor_memory_backend_t* result
) {
    if (!loader || !loader->open || !loader->symbol || !loader->close || !result)
        return COR_INVALID_ARGUMENT;
    memset(result, 0, sizeof(*result));
    GpuBackend *cuda = NULL, *hip = NULL;
    cor_status_t cuda_status = probe(loader, true, &cuda);
    cor_status_t hip_status = probe(loader, false, &hip);
    cor_status_t status = COR_OK;
    if (cuda_status != COR_OK && cuda_status != COR_NOT_FOUND)
        status = cuda_status;
    else if (hip_status != COR_OK && hip_status != COR_NOT_FOUND)
        status = hip_status;
    else if (cuda && hip) {
        fprintf(stderr, "Corby: mixed usable CUDA/HIP hardware requires a shared import strategy\n");
        status = COR_UNSUPPORTED;
    }
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0)
        status = COR_INTERNAL;
    if (status) {
        if (cuda)
            destroy_gpu(cuda);
        if (hip)
            destroy_gpu(hip);
        return status;
    }
    GpuBackend* gpu = cuda ? cuda : hip;
    if (!gpu)
        return cor_memory_native_backend(result);
    *result = (cor_memory_backend_t){
        .context = gpu,
        .allocate = cuda ? allocate_cuda : allocate_hip,
        .release = cuda ? release_cuda : release_hip,
        .destroy = destroy_gpu,
        .granularity = (size_t)page
    };
    return COR_OK;
}

/* CUDA/HIP providers target Linux; other supported hosts use native backing. */
#if defined(__linux__)
static void* open_library(
    void* context,
    const char* name
) {
    (void)context;
    return dlopen(name, RTLD_NOW | RTLD_LOCAL);
}

static void* find_symbol(
    void* context,
    void* library,
    const char* name
) {
    (void)context;
    (void)dlerror();
    void* address = dlsym(library, name);
    return dlerror() ? NULL : address;
}

static void close_library(
    void* context,
    void* library
) {
    (void)context;
    (void)dlclose(library);
}

#endif

cor_status_t cor_memory_auto_backend(cor_memory_backend_t* result) {
#if defined(__linux__)
    const cor_memory_loader_t loader = {
        .open = open_library, .symbol = find_symbol, .close = close_library
    };
    return cor_memory_discover_backend(&loader, result);
#else
    return cor_memory_native_backend(result);
#endif
}
