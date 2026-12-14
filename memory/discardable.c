/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "arena.h"
#include "backend.h"
#include "discardable.h"

struct cor_memory_pool {
    pthread_mutex_t mutex;
    cor_memory_backend_t backend;
    cor_arena_t* arena;
    void* backing;
    uint64_t limit;
    size_t committed;
    size_t overhead;
    uint64_t resident;
    uint64_t protected_bytes;
    uint64_t owners;
    cor_memory_ref_t* lru_first;
    cor_memory_ref_t* lru_last;
};
struct cor_memory_owner {
    cor_memory_pool_t* pool;
    uint64_t references;
    uint64_t accesses;
    uint64_t resident;
    uint64_t protected_bytes;
    bool retired;
};
struct cor_memory_ref {
    cor_memory_owner_t* owner;
    void* data;
    size_t charge;
    uint64_t accesses;
    bool owned;
    bool callback_pending;
    cor_discardable_discard_fn on_discard;
    void* discard_context;
    cor_memory_ref_t* next_callback;
    cor_memory_ref_t* previous_lru;
    cor_memory_ref_t* next_lru;
};
struct cor_memory_access {
    cor_memory_ref_t* reference;
    void* data;
};

static void remove_lru(
    cor_memory_pool_t* pool,
    cor_memory_ref_t* ref
) {
    if (ref->previous_lru)
        ref->previous_lru->next_lru = ref->next_lru;
    else
        pool->lru_first = ref->next_lru;
    if (ref->next_lru)
        ref->next_lru->previous_lru = ref->previous_lru;
    else
        pool->lru_last = ref->previous_lru;
    ref->previous_lru = NULL;
    ref->next_lru = NULL;
}

static void append_lru(
    cor_memory_pool_t* pool,
    cor_memory_ref_t* ref
) {
    ref->previous_lru = pool->lru_last;
    ref->next_lru = NULL;
    if (pool->lru_last)
        pool->lru_last->next_lru = ref;
    else
        pool->lru_first = ref;
    pool->lru_last = ref;
}

/* The final unlock of an unowned identity also comes here, before consuming its
 * token. On allocator failure the handle and accounting remain owned and the
 * poisoned arena is quarantined, rather than exposing reused storage. */
static cor_status_t discard(
    cor_memory_pool_t* pool,
    cor_memory_ref_t* ref
) {
    if (!ref->data)
        return COR_OK;
    cor_status_t status = cor_arena_release(pool->arena, ref->data);
    if (status)
        return status;
    if (ref->accesses) {
        pool->protected_bytes -= ref->charge;
        ref->owner->protected_bytes -= ref->charge;
    } else {
        remove_lru(pool, ref);
    }
    pool->resident -= ref->charge;
    ref->owner->resident -= ref->charge;
    ref->data = NULL;
    ref->charge = 0;
    return COR_OK;
}

/* The pending flag retains each weak identity until its callback returns.
 * Free reports BUSY rather than blocking on engine code or allocator reentry. */
static void notify_discarded(cor_memory_pool_t* pool, cor_memory_ref_t* pending) {
    while (pending) {
        cor_memory_ref_t* next = pending->next_callback;
        pending->on_discard(pending->discard_context);
        pthread_mutex_lock(&pool->mutex);
        pending->next_callback = NULL;
        pending->callback_pending = false;
        pthread_mutex_unlock(&pool->mutex);
        /* A concurrent successful free may now have destroyed this identity. */
        pending = next;
    }
}

