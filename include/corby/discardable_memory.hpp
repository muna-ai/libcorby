/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#pragma once

#include "corby/corby.hpp"
#include "corby/discardable_memory.h"

namespace corby::discardable {

/** Move-only protection. Finish DMA and release device imports before destruction. */
class Access : public Handle<cor_discardable_access_t, cor_discardable_unlock> {
public:
    using Handle::Handle;
    void* data() const noexcept {
        return cor_discardable_data(get());
    }
};

class Reference : public Handle<cor_discardable_ref_t, cor_discardable_free> {
public:
    using Handle::Handle;
    Result<Access> lock() const noexcept {
        cor_discardable_access_t* raw = nullptr;
        const auto status = cor_discardable_lock(get(), &raw);
        return { .status = status, .value = Access(raw) };
    }
};

struct Allocation {
    Reference reference;
    Access access;
};

inline Result<Allocation>
allocate(
    const cor_engine_t* engine,
    uint64_t bytes,
    const cor_discardable_alloc_options_t* options = nullptr
) noexcept {
    cor_discardable_ref_t* reference = nullptr;
    cor_discardable_access_t* access = nullptr;
    const auto status = cor_discardable_alloc(engine, bytes, options, &reference, &access);
    return {
        .status = status,
        .value = { .reference = Reference(reference), .access = Access(access) }
    };
}

inline Result<Context> standalone(uint64_t limit_bytes) noexcept {
    return Context::create(
        COR_FEATURE_DISCARDABLE_MEMORY,
        COR_CONTEXT_STANDALONE,
        nullptr,
        limit_bytes
    );
}

} // namespace corby::discardable
