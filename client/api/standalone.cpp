/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "api/handles.hpp"
#include "api/support.hpp"
#include "memory/discardable.h"

using namespace corby::client;

namespace {

struct LocalContext {
    cor_memory_pool_t* pool = nullptr;
};
struct LocalEngine {
    cor_memory_owner_t* owner = nullptr;
    std::string label;
    uint32_t weight = 1;
    uint64_t capabilities = 0;
};

template <typename T, typename U> T* cast(U* value) {
    return reinterpret_cast<T*>(value);
}

const cor_dispatch_v1_t LOCAL_DISPATCH{
    .size = sizeof(cor_dispatch_v1_t),
    .abi_version = COR_ABI_VERSION,
    .features = COR_FEATURE_DISCARDABLE_MEMORY,
    .context_create = [](
        const cor_context_options_t*,
        cor_context_t** result
    ) -> cor_status_t {
        if (result)
            *result = nullptr;
        return COR_UNSUPPORTED;
    },
    .context_destroy = [](cor_context_t* context) -> cor_status_t {
        auto* local = cast<LocalContext>(context);
        const auto status = cor_memory_pool_destroy(local->pool);
        if (!status)
            delete local;
        return status;
    },
    .context_engine_ids = [](
        const cor_context_t*,
        uint64_t*,
        uint32_t,
        uint32_t*
    ) -> cor_status_t {
        return COR_UNSUPPORTED;
    },
    .context_engine_stats = [](
        const cor_context_t*,
        uint64_t,
        cor_engine_stats_t*
    ) -> cor_status_t {
        return COR_UNSUPPORTED;
    },
    .context_engine_devices = [](
        const cor_context_t*,
        uint64_t,
        int32_t*,
        uint32_t,
        uint32_t*
    ) -> cor_status_t {
        return COR_UNSUPPORTED;
    },
    .context_engine_set_weight = [](
        const cor_context_t*,
        uint64_t,
        uint32_t
    ) -> cor_status_t {
        return COR_UNSUPPORTED;
    },
    .context_engine_label = [](
        const cor_context_t*,
        uint64_t,
        char*,
        uint32_t,
        uint32_t*
    ) -> cor_status_t {
        return COR_UNSUPPORTED;
    },
    .engine_register = [](
        const cor_context_t* context,
        const cor_engine_options_t* options,
        cor_engine_t** result
    ) -> cor_status_t {
        *result = nullptr;
        if (!options->weight || options->tenancy != COR_TENANCY_SHARED || !*options->label)
            return COR_INVALID_ARGUMENT;
        std::vector<int32_t> devices(
            options->device_ids, options->device_ids + options->device_count
        );
        std::sort(devices.begin(), devices.end());
        if (devices.front() < 0 ||
            std::adjacent_find(devices.begin(), devices.end()) != devices.end())
            return COR_INVALID_ARGUMENT;
        auto engine = std::make_unique<LocalEngine>();
        engine->label = options->label;
        if (engine->label.size() > 4096)
            return COR_INVALID_ARGUMENT;
        engine->weight = options->weight;
        engine->capabilities = options->capabilities;
        const auto status =
            cor_memory_owner_create(cast<const LocalContext>(context)->pool, &engine->owner);
        if (status)
            return status;
        *result = cast<cor_engine_t>(engine.release());
        return COR_OK;
    },
    .engine_retire = [](const cor_engine_t* engine) -> cor_status_t {
        return cor_memory_owner_retire(cast<const LocalEngine>(engine)->owner);
    },
    .engine_unregister = [](cor_engine_t* engine) -> cor_status_t {
        auto* local = cast<LocalEngine>(engine);
        const auto status = cor_memory_owner_destroy(local->owner);
        if (!status)
            delete local;
        return status;
    },
    .engine_set_weight = [](
        const cor_engine_t*,
        uint32_t
    ) -> cor_status_t {
        return COR_UNSUPPORTED;
    },
    .engine_stats = [](
        const cor_engine_t* engine,
        cor_engine_stats_t* result
    ) -> cor_status_t {
        const auto* local = cast<const LocalEngine>(engine);
        uint32_t size;
        if (const auto status = prefix(result, 8, size); status)
            return status;
        const cor_engine_stats_t stats{
            .size = sizeof(stats),
            .abi_version = COR_ABI_VERSION,
            .weight = local->weight,
            .tenancy = COR_TENANCY_SHARED,
            .capabilities = local->capabilities
        };
        std::memcpy(result, &stats, std::min<size_t>(size, sizeof(stats)));
        return COR_OK;
    },
    .engine_label = [](
        const cor_engine_t* engine,
        char* result,
        uint32_t capacity,
        uint32_t* needed
    ) -> cor_status_t {
        const auto& label = cast<const LocalEngine>(engine)->label;
        if (!needed)
            return COR_INVALID_ARGUMENT;
        *needed = static_cast<uint32_t>(label.size()) + 1;
        if (!result)
            return capacity ? COR_INVALID_ARGUMENT : COR_OK;
        if (capacity < *needed)
            return COR_INVALID_ARGUMENT;
        std::memcpy(result, label.c_str(), *needed);
        return COR_OK;
    },
    .work_begin = [](
        const cor_engine_t*,
        cor_work_t** result
    ) -> cor_status_t {
        if (result)
            *result = nullptr;
        return COR_UNSUPPORTED;
    },
    .work_cancel = [](const cor_work_t*) -> cor_status_t { return COR_UNSUPPORTED; },
    .work_end = [](cor_work_t*) -> cor_status_t { return COR_UNSUPPORTED; },
    .lease_acquire = [](
        const cor_work_t*,
        uint64_t,
        cor_lease_t** result
    ) -> cor_status_t {
        if (result)
            *result = nullptr;
        return COR_UNSUPPORTED;
    },
    .lease_should_yield = [](
        const cor_lease_t*,
        uint64_t,
        uint32_t*
    ) -> cor_status_t {
        return COR_UNSUPPORTED;
    },
    .lease_release = [](cor_lease_t*) -> cor_status_t { return COR_UNSUPPORTED; },
    .discardable_alloc = [](
        const cor_engine_t* engine,
        const cor_discardable_alloc_options_t* options,
        cor_discardable_ref_t** reference,
        cor_discardable_access_t** access
    ) -> cor_status_t {
        cor_memory_ref_t* ref = nullptr;
        cor_memory_access_t* token = nullptr;
        const auto status =
            cor_memory_alloc(cast<const LocalEngine>(engine)->owner, options, &ref, &token);
        *reference = cast<cor_discardable_ref_t>(ref);
        *access = cast<cor_discardable_access_t>(token);
        return status;
    },
    .discardable_free = [](cor_discardable_ref_t* reference) -> cor_status_t {
        return cor_memory_free(cast<cor_memory_ref_t>(reference));
    },
    .discardable_lock = [](
        const cor_discardable_ref_t* reference,
        cor_discardable_access_t** access
    ) -> cor_status_t {
        cor_memory_access_t* token = nullptr;
        const auto status = cor_memory_lock(cast<const cor_memory_ref_t>(reference), &token);
        *access = cast<cor_discardable_access_t>(token);
        return status;
    },
    .discardable_data = [](const cor_discardable_access_t* access) -> void* {
        return cor_memory_data(cast<const cor_memory_access_t>(access));
    },
    .discardable_unlock = [](cor_discardable_access_t* access) -> cor_status_t {
        return cor_memory_unlock(cast<cor_memory_access_t>(access));
    },
    .context_discardable_memory_stats = [](
        const cor_context_t* context,
        cor_discardable_memory_stats_t* result
    ) -> cor_status_t {
        return cor_memory_stats(cast<const LocalContext>(context)->pool, result);
    },
    .engine_discardable_memory_usage = [](
        const cor_engine_t* engine,
        uint64_t* resident,
        uint64_t* protected_bytes
    ) -> cor_status_t {
        return cor_memory_usage(cast<const LocalEngine>(engine)->owner, resident, protected_bytes);
    }
};

} // namespace

extern "C" cor_status_t cor_context_create_standalone(
    const cor_standalone_options_t* options,
    cor_context_t** result
) {
    return protect([&]() -> cor_status_t {
        if (!result)
            return COR_INVALID_ARGUMENT;
        *result = nullptr;
        uint32_t size;
        if (const auto status = prefix(options, sizeof(*options), size); status)
            return status;
        if (options->required_features & ~COR_FEATURE_DISCARDABLE_MEMORY)
            return COR_UNSUPPORTED;
        auto context = std::make_unique<cor_context>();
        auto local = std::make_unique<LocalContext>();
        auto connection = std::make_shared<Connection>();
        const auto status =
            cor_memory_pool_create(options->host_memory_limit_bytes, nullptr, &local->pool);
        if (status)
            return status;
        connection->api = &LOCAL_DISPATCH;
        connection->features = COR_FEATURE_DISCARDABLE_MEMORY;
        connection->native = cast<cor_context_t>(local.release());
        context->client = std::move(connection);
        *result = context.release();
        return COR_OK;
    });
}
