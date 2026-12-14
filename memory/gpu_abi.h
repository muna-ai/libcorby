/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#pragma once

#include <stddef.h>
#include <stdint.h>

/* Minimal stable C ABI declarations, not SDK dependencies. Only the listed
 * exported symbols are loaded; versioned release uses its exact symbol name.
 * CUDA: docs.nvidia.com/cuda/cuda-driver-api/{group__CUDA__MEM,
 *       group__CUDA__PRIMARY__CTX,group__CUDA__CTX}.html
 * HIP: ROCm/HIP include/hip/hip_runtime_api.h (host allocation/runtime API).
 * Corby supports POSIX LP64 targets; these APIs use 32-bit int/enums, unsigned
 * 32-bit flags, size_t byte counts and opaque context pointers on those targets. */
typedef struct CUctx_st* CorCudaContext;

typedef struct CorCudaApi {
    int32_t (*init)(uint32_t flags);
    int32_t (*device_count)(int32_t* count);
    int32_t (*device_get)(int32_t* device, int32_t ordinal);
    int32_t (*context_get)(CorCudaContext* context);
    int32_t (*context_set)(CorCudaContext context);
    int32_t (*primary_retain)(CorCudaContext* context, int32_t device);
    int32_t (*primary_release)(int32_t device);
    int32_t (*host_allocate)(void** data, size_t bytes, uint32_t flags);
    int32_t (*host_release)(void* data);
} CorCudaApi;

typedef struct CorHipApi {
    int32_t (*init)(uint32_t flags);
    int32_t (*device_count)(int32_t* count);
    int32_t (*host_allocate)(void** data, size_t bytes, uint32_t flags);
    int32_t (*host_release)(void* data);
} CorHipApi;

#define COR_GPU_SUCCESS INT32_C(0)
#define COR_GPU_OUT_OF_MEMORY INT32_C(2)
#define COR_GPU_NO_DEVICE INT32_C(100)
#define COR_GPU_HOST_PORTABLE UINT32_C(1)
