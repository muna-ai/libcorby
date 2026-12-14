/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#include <cstddef>
#include <memory>

#include "api/extensions.hpp"
#include "api/support.hpp"

using namespace corby::client;

extern "C" {

cor_status_t cor_discardable_alloc(
    const cor_engine_t* engine,
    uint64_t bytes,
    const cor_discardable_alloc_options_t* options,
    cor_discardable_ref_t** reference,
    cor_discardable_access_t** access
) {
    if (reference)
        *reference = nullptr;
    if (access)
        *access = nullptr;
    return protect([&]() -> cor_status_t {
        if (!engine || !bytes || !reference || !access)
            return COR_INVALID_ARGUMENT;
        uint64_t alignment = alignof(std::max_align_t);
        cor_discardable_discard_fn on_discard = nullptr;
        void* discard_context = nullptr;
        if (options) {
            uint32_t size;
            if (const auto status = prefix(options, 8, size); status)
                return status;
            if (size >= offsetof(cor_discardable_alloc_options_t, alignment) + sizeof(options->alignment) &&
                options->alignment != 0)
                alignment = options->alignment;
            if (size >= offsetof(cor_discardable_alloc_options_t, on_discard) + sizeof(options->on_discard))
                on_discard = options->on_discard;
            if (size >= offsetof(cor_discardable_alloc_options_t, discard_context) + sizeof(options->discard_context))
                discard_context = options->discard_context;
        }
        if (alignment & (alignment - 1))
            return COR_INVALID_ARGUMENT;
        const cor_discardable_alloc_request_v1_t request{
            .size = sizeof(request),
            .abi_version = COR_ABI_VERSION,
            .bytes = bytes,
            .alignment = alignment,
            .on_discard = on_discard,
            .discard_context = discard_context
        };
        auto c = engine->client;
        if (!c->api || !COR_HAS(c, engine_discardable_memory_usage, COR_FEATURE_DISCARDABLE_MEMORY))
            return COR_UNSUPPORTED;
        if (on_discard && !(c->features & COR_FEATURE_DISCARDABLE_CALLBACKS))
            return COR_UNSUPPORTED;
        auto ref = std::make_unique<cor_discardable_ref>();
        auto token = std::make_unique<cor_discardable_access>();
        ref->client = token->client = c;
        cor_discardable_ref_t* raw_ref = nullptr;
        cor_discardable_access_t* raw_access = nullptr;
        const auto status = c->api->discardable_alloc(
            native<cor_engine_t>(engine->id), &request, &raw_ref, &raw_access
        );
        if (status)
            return status;
        ref->id = reinterpret_cast<uintptr_t>(raw_ref);
        token->id = reinterpret_cast<uintptr_t>(raw_access);
        token->data = c->api->discardable_data(raw_access);
        *reference = ref.release();
        *access = token.release();
        return COR_OK;
    });
}

cor_status_t cor_discardable_lock(
    const cor_discardable_ref_t* reference,
    cor_discardable_access_t** access
) {
    if (access)
        *access = nullptr;
    return protect([&]() -> cor_status_t {
        if (!reference || !access)
            return COR_INVALID_ARGUMENT;
        auto c = reference->client;
        auto token = std::make_unique<cor_discardable_access>();
        token->client = c;
        cor_discardable_access_t* raw = nullptr;
        const auto status =
            c->api->discardable_lock(native<cor_discardable_ref_t>(reference->id), &raw);
        if (status)
            return status;
        token->id = reinterpret_cast<uintptr_t>(raw);
        token->data = c->api->discardable_data(raw);
        *access = token.release();
        return COR_OK;
    });
}

void* cor_discardable_data(const cor_discardable_access_t* access) {
    return access ? access->data : nullptr;
}

cor_status_t cor_discardable_unlock(cor_discardable_access_t* access) {
    return protect([&]() -> cor_status_t {
        if (!access)
            return COR_OK;
        const auto status =
            access->client->api->discardable_unlock(native<cor_discardable_access_t>(access->id));
        if (!status)
            delete access;
        return status;
    });
}

cor_status_t cor_discardable_free(cor_discardable_ref_t* reference) {
    return protect([&]() -> cor_status_t {
        if (!reference)
            return COR_OK;
        const auto status =
            reference->client->api->discardable_free(native<cor_discardable_ref_t>(reference->id));
        if (!status)
            delete reference;
        return status;
    });
}

cor_status_t cor_context_discardable_memory_stats(
    const cor_context_t* context,
    cor_discardable_memory_stats_t* result
) {
    return protect([&]() -> cor_status_t {
        if (!context)
            return COR_INVALID_ARGUMENT;
        uint32_t size;
        if (const auto status = prefix(result, 8, size); status)
            return status;
        auto c = context->client;
        if (!c->api || !COR_HAS(c, engine_discardable_memory_usage, COR_FEATURE_DISCARDABLE_MEMORY))
            return COR_UNSUPPORTED;
        return c->api->context_discardable_memory_stats(c->native, result);
    });
}

cor_status_t cor_engine_discardable_memory_usage(
    const cor_engine_t* engine,
    uint64_t* resident_bytes,
    uint64_t* protected_bytes
) {
    return protect([&]() -> cor_status_t {
        if (!engine || !resident_bytes || !protected_bytes || resident_bytes == protected_bytes)
            return COR_INVALID_ARGUMENT;
        auto c = engine->client;
        if (!c->api || !COR_HAS(c, engine_discardable_memory_usage, COR_FEATURE_DISCARDABLE_MEMORY))
            return COR_UNSUPPORTED;
        return c->api->engine_discardable_memory_usage(
            native<cor_engine_t>(engine->id), resident_bytes, protected_bytes
        );
    });
}

} // extern "C"
