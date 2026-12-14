/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#include "discardable.h"

static cor_status_t allocate_pages(
    void* context,
    size_t bytes,
    void** result
) {
    (void)context;
    *result = NULL;
    void* data = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (data == MAP_FAILED)
        return COR_OUT_OF_MEMORY;
    *result = data;
    return COR_OK;
}

static cor_status_t release_pages(
    void* context,
    void* data,
    size_t bytes
) {
    (void)context;
    /* All owners have drained; arena-wide imports must end before release. */
    return munmap(data, bytes) ? COR_INTERNAL : COR_OK;
}

cor_status_t cor_memory_native_backend(cor_memory_backend_t* result) {
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0)
        return COR_INTERNAL;
    *result = (cor_memory_backend_t){
        .context = NULL,
        .allocate = allocate_pages,
        .release = release_pages,
        .destroy = NULL,
        .granularity = (size_t)page_size
    };
    return COR_OK;
}
