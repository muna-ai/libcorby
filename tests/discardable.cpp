/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#include <atomic>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <type_traits>
#include <vector>
#include <unistd.h>

#include "corby/discardable_memory.hpp"
#ifdef CORBY_TEST_RUNTIME
#include "corby/runtime.h"
#endif

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr);                                \
            return __LINE__;                                                                       \
        }                                                                                          \
    } while (0)

static_assert(!std::is_copy_constructible_v<corby::discardable::Access>);
static_assert(std::is_move_constructible_v<corby::discardable::Access>);
static_assert(!std::is_invocable_v<decltype(&cor_discardable_data), const cor_discardable_ref_t*>);

int allocation_options(cor_engine_t* engine) {
    cor_discardable_alloc_options_t defaults{
        .size = sizeof(defaults), .abi_version = COR_ABI_VERSION
    };
    struct Prefix { uint32_t size; uint32_t abi_version; };
    const Prefix prefix{ .size = sizeof(prefix), .abi_version = COR_ABI_VERSION };
    struct OldOptions { uint32_t size; uint32_t abi_version; uint64_t alignment; };
    const OldOptions old{ .size = sizeof(old), .abi_version = COR_ABI_VERSION };
    const cor_discardable_alloc_options_t* cases[]{
        nullptr, &defaults, reinterpret_cast<const cor_discardable_alloc_options_t*>(&old), reinterpret_cast<const cor_discardable_alloc_options_t*>(&prefix)
    };
    for (const auto* options : cases) {
        cor_discardable_ref_t* reference = nullptr;
        cor_discardable_access_t* access = nullptr;
        CHECK(cor_discardable_alloc(engine, 32, options, &reference, &access) == COR_OK);
        CHECK(reinterpret_cast<uintptr_t>(cor_discardable_data(access)) % alignof(std::max_align_t) == 0);
        std::memset(cor_discardable_data(access), 0x7a, 32);
        CHECK(cor_discardable_unlock(access) == COR_OK);
        CHECK(cor_discardable_free(reference) == COR_OK);
    }
    {
        auto allocation = corby::discardable::allocate(engine, 32);
        CHECK(allocation);
        CHECK(reinterpret_cast<uintptr_t>(allocation.value.access.data()) % alignof(std::max_align_t) == 0);
    }
    cor_discardable_ref_t* reference = reinterpret_cast<cor_discardable_ref_t*>(1);
    cor_discardable_access_t* access = reinterpret_cast<cor_discardable_access_t*>(1);
    CHECK(cor_discardable_alloc(engine, 0, nullptr, &reference, &access) == COR_INVALID_ARGUMENT);
    CHECK(!reference && !access);
    defaults.alignment = 3;
    CHECK(cor_discardable_alloc(engine, 32, &defaults, &reference, &access) == COR_INVALID_ARGUMENT);
    CHECK(!reference && !access);
    defaults.alignment = 0;
    defaults.abi_version = COR_ABI_VERSION + 1;
    CHECK(cor_discardable_alloc(engine, 32, &defaults, &reference, &access) == COR_UNSUPPORTED);
    defaults.abi_version = COR_ABI_VERSION;
    defaults.size = 4;
    CHECK(cor_discardable_alloc(engine, 32, &defaults, &reference, &access) == COR_INVALID_ARGUMENT);
    CHECK(!reference && !access);
    return 0;
}

struct DiscardNotification {
    cor_context_t* context = nullptr;
    cor_discardable_ref_t* reference = nullptr;
    std::atomic<bool> entered = false;
    std::atomic<bool> proceed = false;
    std::atomic<uint32_t> calls = 0;
    cor_status_t stats_status = COR_INTERNAL;
    cor_status_t lock_status = COR_INTERNAL;
    cor_status_t free_status = COR_INTERNAL;
};

void discarded(void* opaque) noexcept {
    auto& notification = *static_cast<DiscardNotification*>(opaque);
    cor_discardable_memory_stats_t stats{ .size = sizeof(stats), .abi_version = COR_ABI_VERSION };
    // These calls take the allocator mutex: notification must run outside it.
    notification.stats_status = cor_context_discardable_memory_stats(notification.context, &stats);
    cor_discardable_access_t* access = nullptr;
    notification.lock_status = cor_discardable_lock(notification.reference, &access);
    notification.free_status = cor_discardable_free(notification.reference);
    ++notification.calls;
    notification.entered = true;
    while (!notification.proceed.load())
        std::this_thread::yield();
}

