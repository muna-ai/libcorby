/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "memory/arena.h"

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            fprintf(stderr, "line %d: %s\n", __LINE__, #expr);                                     \
            return __LINE__;                                                                       \
        }                                                                                          \
    } while (0)

static int exercise(void) {
    const size_t capacity = 1024 * 1024;
    void* backing = malloc(capacity);
    CHECK(backing);
    cor_arena_t* arena = NULL;
    CHECK(cor_arena_create(backing, capacity, &arena) == COR_OK);
    CHECK(cor_arena_overhead(arena) > 0 && cor_arena_overhead(arena) < capacity);
    void* allocations[32] = {0};
    size_t sizes[32] = {0};
    uint32_t random = 0x51a39;
    for (uint32_t step = 0; step < 4096; ++step) {
        random = random * 1664525 + 1013904223;
        const size_t slot = (random >> 16) % 32;
        if (allocations[slot]) {
            const uint8_t* bytes = allocations[slot];
            for (size_t i = 0; i < sizes[slot]; ++i)
                CHECK(bytes[i] == (uint8_t)slot);
            CHECK(cor_arena_release(arena, allocations[slot]) == COR_OK);
        }
        sizes[slot] = 1 + (random % 8192);
        const size_t alignment = (size_t)1 << ((random >> 8) % 13);
        size_t charge = 0;
        CHECK(cor_arena_allocate(arena, sizes[slot], alignment, &allocations[slot], &charge) == COR_OK);
        CHECK((uintptr_t)allocations[slot] % alignment == 0 && charge >= sizes[slot]);
        CHECK((uintptr_t)allocations[slot] >= (uintptr_t)backing);
        CHECK((uintptr_t)allocations[slot] + sizes[slot] <= (uintptr_t)backing + capacity);
        memset(allocations[slot], (int)slot, sizes[slot]);
    }
    for (size_t i = 0; i < 32; ++i)
        CHECK(cor_arena_release(arena, allocations[i]) == COR_OK);
    void* data = (void*)(uintptr_t)1;
    size_t charge = 1;
    CHECK(cor_arena_allocate(arena, capacity, 1, &data, &charge) == COR_LIMIT_EXCEEDED);
    CHECK(!data && !charge);
    CHECK(!cor_arena_fits(arena, SIZE_MAX, 1));
    CHECK(!cor_arena_fits(arena, 1, (size_t)1 << (sizeof(size_t) * 8 - 1)));
    CHECK(!cor_arena_fits(arena, 1, 3));
    CHECK(cor_arena_allocate(arena, capacity / 2, 64, &data, &charge) == COR_OK);
    CHECK(cor_arena_release(arena, data) == COR_OK);
    cor_arena_destroy(arena);
    free(backing);
    return 0;
}

static void* worker(void* unused) {
    (void)unused;
    return (void*)(uintptr_t)exercise();
}

int main(void) {
    /* Independently created arenas race global dlmalloc initialization once. */
    pthread_t threads[8];
    for (size_t i = 0; i < 8; ++i)
        CHECK(!pthread_create(&threads[i], NULL, worker, NULL));
    for (size_t i = 0; i < 8; ++i) {
        void* result = NULL;
        CHECK(!pthread_join(threads[i], &result) && !result);
    }
    void* backing = calloc(1, 65536);
    CHECK(backing);
    cor_arena_t* arena = NULL;
    CHECK(cor_arena_create(backing, 65536, &arena) == COR_OK);
    void* data = NULL;
    size_t charge = 0;
    CHECK(cor_arena_allocate(arena, 1024, 64, &data, &charge) == COR_OK);
    memset(data, 0, 1024);
    /* A detected bad free must quarantine this arena rather than aborting the
     * process that may be serving unrelated engines. */
    ((size_t*)data)[1] = 1; /* A fake free-chunk header at an interior address. */
    CHECK(cor_arena_release(arena, (uint8_t*)data + 16) == COR_INTERNAL);
    CHECK(cor_arena_allocate(arena, 1024, 64, &data, &charge) == COR_INTERNAL);
    CHECK(!data && !charge);
    cor_arena_destroy(arena);
    free(backing);
    puts("arena: bounded aligned allocations, mixed-size stress, concurrent initialization and fault containment passed");
    return 0;
}
