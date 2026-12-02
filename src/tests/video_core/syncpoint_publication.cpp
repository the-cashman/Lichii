// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdlib>
#include <new>

#include <catch2/catch_test_macros.hpp>

#include "video_core/host1x/syncpoint_manager.h"

namespace {

thread_local bool fail_allocations{};
thread_local size_t failed_size{};

struct AllocationFailure {
    explicit AllocationFailure(size_t size = 0) {
        failed_size = size;
        fail_allocations = true;
    }

    ~AllocationFailure() {
        fail_allocations = false;
    }
};

} // namespace

void* operator new(size_t size) {
    if (!fail_allocations || (failed_size != 0 && size != failed_size)) {
        if (void* ptr = std::malloc(size == 0 ? 1 : size)) {
            return ptr;
        }
    }
    throw std::bad_alloc{};
}

void operator delete(void* ptr) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, size_t) noexcept {
    std::free(ptr);
}

TEST_CASE("A syncpoint publishes its first due batch without allocating a batch slot",
          "[syncpoint_publication]") {
    Tegra::Host1x::SyncpointManager manager;
    unsigned calls{};
    REQUIRE(manager.RegisterHostAction(0, 1, [&] { ++calls; }) != 0);
    const auto increment = [&] {
        const AllocationFailure fail{sizeof(void*)};
        manager.IncrementHost(0);
    };

    CHECK_NOTHROW(increment());
    CHECK(manager.GetHostSyncpointValue(0) == 1);
    CHECK(calls == 1);
    manager.IncrementHost(0);
    CHECK(calls == 1);
}

TEST_CASE("A syncpoint does not advance if it cannot prepare a due batch",
          "[syncpoint_publication]") {
    Tegra::Host1x::SyncpointManager manager;
    unsigned calls{};
    REQUIRE(manager.RegisterHostAction(0, 1, [&] { ++calls; }) != 0);
    bool refused = false;
    try {
        const AllocationFailure fail;
        manager.IncrementHost(0);
    } catch (const std::bad_alloc&) {
        refused = true;
    }

    if (refused) {
        CHECK(manager.GetHostSyncpointValue(0) == 0);
        CHECK(calls == 0);
        manager.IncrementHost(0);
    }
    CHECK(manager.GetHostSyncpointValue(0) == 1);
    CHECK(calls == 1);
}

TEST_CASE("An unwound syncpoint batch leaves the overlapping batch cancellable",
          "[syncpoint_publication]") {
    Tegra::Host1x::SyncpointManager manager;
    struct CallbackError {};
    unsigned outer_calls{};
    unsigned cancelled_calls{};
    const auto pending = manager.RegisterHostAction(0, 1, [&] { ++cancelled_calls; });
    const auto throws = manager.RegisterHostAction(1, 1, [] { throw CallbackError{}; });
    manager.RegisterHostAction(0, 1, [&] {
        try {
            manager.IncrementHost(1);
        } catch (const CallbackError&) {
            ++outer_calls;
        }
        manager.DeregisterHostAction(1, throws);
        manager.DeregisterHostAction(0, pending);
    });

    manager.IncrementHost(0);
    CHECK(outer_calls == 1);
    CHECK(cancelled_calls == 0);
}
