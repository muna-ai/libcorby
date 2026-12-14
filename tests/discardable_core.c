/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "memory/discardable.h"

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            fprintf(stderr, "line %d: %s\n", __LINE__, #expr);                                     \
            return __LINE__;                                                                       \
        }                                                                                          \
    } while (0)

#define CAPACITY UINT64_C(65536)

typedef struct Backing {
    uint32_t allocations;
    uint32_t releases;
    int fail_allocate;
    int fail_release;
} Backing;

static cor_status_t allocate(
    void* context,
    size_t bytes,
    void** result
) {
    Backing* backing = context;
    *result = NULL;
    if (backing->fail_allocate)
        return COR_OUT_OF_MEMORY;
    *result = malloc(bytes);
    if (!*result)
        return COR_OUT_OF_MEMORY;
    ++backing->allocations;
    return COR_OK;
}

static cor_status_t release(
    void* context,
    void* data,
    size_t bytes
) {
    (void)bytes;
    Backing* backing = context;
    if (backing->fail_release)
        return COR_INTERNAL;
    ++backing->releases;
    free(data);
    return COR_OK;
}

static cor_discardable_memory_stats_t snapshot(cor_memory_pool_t* pool) {
    cor_discardable_memory_stats_t result = {
        .size = sizeof(result), .abi_version = COR_ABI_VERSION
    };
    if (cor_memory_stats(pool, &result))
        result.size = 0;
    return result;
}

static void count_discard(void* opaque) {
    ++*(uint32_t*)opaque;
}

static int legacy_allocation_prefix(cor_memory_pool_t* pool, cor_memory_owner_t* owner) {
    uint32_t calls = 0;
    const cor_discardable_alloc_request_v1_t options = {
        .size = offsetof(cor_discardable_alloc_request_v1_t, on_discard),
        .abi_version = COR_ABI_VERSION,
        .bytes = snapshot(pool).free_bytes * 3 / 8,
        .alignment = 1,
        /* Bytes after the old prefix must not be read, even if nonzero. */
        .on_discard = count_discard, .discard_context = &calls
    };
    cor_memory_ref_t *a = NULL, *b = NULL, *c = NULL;
    cor_memory_access_t *ta = NULL, *tb = NULL, *tc = NULL;
    CHECK(cor_memory_alloc(owner, &options, &a, &ta) == COR_OK);
    CHECK(cor_memory_unlock(ta) == COR_OK);
    CHECK(cor_memory_alloc(owner, &options, &b, &tb) == COR_OK);
    CHECK(cor_memory_alloc(owner, &options, &c, &tc) == COR_OK);
    CHECK(cor_memory_lock(a, &ta) == COR_NOT_FOUND && calls == 0);
    CHECK(cor_memory_free(a) == COR_OK);
    CHECK(cor_memory_free(b) == COR_OK && cor_memory_unlock(tb) == COR_OK);
    CHECK(cor_memory_free(c) == COR_OK && cor_memory_unlock(tc) == COR_OK);
    return 0;
}

static int fragmentation(
    cor_memory_pool_t* pool,
    cor_memory_owner_t* owner
) {
    const cor_discardable_alloc_request_v1_t small = {
        .size = sizeof(small), .abi_version = COR_ABI_VERSION, .bytes = 4096, .alignment = 64
    };
    cor_discardable_alloc_request_v1_t large = small;
    large.bytes = 8192;
    cor_memory_ref_t* refs[32] = {0};
    cor_memory_access_t* accesses[32] = {0};
    size_t count = 0;
    for (; count < 32; ++count) {
        cor_status_t status = cor_memory_alloc(owner, &small, &refs[count], &accesses[count]);
        if (status == COR_BUSY)
            break;
        CHECK(status == COR_OK);
        memset(cor_memory_data(accesses[count]), (int)count, 4096);
    }
    CHECK(count > 8 && count < 32);
    for (size_t i = 0; i < count; i += 2) {
        CHECK(cor_memory_free(refs[i]) == COR_OK);
        CHECK(cor_memory_unlock(accesses[i]) == COR_OK);
        refs[i] = NULL;
        accesses[i] = NULL;
    }
    CHECK(snapshot(pool).free_bytes > large.bytes);
    cor_memory_ref_t* joined = NULL;
    cor_memory_access_t* token = NULL;
    CHECK(cor_memory_alloc(owner, &large, &joined, &token) == COR_BUSY && !joined && !token);
    /* Free the middle chunk to coalesce three adjacent holes, without moving
     * the protected allocations on either side or obtaining more backing. */
    CHECK(cor_memory_free(refs[1]) == COR_OK && cor_memory_unlock(accesses[1]) == COR_OK);
    refs[1] = NULL;
    accesses[1] = NULL;
    CHECK(cor_memory_alloc(owner, &large, &joined, &token) == COR_OK);
    memset(cor_memory_data(token), 0xee, 8192);
    for (size_t i = 0; i < count; ++i) {
        if (accesses[i])
            CHECK(((uint8_t*)cor_memory_data(accesses[i]))[4095] == (uint8_t)i);
        CHECK(cor_memory_free(refs[i]) == COR_OK && cor_memory_unlock(accesses[i]) == COR_OK);
    }
    CHECK(cor_memory_free(joined) == COR_OK && cor_memory_unlock(token) == COR_OK);
    return 0;
}

