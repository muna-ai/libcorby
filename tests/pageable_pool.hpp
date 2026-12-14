/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

#pragma once

#include <stdexcept>

#include "../memory/discardable.h"

// Historical registration/staging benchmarks need explicitly pageable controls.
// Production pools always use automatic discovery; this seam is private to tests.
namespace {

class PageablePool {
public:
    explicit PageablePool(uint64_t limit) {
        cor_memory_backend_t backend{};
        check(cor_memory_native_backend(&backend));
        check(cor_memory_pool_create(limit, &backend, &pool_));
    }

    void allocate(const cor_discardable_alloc_request_v1_t& geometry) {
        check(cor_memory_owner_create(pool_, &owner_));
        check(cor_memory_alloc(owner_, &geometry, &reference_, &access_));
    }

    void* data() const {
        return cor_memory_data(access_);
    }

    ~PageablePool() noexcept {
        (void)cor_memory_free(reference_);
        (void)cor_memory_unlock(access_);
        (void)cor_memory_owner_destroy(owner_);
        (void)cor_memory_pool_destroy(pool_);
    }

    PageablePool(const PageablePool&) = delete;
    PageablePool& operator=(const PageablePool&) = delete;

private:
    static void check(cor_status_t status) {
        if (status != COR_OK)
            throw std::runtime_error("pageable benchmark pool failed");
    }

    cor_memory_pool_t* pool_ = nullptr;
    cor_memory_owner_t* owner_ = nullptr;
    cor_memory_ref_t* reference_ = nullptr;
    cor_memory_access_t* access_ = nullptr;
};

} // namespace
