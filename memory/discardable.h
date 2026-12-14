/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#pragma once

#include "corby/discardable_memory.h"

#ifdef __cplusplus
extern "C" {
#endif

#pragma GCC visibility push(hidden)

/* Private allocator ABI shared by the static client and Rust runtime. */
typedef struct cor_memory_pool cor_memory_pool_t;
typedef struct cor_memory_owner cor_memory_owner_t;
typedef struct cor_memory_ref cor_memory_ref_t;
typedef struct cor_memory_access cor_memory_access_t;

/* One contiguous region is acquired at pool creation and released at teardown.
 * The provider may retain a device import for that full lifetime; logical
 * allocations never call release. Failure must leave no acquired storage on
 * allocate and preserve storage on release. Ownership of context/destroy passes
 * to the pool only on successful creation. The granularity is a power of two. */
typedef struct cor_memory_backend {
    void* context;
    cor_status_t (*allocate)(void* context, size_t bytes, void** result);
    cor_status_t (*release)(void* context, void* data, size_t bytes);
    void (*destroy)(void* context);
    size_t granularity;
} cor_memory_backend_t;

cor_status_t cor_memory_native_backend(cor_memory_backend_t* result);
cor_status_t cor_memory_pool_create(
    uint64_t limit,
    const cor_memory_backend_t* backend,
    cor_memory_pool_t** result
);
cor_status_t cor_memory_pool_destroy(cor_memory_pool_t* pool);
cor_status_t cor_memory_owner_create(
    cor_memory_pool_t* pool,
    cor_memory_owner_t** result
);
cor_status_t cor_memory_owner_destroy(cor_memory_owner_t* owner);
cor_status_t cor_memory_owner_idle(cor_memory_owner_t* owner);
cor_status_t cor_memory_owner_retire(cor_memory_owner_t* owner);
cor_status_t cor_memory_alloc(
    cor_memory_owner_t* owner,
    const cor_discardable_alloc_options_t* options,
    cor_memory_ref_t** reference,
    cor_memory_access_t** access
);
cor_status_t cor_memory_lock(
    const cor_memory_ref_t* reference,
    cor_memory_access_t** access
);
cor_status_t cor_memory_free(cor_memory_ref_t* reference);
cor_status_t cor_memory_unlock(cor_memory_access_t* access);
void* cor_memory_data(const cor_memory_access_t* access);
cor_status_t cor_memory_stats(
    cor_memory_pool_t* pool,
    cor_discardable_memory_stats_t* result
);
cor_status_t cor_memory_usage(
    cor_memory_owner_t* owner,
    uint64_t* resident,
    uint64_t* protected_bytes
);

#pragma GCC visibility pop

#ifdef __cplusplus
}
#endif
