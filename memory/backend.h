/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#pragma once

#include "discardable.h"

#pragma GCC visibility push(hidden)

/* Private loader seam. Production always uses the platform loader; tests inject
 * libraries/functions without GPU hardware or a GPU SDK. The callbacks and
 * context must outlive the returned backend, including pool teardown. */
typedef struct cor_memory_loader {
    void* context;
    void* (*open)(void* context, const char* name);
    void* (*symbol)(void* context, void* library, const char* name);
    void (*close)(void* context, void* library);
} cor_memory_loader_t;

cor_status_t cor_memory_auto_backend(cor_memory_backend_t* result);
cor_status_t cor_memory_discover_backend(
    const cor_memory_loader_t* loader,
    cor_memory_backend_t* result
);

#pragma GCC visibility pop