cor_status_t cor_memory_pool_create(
    uint64_t limit,
    const cor_memory_backend_t* backend,
    cor_memory_pool_t** result
) {
    if (!result)
        return COR_INVALID_ARGUMENT;
    *result = NULL;
    if (!limit || limit > SIZE_MAX)
        return COR_INVALID_ARGUMENT;
    cor_memory_backend_t native = {0};
    if (!backend) {
        cor_status_t status = cor_memory_auto_backend(&native);
        if (status)
            return status;
        backend = &native;
    }
    if (!backend->allocate || !backend->release || !backend->granularity ||
        (backend->granularity & (backend->granularity - 1))) {
        if (native.destroy)
            native.destroy(native.context);
        return COR_INVALID_ARGUMENT;
    }
    size_t committed = (size_t)limit & ~(backend->granularity - 1);
    if (!committed) {
        if (native.destroy)
            native.destroy(native.context);
        return COR_LIMIT_EXCEEDED;
    }
    cor_memory_pool_t* pool = calloc(1, sizeof(*pool));
    if (!pool || pthread_mutex_init(&pool->mutex, NULL)) {
        free(pool);
        if (native.destroy)
            native.destroy(native.context);
        return COR_OUT_OF_MEMORY;
    }
    pool->backend = *backend;
    pool->limit = limit;
    cor_status_t status = backend->allocate(backend->context, committed, &pool->backing);
    if (!status) {
        status = cor_arena_create(pool->backing, committed, &pool->arena);
        if (status) {
            /* A failed OS release deliberately quarantines the backing. */
            (void)backend->release(backend->context, pool->backing, committed);
        }
    }
    if (status) {
        pthread_mutex_destroy(&pool->mutex);
        free(pool);
        if (native.destroy)
            native.destroy(native.context);
        return status;
    }
    pool->committed = committed;
    pool->overhead = cor_arena_overhead(pool->arena);
    *result = pool;
    return COR_OK;
}

cor_status_t cor_memory_pool_destroy(cor_memory_pool_t* pool) {
    if (!pool)
        return COR_OK;
    pthread_mutex_lock(&pool->mutex);
    if (pool->owners) {
        pthread_mutex_unlock(&pool->mutex);
        return COR_BUSY;
    }
    cor_status_t status = pool->backend.release(
        pool->backend.context,
        pool->backing,
        pool->committed
    );
    if (status) {
        pthread_mutex_unlock(&pool->mutex);
        return status;
    }
    cor_arena_destroy(pool->arena);
    pthread_mutex_unlock(&pool->mutex);
    pthread_mutex_destroy(&pool->mutex);
    if (pool->backend.destroy)
        pool->backend.destroy(pool->backend.context);
    free(pool);
    return COR_OK;
}

cor_status_t cor_memory_owner_create(
    cor_memory_pool_t* pool,
    cor_memory_owner_t** result
) {
    if (!result || !pool)
        return COR_INVALID_ARGUMENT;
    *result = calloc(1, sizeof(**result));
    if (!*result)
        return COR_OUT_OF_MEMORY;
    (*result)->pool = pool;
    pthread_mutex_lock(&pool->mutex);
    ++pool->owners;
    pthread_mutex_unlock(&pool->mutex);
    return COR_OK;
}

cor_status_t cor_memory_owner_idle(cor_memory_owner_t* owner) {
    if (!owner)
        return COR_OK;
    pthread_mutex_lock(&owner->pool->mutex);
    bool idle = !owner->references && !owner->accesses;
    pthread_mutex_unlock(&owner->pool->mutex);
    return idle ? COR_OK : COR_BUSY;
}

cor_status_t cor_memory_owner_retire(cor_memory_owner_t* owner) {
    if (!owner)
        return COR_OK;
    pthread_mutex_lock(&owner->pool->mutex);
    owner->retired = true;
    pthread_mutex_unlock(&owner->pool->mutex);
    return COR_OK;
}

cor_status_t cor_memory_owner_destroy(cor_memory_owner_t* owner) {
    if (!owner)
        return COR_OK;
    pthread_mutex_lock(&owner->pool->mutex);
    if (owner->references || owner->accesses) {
        pthread_mutex_unlock(&owner->pool->mutex);
        return COR_BUSY;
    }
    --owner->pool->owners;
    pthread_mutex_unlock(&owner->pool->mutex);
    free(owner);
    return COR_OK;
}

