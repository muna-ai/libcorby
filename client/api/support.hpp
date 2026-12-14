/* 
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#pragma once

#include <new>
#include <stdexcept>

#include "corby/discardable_memory.h"
#include "transport/protocol.hpp"

namespace corby::client {

template <typename F>
cor_status_t protect(F&& f) noexcept {
    try {
        return f();
    } catch (const std::bad_alloc&) {
        return COR_OUT_OF_MEMORY;
    } catch (const std::invalid_argument&) {
        return COR_INVALID_ARGUMENT;
    } catch (...) {
        return COR_INTERNAL;
    }
}

cor_status_t create_standalone_context(
    uint64_t required_features,
    uint64_t host_memory_limit_bytes,
    cor_context_t** result
);

cor_status_t prefix(
    const void* value,
    size_t minimum,
    uint32_t& size
);
cor_status_t copy_stats(
    Buffer& body,
    cor_engine_stats_t* out
);
cor_status_t copy_label(
    Buffer& body,
    char* out,
    uint32_t capacity,
    uint32_t* needed
);

} // namespace corby::client
