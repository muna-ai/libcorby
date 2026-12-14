/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#include <pthread.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include "arena.h"

/* dlmalloc's default corruption action terminates the process. Keep detected
 * faults inside this C-only boundary and quarantine the arena instead. No C++
 * frames, locks or owned resources are unwound by this jump. */
static _Thread_local jmp_buf failure;
static void arena_fault(void) {
    longjmp(failure, 1);
}

#define MSPACES 1
#define ONLY_MSPACES 1
#define HAVE_MMAP 0
#define HAVE_MORECORE 0
#define HAVE_MREMAP 0
#define USE_LOCKS 0
#define NO_MALLINFO 1
#define NO_MALLOC_STATS 1
#define MALLOC_INSPECT_ALL 0
#define DEBUG 0
#define DLMALLOC_EXPORT static
#define CORRUPTION_ERROR_ACTION(m) arena_fault()
#define USAGE_ERROR_ACTION(m, p) arena_fault()
#define ABORT arena_fault()
#include "../third_party/dlmalloc/malloc.c"

struct cor_arena {
    mspace space;
    size_t initial_top;
    size_t overhead;
    bool poisoned;
};

static pthread_once_t initialization = PTHREAD_ONCE_INIT;

static void initialize(void) {
    (void)init_mparams();
}

bool cor_arena_fits(
    const cor_arena_t* arena,
    size_t bytes,
    size_t alignment
) {
    if (!bytes || bytes >= MAX_REQUEST || !alignment || (alignment & (alignment - 1)))
        return false;
    size_t needed = request2size(bytes);
    if (alignment > MALLOC_ALIGNMENT) {
        if (alignment < MIN_CHUNK_SIZE)
            alignment = MIN_CHUNK_SIZE;
        if (alignment >= MAX_REQUEST || bytes >= MAX_REQUEST - alignment)
            return false;
        /* Mirrors internal_memalign: the temporary chunk includes enough room
         * to split both an aligned payload and a minimum-sized leading chunk. */
        if (needed > MAX_REQUEST - alignment - MIN_CHUNK_SIZE)
            return false;
        needed = request2size(needed + alignment + MIN_CHUNK_SIZE - CHUNK_OVERHEAD);
    }
    return needed < arena->initial_top;
}

cor_status_t cor_arena_create(
    void* backing,
    size_t bytes,
    cor_arena_t** result
) {
    *result = NULL;
    cor_arena_t* arena = calloc(1, sizeof(*arena));
    if (!arena)
        return COR_OUT_OF_MEMORY;
    if (setjmp(failure)) {
        free(arena);
        return COR_INTERNAL;
    }
    if (pthread_once(&initialization, initialize)) {
        free(arena);
        return COR_INTERNAL;
    }
    arena->space = create_mspace_with_base(backing, bytes, 0);
    if (!arena->space) {
        free(arena);
        return COR_LIMIT_EXCEEDED;
    }
    arena->initial_top = ((mstate)arena->space)->topsize;
    arena->overhead = bytes - arena->initial_top;
    *result = arena;
    return COR_OK;
}

void cor_arena_destroy(cor_arena_t* arena) {
    /* The pool releases the caller-owned backing; mspace owns no external
     * segments or locks. Its control structure is inside that same backing. */
    free(arena);
}

cor_status_t cor_arena_allocate(
    cor_arena_t* arena,
    size_t bytes,
    size_t alignment,
    void** result,
    size_t* charge
) {
    *result = NULL;
    *charge = 0;
    if (arena->poisoned)
        return COR_INTERNAL;
    if (!cor_arena_fits(arena, bytes, alignment))
        return COR_LIMIT_EXCEEDED;
    if (setjmp(failure)) {
        arena->poisoned = true;
        return COR_INTERNAL;
    }
    void* data = mspace_memalign(arena->space, alignment, bytes);
    if (!data)
        return COR_BUSY;
    *charge = chunksize(mem2chunk(data));
    *result = data;
    return COR_OK;
}

cor_status_t cor_arena_release(
    cor_arena_t* arena,
    void* data
) {
    if (arena->poisoned)
        return COR_INTERNAL;
    if (setjmp(failure)) {
        arena->poisoned = true;
        return COR_INTERNAL;
    }
    mspace_free(arena->space, data);
    return COR_OK;
}

size_t cor_arena_overhead(const cor_arena_t* arena) {
    return arena->overhead;
}