cor_status_t cor_memory_alloc(
    cor_memory_owner_t* owner,
    const cor_discardable_alloc_request_v1_t* options,
    cor_memory_ref_t** reference,
    cor_memory_access_t** access
) {
    if (reference)
        *reference = NULL;
    if (access)
        *access = NULL;
    if (!owner || !options || !reference || !access)
        return COR_INVALID_ARGUMENT;
    if (options->size < offsetof(cor_discardable_alloc_request_v1_t, on_discard))
        return COR_INVALID_ARGUMENT;
    if (options->abi_version != COR_ABI_VERSION)
        return COR_UNSUPPORTED;
    uint64_t bytes = options->bytes;
    uint64_t alignment = options->alignment;
    if (!bytes || !alignment || (alignment & (alignment - 1)))
        return COR_INVALID_ARGUMENT;
    cor_memory_pool_t* pool = owner->pool;
    if (bytes > SIZE_MAX || alignment > SIZE_MAX ||
        !cor_arena_fits(pool->arena, (size_t)bytes, (size_t)alignment))
        return COR_LIMIT_EXCEEDED;
    cor_memory_ref_t* ref = calloc(1, sizeof(*ref));
    cor_memory_access_t* token = calloc(1, sizeof(*token));
    if (!ref || !token) {
        free(ref);
        free(token);
        return COR_OUT_OF_MEMORY;
    }
    if (options->size >= offsetof(cor_discardable_alloc_request_v1_t, on_discard) + sizeof(options->on_discard))
        ref->on_discard = options->on_discard;
    if (options->size >= offsetof(cor_discardable_alloc_request_v1_t, discard_context) + sizeof(options->discard_context))
        ref->discard_context = options->discard_context;
    cor_memory_ref_t* pending = NULL;
    cor_memory_ref_t** pending_tail = &pending;
    pthread_mutex_lock(&pool->mutex);
    cor_status_t status = owner->retired ? COR_RETIRED : COR_OK;
    if (!status) {
        status = cor_arena_allocate(
            pool->arena,
            (size_t)bytes,
            (size_t)alignment,
            &ref->data,
            &ref->charge
        );
    }
    while (status == COR_BUSY && pool->lru_first) {
        cor_memory_ref_t* victim = pool->lru_first;
        status = discard(pool, victim);
        if (!status) {
            if (victim->on_discard) {
                victim->callback_pending = true;
                *pending_tail = victim;
                pending_tail = &victim->next_callback;
            }
            status = cor_arena_allocate(
                pool->arena,
                (size_t)bytes,
                (size_t)alignment,
                &ref->data,
                &ref->charge
            );
        }
    }
    if (!status) {
        ref->owner = owner;
        ref->accesses = 1;
        ref->owned = true;
        token->reference = ref;
        token->data = ref->data;
        ++owner->references;
        ++owner->accesses;
        owner->resident += ref->charge;
        owner->protected_bytes += ref->charge;
        pool->resident += ref->charge;
        pool->protected_bytes += ref->charge;
        *reference = ref;
        *access = token;
    }
    pthread_mutex_unlock(&pool->mutex);
    notify_discarded(pool, pending);
    if (status) {
        free(ref);
        free(token);
    }
    return status;
}