int main(void) {
    Backing backing = {0};
    cor_memory_backend_t backend = {
        .context = &backing, .allocate = allocate, .release = release, .granularity = 64
    };
    cor_memory_pool_t* pool = NULL;
    CHECK(cor_memory_pool_create(CAPACITY + 31, &backend, &pool) == COR_OK);
    cor_discardable_memory_stats_t initial = snapshot(pool);
    CHECK(initial.size && initial.committed_bytes == CAPACITY && initial.overhead_bytes > 0);
    CHECK(initial.free_bytes + initial.overhead_bytes == CAPACITY && !initial.resident_bytes);
    CHECK(backing.allocations == 1 && !backing.releases);
    /* Logical allocation must never call the backing provider again. */
    backing.fail_allocate = 1;
    cor_memory_owner_t *a = NULL, *b = NULL;
    CHECK(cor_memory_owner_create(pool, &a) == COR_OK);
    CHECK(cor_memory_owner_create(pool, &b) == COR_OK);
    CHECK(cor_memory_pool_destroy(pool) == COR_BUSY);
    const cor_discardable_alloc_request_v1_t options = {
        .size = sizeof(options), .abi_version = COR_ABI_VERSION, .bytes = 24576, .alignment = 64
    };
    cor_memory_ref_t *ra = NULL, *rb = NULL, *rc = NULL;
    cor_memory_access_t *ta = NULL, *tb = NULL, *tc = NULL;
    CHECK(cor_memory_alloc(a, &options, &ra, &ta) == COR_OK);
    CHECK((uintptr_t)cor_memory_data(ta) % 64 == 0);
    memset(cor_memory_data(ta), 0x51, options.bytes);
    CHECK(cor_memory_lock(ra, &tb) == COR_OK && tb != ta);
    CHECK(cor_memory_data(tb) == cor_memory_data(ta));
    cor_discardable_memory_stats_t stats = snapshot(pool);
    CHECK(stats.resident_bytes >= options.bytes && stats.protected_bytes == stats.resident_bytes);
    CHECK(stats.committed_bytes == stats.resident_bytes + stats.free_bytes + stats.overhead_bytes);
    uint64_t resident = 0, protected_bytes = 0;
    CHECK(cor_memory_usage(a, &resident, &protected_bytes) == COR_OK);
    CHECK(resident == stats.resident_bytes && protected_bytes == resident);
    CHECK(cor_memory_owner_destroy(a) == COR_BUSY);
    CHECK(cor_memory_free(ra) == COR_OK && cor_memory_unlock(ta) == COR_OK);
    CHECK(((uint8_t*)cor_memory_data(tb))[options.bytes - 1] == 0x51);
    CHECK(cor_memory_owner_idle(a) == COR_BUSY);
    CHECK(cor_memory_unlock(tb) == COR_OK && cor_memory_owner_idle(a) == COR_OK);
    CHECK(snapshot(pool).free_bytes == initial.free_bytes);

    CHECK(cor_memory_alloc(a, &options, &ra, &ta) == COR_OK);
    memset(cor_memory_data(ta), 0x31, options.bytes);
    CHECK(cor_memory_unlock(ta) == COR_OK);
    CHECK(cor_memory_alloc(b, &options, &rb, &tb) == COR_OK);
    CHECK(cor_memory_unlock(tb) == COR_OK);
    cor_discardable_alloc_request_v1_t impossible = options;
    impossible.bytes = CAPACITY;
    CHECK(cor_memory_alloc(a, &impossible, &rc, &tc) == COR_LIMIT_EXCEEDED && !rc && !tc);
    CHECK(cor_memory_lock(rb, &tb) == COR_OK && cor_memory_unlock(tb) == COR_OK);
    CHECK(cor_memory_lock(ra, &ta) == COR_OK && cor_memory_unlock(ta) == COR_OK);
    /* A is MRU. Reassign B's storage to A, retaining B's permanently missing identity. */
    CHECK(cor_memory_alloc(a, &options, &rc, &tc) == COR_OK);
    tb = (cor_memory_access_t*)(uintptr_t)1;
    CHECK(cor_memory_lock(rb, &tb) == COR_NOT_FOUND && !tb);
    CHECK(cor_memory_lock(ra, &ta) == COR_OK);
    CHECK(((uint8_t*)cor_memory_data(ta))[options.bytes - 1] == 0x31);
    cor_memory_ref_t* failed_ref = (cor_memory_ref_t*)(uintptr_t)1;
    cor_memory_access_t* failed_access = (cor_memory_access_t*)(uintptr_t)1;
    CHECK(cor_memory_alloc(b, &options, &failed_ref, &failed_access) == COR_BUSY);
    CHECK(!failed_ref && !failed_access);
    CHECK(cor_memory_usage(b, &resident, &protected_bytes) == COR_OK && !resident && !protected_bytes);
    CHECK(cor_memory_unlock(ta) == COR_OK && cor_memory_unlock(tc) == COR_OK);
    CHECK(cor_memory_free(ra) == COR_OK && cor_memory_free(rb) == COR_OK && cor_memory_free(rc) == COR_OK);
    CHECK(fragmentation(pool, a) == 0);
    CHECK(legacy_allocation_prefix(pool, a) == 0);
    CHECK(backing.allocations == 1 && !backing.releases);
    CHECK(snapshot(pool).free_bytes == initial.free_bytes);

    struct SmallStats {
        uint32_t size, abi;
        uint64_t limit, sentinel;
    } small = {.size = 16, .abi = COR_ABI_VERSION, .sentinel = UINT64_MAX};
    CHECK(cor_memory_stats(pool, (cor_discardable_memory_stats_t*)&small) == COR_OK);
    CHECK(small.size == sizeof(stats) && small.limit == CAPACITY + 31 && small.sentinel == UINT64_MAX);
    cor_discardable_alloc_request_v1_t invalid = options;
    invalid.alignment = 3;
    CHECK(cor_memory_alloc(a, &invalid, &ra, &ta) == COR_INVALID_ARGUMENT && !ra && !ta);
    invalid = options;
    invalid.bytes = UINT64_MAX;
    CHECK(cor_memory_alloc(a, &invalid, &ra, &ta) == COR_LIMIT_EXCEEDED && !ra && !ta);
    invalid = options;
    invalid.abi_version = 2;
    CHECK(cor_memory_alloc(a, &invalid, &ra, &ta) == COR_UNSUPPORTED);
    invalid = options;
    invalid.bytes = 0;
    CHECK(cor_memory_alloc(a, &invalid, &ra, &ta) == COR_INVALID_ARGUMENT);
    invalid = options;
    invalid.size = 8;
    CHECK(cor_memory_alloc(a, &invalid, &ra, &ta) == COR_INVALID_ARGUMENT);
    CHECK(cor_memory_owner_retire(a) == COR_OK);
    CHECK(cor_memory_alloc(a, &options, &ra, &ta) == COR_RETIRED);
    CHECK(cor_memory_owner_destroy(a) == COR_OK && cor_memory_owner_destroy(b) == COR_OK);
    backing.fail_release = 1;
    CHECK(cor_memory_pool_destroy(pool) == COR_INTERNAL);
    CHECK(snapshot(pool).committed_bytes == CAPACITY);
    /* A failed teardown keeps the entire arena usable and can be retried. */
    CHECK(cor_memory_owner_create(pool, &a) == COR_OK);
    CHECK(cor_memory_alloc(a, &options, &ra, &ta) == COR_OK);
    CHECK(cor_memory_unlock(ta) == COR_OK && cor_memory_free(ra) == COR_OK);
    CHECK(cor_memory_owner_destroy(a) == COR_OK);
    backing.fail_release = 0;
    CHECK(cor_memory_pool_destroy(pool) == COR_OK);
    CHECK(backing.allocations == 1 && backing.releases == 1);

    pool = (cor_memory_pool_t*)(uintptr_t)1;
    CHECK(cor_memory_pool_create(CAPACITY, &backend, &pool) == COR_OUT_OF_MEMORY && !pool);
    backing.fail_allocate = 0;
    CHECK(cor_memory_pool_create(64, &backend, &pool) == COR_LIMIT_EXCEEDED && !pool);
    CHECK(backing.allocations == backing.releases);
    puts("discardable core: fixed backing, LRU, protected lifetime, splitting/coalescing, fragmentation, accounting and failures passed");
    return 0;
}
