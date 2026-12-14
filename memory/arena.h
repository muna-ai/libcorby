/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "corby/discardable_memory.h"

#pragma GCC visibility push(hidden)

typedef struct cor_arena cor_arena_t;

/* The caller owns backing and serializes all operations. No operation obtains
 * or releases OS memory; allocation charges include the arena chunk header. */
cor_status_t cor_arena_create(
    void* backing,
    size_t bytes,
    cor_arena_t** result
);
void cor_arena_destroy(cor_arena_t* arena);
cor_status_t cor_arena_allocate(
    cor_arena_t* arena,
    size_t bytes,
    size_t alignment,
    void** result,
    size_t* charge
);
cor_status_t cor_arena_release(
    cor_arena_t* arena,
    void* data
);
bool cor_arena_fits(
    const cor_arena_t* arena,
    size_t bytes,
    size_t alignment
);
size_t cor_arena_overhead(const cor_arena_t* arena);

#pragma GCC visibility pop