cor_status_t cor_memory_lock(
    const cor_memory_ref_t* reference,
    cor_memory_access_t** access
) {
    if (!access)
        return COR_INVALID_ARGUMENT;
    *access = NULL;
    if (!reference)
        return COR_INVALID_ARGUMENT;
    cor_memory_access_t* token = calloc(1, sizeof(*token));
    if (!token)
        return COR_OUT_OF_MEMORY;
    cor_memory_ref_t* ref = (cor_memory_ref_t*)reference;
    cor_memory_pool_t* pool = ref->owner->pool;
    pthread_mutex_lock(&pool->mutex);
    if (!ref->data) {
        pthread_mutex_unlock(&pool->mutex);
        free(token);
        return COR_NOT_FOUND;
    }
    if (!ref->accesses) {
        remove_lru(pool, ref);
        pool->protected_bytes += ref->charge;
        ref->owner->protected_bytes += ref->charge;
    }
    ++ref->accesses;
    ++ref->owner->accesses;
    token->reference = ref;
    token->data = ref->data;
    pthread_mutex_unlock(&pool->mutex);
    *access = token;
    return COR_OK;
}

cor_status_t cor_memory_free(cor_memory_ref_t* ref) {
    if (!ref)
        return COR_OK;
    cor_memory_pool_t* pool = ref->owner->pool;
    pthread_mutex_lock(&pool->mutex);
    if (ref->callback_pending) {
        pthread_mutex_unlock(&pool->mutex);
        return COR_BUSY;
    }
    if (!ref->accesses) {
        cor_status_t status = discard(pool, ref);
        if (status) {
            pthread_mutex_unlock(&pool->mutex);
            return status;
        }
    }
    ref->owned = false;
    --ref->owner->references;
    bool destroy = !ref->accesses;
    pthread_mutex_unlock(&pool->mutex);
    if (destroy)
        free(ref);
    return COR_OK;
}

cor_status_t cor_memory_unlock(cor_memory_access_t* token) {
    if (!token)
        return COR_OK;
    cor_memory_ref_t* ref = token->reference;
    cor_memory_pool_t* pool = ref->owner->pool;
    pthread_mutex_lock(&pool->mutex);
    if (ref->accesses == 1 && !ref->owned) {
        cor_status_t status = discard(pool, ref);
        if (status) {
            pthread_mutex_unlock(&pool->mutex);
            return status;
        }
    }
    --ref->accesses;
    --ref->owner->accesses;
    if (!ref->accesses && ref->owned) {
        pool->protected_bytes -= ref->charge;
        ref->owner->protected_bytes -= ref->charge;
        append_lru(pool, ref);
    }
    bool destroy = !ref->owned && !ref->accesses;
    pthread_mutex_unlock(&pool->mutex);
    free(token);
    if (destroy)
        free(ref);
    return COR_OK;
}

void* cor_memory_data(const cor_memory_access_t* access) {
    return access ? access->data : NULL;
}

cor_status_t cor_memory_stats(
    cor_memory_pool_t* pool,
    cor_discardable_memory_stats_t* result
) {
    if (!pool || !result || result->size < 8)
        return COR_INVALID_ARGUMENT;
    if (result->abi_version != COR_ABI_VERSION)
        return COR_UNSUPPORTED;
    uint32_t size = result->size;
    pthread_mutex_lock(&pool->mutex);
    cor_discardable_memory_stats_t value = {
        .size = sizeof(value),
        .abi_version = COR_ABI_VERSION,
        .limit_bytes = pool->limit,
        .committed_bytes = pool->committed,
        .resident_bytes = pool->resident,
        .protected_bytes = pool->protected_bytes,
        .free_bytes = pool->committed - pool->overhead - pool->resident,
        .overhead_bytes = pool->overhead
    };
    memcpy(result, &value, size < sizeof(value) ? size : sizeof(value));
    pthread_mutex_unlock(&pool->mutex);
    return COR_OK;
}

cor_status_t cor_memory_usage(
    cor_memory_owner_t* owner,
    uint64_t* resident,
    uint64_t* protected_bytes
) {
    if (!owner || !resident || !protected_bytes || resident == protected_bytes)
        return COR_INVALID_ARGUMENT;
    pthread_mutex_lock(&owner->pool->mutex);
    *resident = owner->resident;
    *protected_bytes = owner->protected_bytes;
    pthread_mutex_unlock(&owner->pool->mutex);
    return COR_OK;
}
