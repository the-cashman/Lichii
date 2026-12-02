// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory_resource>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/vk_staging_buffer_entries.h"

namespace {

struct Lifetime {
    bool& destroyed;

    ~Lifetime() {
        destroyed = true;
    }
};

struct Entry {
    std::unique_ptr<Lifetime> buffer;
    u64 tick{};
    bool retired{};
};

} // namespace

TEST_CASE("Staging retirement keeps ownership if the reusable entries cannot grow",
          "[video_core][staging_buffer]") {
    bool destroyed = false;
    bool checked_out_destroyed = false;
    using Allocator = std::pmr::polymorphic_allocator<Entry>;
    using Entries = Vulkan::StagingBufferEntries<Entry, Allocator>;
    Entries cache{.entries = std::pmr::vector<Entry>{std::pmr::null_memory_resource()}};
    cache.deferred.emplace(1, Entry{.buffer = std::make_unique<Lifetime>(destroyed)});
    cache.deferred.emplace(2, Entry{.buffer = std::make_unique<Lifetime>(checked_out_destroyed)});

    CHECK(cache.RetireDeferred(1, 5));
    CHECK_FALSE(destroyed);
    CHECK(cache.deferred.contains(1));
    CHECK(cache.entries.empty());

    cache.ReapRetired([](u64 tick) { return tick < 5; });
    CHECK_FALSE(destroyed);
    cache.ReapRetired([](u64 tick) { return tick <= 5; });
    CHECK(destroyed);
    CHECK_FALSE(cache.deferred.contains(1));
    CHECK_FALSE(checked_out_destroyed);
    CHECK(cache.deferred.contains(2));
}

TEST_CASE("Staging retirement preserves the reusable entry and its tick",
          "[video_core][staging_buffer]") {
    Vulkan::StagingBufferEntries<Entry> cache;
    cache.deferred.emplace(1, Entry{});

    CHECK(cache.RetireDeferred(1, 5));
    CHECK(cache.deferred.empty());
    REQUIRE(cache.entries.size() == 1);
    CHECK(cache.entries.front().tick == 5);
}