int discard_callbacks(
    cor_context_t* context,
    cor_engine_t* a,
    cor_engine_t* b
) {
    cor_discardable_memory_stats_t stats{ .size = sizeof(stats), .abi_version = COR_ABI_VERSION };
    CHECK(cor_context_discardable_memory_stats(context, &stats) == COR_OK);
    const uint64_t bytes = stats.free_bytes / 2 - 256;
    DiscardNotification notification{ .context = context };
    const cor_discardable_alloc_options_t options{
        .size = sizeof(options), .abi_version = COR_ABI_VERSION,
        .on_discard = discarded, .discard_context = &notification
    };
    cor_discardable_access_t* source = nullptr;
    cor_discardable_ref_t *first = nullptr, *second = nullptr;
    cor_discardable_access_t *first_access = nullptr, *second_access = nullptr;
    CHECK(cor_discardable_alloc(a, bytes, &options, &notification.reference, &source) == COR_OK);
    CHECK(cor_discardable_alloc(b, bytes, nullptr, &first, &first_access) == COR_OK);
    CHECK(cor_discardable_alloc(b, bytes, nullptr, &second, &second_access) == COR_BUSY);
    CHECK(notification.calls == 0);
    CHECK(cor_discardable_unlock(source) == COR_OK);
    std::atomic<cor_status_t> pressure_status = COR_PENDING;
    std::jthread pressure([&] {
        try {
            pressure_status = cor_discardable_alloc(b, bytes, nullptr, &second, &second_access);
        } catch (...) {
            pressure_status = COR_INTERNAL;
        }
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!notification.entered && pressure_status == COR_PENDING && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    const bool entered = notification.entered;
    const auto free_while_running = entered ? cor_discardable_free(notification.reference) : COR_INTERNAL;
    notification.proceed = true;
    pressure.join();
    CHECK(entered && pressure_status == COR_OK);
    CHECK(free_while_running == COR_BUSY && notification.free_status == COR_BUSY);
    CHECK(notification.calls == 1 && notification.stats_status == COR_OK);
    CHECK(notification.lock_status == COR_NOT_FOUND);
    CHECK(cor_discardable_lock(notification.reference, &source) == COR_NOT_FOUND);
    CHECK(cor_discardable_free(notification.reference) == COR_OK);
    CHECK(notification.calls == 1);
    CHECK(cor_discardable_free(first) == COR_OK && cor_discardable_unlock(first_access) == COR_OK);
    CHECK(cor_discardable_free(second) == COR_OK && cor_discardable_unlock(second_access) == COR_OK);

    // Explicit free never notifies, including final unlock after the reference is gone.
    notification.calls = 0;
    for (bool unlock_first : { false, true }) {
        CHECK(cor_discardable_alloc(a, 64, &options, &notification.reference, &source) == COR_OK);
        if (unlock_first)
            CHECK(cor_discardable_unlock(source) == COR_OK);
        CHECK(cor_discardable_free(notification.reference) == COR_OK);
        if (!unlock_first)
            CHECK(cor_discardable_unlock(source) == COR_OK);
        CHECK(notification.calls == 0);
    }

    // A failed pressure allocation must still deliver notifications for its victims.
    notification.calls = 0;
    CHECK(cor_discardable_alloc(a, bytes, &options, &notification.reference, &source) == COR_OK);
    CHECK(cor_discardable_unlock(source) == COR_OK);
    CHECK(cor_discardable_alloc(b, bytes, nullptr, &first, &first_access) == COR_OK);
    CHECK(cor_discardable_alloc(b, 2 * bytes, nullptr, &second, &second_access) == COR_BUSY);
    CHECK(!second && !second_access && notification.calls == 1);
    CHECK(notification.lock_status == COR_NOT_FOUND && notification.free_status == COR_BUSY);
    CHECK(cor_discardable_free(notification.reference) == COR_OK);
    CHECK(cor_discardable_free(first) == COR_OK && cor_discardable_unlock(first_access) == COR_OK);
    return 0;
}

int exercise(cor_context_t* context) {
    const int32_t device = 0;
    const cor_engine_options_t options{
        .size = sizeof(options),
        .abi_version = COR_ABI_VERSION,
        .label = "discardable-test",
        .device_ids = &device,
        .device_count = 1,
        .weight = 1,
        .tenancy = COR_TENANCY_SHARED,
        .capabilities = COR_CAP_COOPERATIVE_YIELD
    };
    cor_engine_t *a = nullptr, *b = nullptr;
    CHECK(cor_engine_register(context, &options, &a) == COR_OK);
    CHECK(cor_engine_register(context, &options, &b) == COR_OK);
    CHECK(allocation_options(a) == 0);
    CHECK(discard_callbacks(context, a, b) == 0);
    cor_discardable_memory_stats_t initial{ .size = sizeof(initial), .abi_version = COR_ABI_VERSION };
    CHECK(cor_context_discardable_memory_stats(context, &initial) == COR_OK);
    const uint64_t bytes = initial.free_bytes / 2 - 256;
    const cor_discardable_alloc_options_t geometry{
        .size = sizeof(geometry), .abi_version = COR_ABI_VERSION,
        .alignment = 128
    };
    cor_discardable_ref_t *ra = nullptr, *rb = nullptr, *rc = nullptr;
    cor_discardable_access_t *ta = nullptr, *tb = nullptr, *tc = nullptr;
    CHECK(cor_discardable_alloc(a, bytes, &geometry, &ra, &ta) == COR_OK);
    CHECK(reinterpret_cast<uintptr_t>(cor_discardable_data(ta)) % 128 == 0);
    std::memset(cor_discardable_data(ta), 0x5a, 127);
    CHECK(cor_engine_unregister(a) == COR_BUSY);
    CHECK(cor_discardable_alloc(b, bytes, &geometry, &rb, &tb) == COR_OK);
    CHECK(cor_discardable_alloc(b, bytes, &geometry, &rc, &tc) == COR_BUSY && !rc && !tc);
    CHECK(cor_discardable_unlock(tb) == COR_OK);
    CHECK(cor_discardable_alloc(b, bytes, &geometry, &rc, &tc) == COR_OK);
    CHECK(cor_discardable_lock(rb, &tb) == COR_NOT_FOUND && !tb);
    CHECK(cor_discardable_free(rb) == COR_OK && cor_discardable_free(rc) == COR_OK);
    CHECK(cor_discardable_unlock(tc) == COR_OK);

    std::atomic<bool> failed = false;
    for (int32_t iteration = 0; iteration < 64; ++iteration) {
        CHECK(cor_discardable_alloc(b, bytes, &geometry, &rb, &tb) == COR_OK);
        std::memset(cor_discardable_data(tb), 0x27, 127);
        CHECK(cor_discardable_unlock(tb) == COR_OK);
        std::barrier start(3);
        std::atomic<bool> attempted = false;
        cor_status_t read_status = COR_INTERNAL;
        cor_status_t write_status = COR_INTERNAL;
        std::jthread reader([&] {
            try {
                start.arrive_and_wait();
                cor_discardable_access_t* token = nullptr;
                read_status = cor_discardable_lock(rb, &token);
                if (read_status == COR_OK) {
                    while (!attempted.load())
                        std::this_thread::yield();
                    if (static_cast<uint8_t*>(cor_discardable_data(token))[126] != 0x27)
                        failed = true;
                    if (cor_discardable_unlock(token) != COR_OK)
                        failed = true;
                }
            } catch (...) {
                failed = true;
            }
        });
        std::jthread writer([&] {
            try {
                start.arrive_and_wait();
                write_status = cor_discardable_alloc(b, bytes, &geometry, &rc, &tc);
                if (write_status == COR_OK)
                    std::memset(cor_discardable_data(tc), 0x49, 127);
            } catch (...) {
                failed = true;
            }
            attempted = true;
        });
        start.arrive_and_wait();
        reader.join();
        writer.join();
        CHECK(!failed);
        CHECK(
            (read_status == COR_OK && write_status == COR_BUSY) ||
            (read_status == COR_NOT_FOUND && write_status == COR_OK)
        );
        if (tc)
            CHECK(cor_discardable_unlock(tc) == COR_OK);
        if (rc)
            CHECK(cor_discardable_free(rc) == COR_OK);
        CHECK(cor_discardable_free(rb) == COR_OK);
    }
    std::vector<std::jthread> readers;
    for (int32_t i = 0; i < 4; ++i) {
        readers.emplace_back([&] {
            try {
                for (int32_t j = 0; j < 1000; ++j) {
                    cor_discardable_access_t* access = nullptr;
                    if (cor_discardable_lock(ra, &access) != COR_OK) {
                        failed = true;
                        return;
                    }
                    if (static_cast<uint8_t*>(cor_discardable_data(access))[126] != 0x5a)
                        failed = true;
                    if (cor_discardable_unlock(access) != COR_OK)
                        failed = true;
                }
            } catch (...) {
                failed = true;
            }
        });
    }
    std::jthread pressure([&] {
        try {
            for (int32_t j = 0; j < 1000; ++j) {
                cor_discardable_ref_t* ref = nullptr;
                cor_discardable_access_t* access = nullptr;
                if (cor_discardable_alloc(b, bytes, &geometry, &ref, &access) != COR_OK) {
                    failed = true;
                    return;
                }
                if (cor_discardable_unlock(access) != COR_OK || cor_discardable_free(ref) != COR_OK)
                    failed = true;
            }
        } catch (...) {
            failed = true;
        }
    });
    readers.clear();
    pressure.join();
    CHECK(!failed);
    CHECK(cor_discardable_free(ra) == COR_OK);
    CHECK(static_cast<uint8_t*>(cor_discardable_data(ta))[126] == 0x5a);
    CHECK(cor_engine_unregister(a) == COR_BUSY);
    CHECK(cor_discardable_unlock(ta) == COR_OK);
    CHECK(cor_engine_unregister(a) == COR_OK);

    /* Exercise the move-only wrapper and independent accesses after owner free. */
    auto allocation = corby::discardable::allocate(b, bytes, &geometry);
    CHECK(allocation);
    auto another = allocation.value.reference.lock();
    CHECK(another && another.value.data() == allocation.value.access.data());
    corby::discardable::Access moved(std::move(another.value));
    CHECK(allocation.value.reference.close() == COR_OK);
    CHECK(allocation.value.access.close() == COR_OK);
    CHECK(cor_engine_unregister(b) == COR_BUSY);
    CHECK(moved.close() == COR_OK);

    cor_discardable_memory_stats_t stats{.size = sizeof(stats), .abi_version = COR_ABI_VERSION};
    CHECK(cor_context_discardable_memory_stats(context, &stats) == COR_OK);
    CHECK(
        !stats.resident_bytes && !stats.protected_bytes && stats.free_bytes + stats.overhead_bytes == stats.committed_bytes
    );
    CHECK(stats.committed_bytes <= stats.limit_bytes);
    CHECK(cor_engine_retire(b) == COR_OK);
    CHECK(cor_discardable_alloc(b, bytes, &geometry, &rb, &tb) == COR_RETIRED && !rb && !tb);
    CHECK(cor_engine_unregister(b) == COR_OK);
    return 0;
}

int released_context(cor_context_t* context) {
    const int32_t device = 0;
    const cor_engine_options_t registration{
        .size = sizeof(registration),
        .abi_version = COR_ABI_VERSION,
        .label = "context-lifetime",
        .device_ids = &device,
        .device_count = 1,
        .weight = 1
    };
    cor_engine_t* engine = nullptr;
    CHECK(cor_engine_register(context, &registration, &engine) == COR_OK);
    const uint64_t bytes = 128;
    const cor_discardable_alloc_options_t geometry{
        .size = sizeof(geometry), .abi_version = COR_ABI_VERSION, .alignment = 1
    };
    cor_discardable_ref_t* reference = nullptr;
    cor_discardable_access_t* access = nullptr;
    CHECK(cor_discardable_alloc(engine, bytes, &geometry, &reference, &access) == COR_OK);
    std::memset(cor_discardable_data(access), 0x3b, 128);
    CHECK(cor_context_destroy(context) == COR_OK);
    CHECK(cor_discardable_free(reference) == COR_OK);
    CHECK(static_cast<uint8_t*>(cor_discardable_data(access))[127] == 0x3b);
    CHECK(cor_engine_unregister(engine) == COR_BUSY);
    CHECK(cor_discardable_unlock(access) == COR_OK);
    CHECK(cor_engine_unregister(engine) == COR_OK);
    return 0;
}

int main() {
    const uint64_t limit = 2 * static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
#ifdef CORBY_TEST_RUNTIME
    unsetenv("CORBY_ENDPOINT");
    cor_runtime_t* runtime = nullptr;
    const cor_runtime_options_t runtime_options{
        .size = sizeof(runtime_options),
        .abi_version = COR_ABI_VERSION,
        .scope = COR_SCOPE_PROCESS,
        .host_memory_limit_bytes = limit
    };
    CHECK(cor_runtime_start(&runtime_options, &runtime) == COR_OK);
    cor_context_t* context = nullptr;
    const cor_context_options_t requirements{
        .size = sizeof(requirements),
        .abi_version = COR_ABI_VERSION,
        .required_features = COR_FEATURE_DISCARDABLE_MEMORY,
        .mode = COR_CONTEXT_PROCESS
    };
    CHECK(cor_context_create(&requirements, &context) == COR_OK);
    CHECK(exercise(context) == 0);
    const int32_t device = 0;
    const cor_engine_options_t owner{
        .size = sizeof(owner), .abi_version = COR_ABI_VERSION,
        .label = "shutdown", .device_ids = &device, .device_count = 1, .weight = 1
    };
    cor_engine_t* engine = nullptr;
    CHECK(cor_engine_register(context, &owner, &engine) == COR_OK);
    const uint64_t bytes = 128;
    const cor_discardable_alloc_options_t geometry{
        .size = sizeof(geometry), .abi_version = COR_ABI_VERSION, .alignment = 1
    };
    cor_discardable_ref_t* reference = nullptr;
    cor_discardable_access_t* access = nullptr;
    CHECK(cor_discardable_alloc(engine, bytes, &geometry, &reference, &access) == COR_OK);
    CHECK(cor_runtime_shutdown(runtime) == COR_BUSY);
    cor_discardable_ref_t* refused = nullptr;
    cor_discardable_access_t* other = nullptr;
    CHECK(cor_discardable_alloc(engine, bytes, &geometry, &refused, &other) == COR_RETIRED && !refused && !other);
    CHECK(cor_discardable_lock(reference, &other) == COR_OK);
    CHECK(cor_discardable_unlock(other) == COR_OK);
    CHECK(cor_discardable_free(reference) == COR_OK && cor_discardable_unlock(access) == COR_OK);
    CHECK(cor_engine_unregister(engine) == COR_OK);
    CHECK(cor_context_destroy(context) == COR_OK);
    CHECK(cor_runtime_destroy(runtime) == COR_OK);
    CHECK(cor_runtime_start(&runtime_options, &runtime) == COR_OK);
    CHECK(cor_context_create(&requirements, &context) == COR_OK);
    CHECK(released_context(context) == 0);
    CHECK(cor_runtime_destroy(runtime) == COR_OK);
    CHECK(cor_runtime_start(nullptr, &runtime) == COR_OK);
    CHECK(cor_context_create(&requirements, &context) == COR_UNSUPPORTED && !context);
    CHECK(cor_runtime_destroy(runtime) == COR_OK);
#else
    /* Standalone must not consult process or environment discovery. */
    setenv("CORBY_ENDPOINT", "/invalid/explicit/endpoint", 1);
    auto result = corby::discardable::standalone(limit);
    CHECK(result);
    CHECK(exercise(result.value.get()) == 0);
    CHECK(result.value.close() == COR_OK);
    const cor_context_options_t local_options{
        .size = sizeof(local_options),
        .abi_version = COR_ABI_VERSION,
        .required_features = COR_FEATURE_DISCARDABLE_MEMORY,
        .mode = COR_CONTEXT_STANDALONE,
        .host_memory_limit_bytes = limit
    };
    cor_context_t* retained = nullptr;
    CHECK(cor_context_create(&local_options, &retained) == COR_OK);
    CHECK(released_context(retained) == 0);
    cor_context_options_t invalid{
        .size = sizeof(invalid),
        .abi_version = COR_ABI_VERSION,
        .required_features = COR_FEATURE_GROUPS,
        .mode = COR_CONTEXT_STANDALONE,
        .host_memory_limit_bytes = limit
    };
    cor_context_t* context = nullptr;
    CHECK(cor_context_create(&invalid, &context) == COR_UNSUPPORTED && !context);
    unsetenv("CORBY_ENDPOINT");
#endif
    CHECK(cor_discardable_free(nullptr) == COR_OK && cor_discardable_unlock(nullptr) == COR_OK);
    std::puts(
        "discardable public API: protected eviction, concurrent readers, teardown and RAII passed"
    );
    return 0;
}
