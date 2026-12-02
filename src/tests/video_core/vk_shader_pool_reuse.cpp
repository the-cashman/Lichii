// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <memory_resource>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/vk_shader_pool_reuse.h"

namespace {

struct Pools {
    bool& released;
    bool fail_release{};

    void ReleaseContents() {
        released = true;
        if (fail_release) {
            throw std::bad_alloc{};
        }
    }
};

} // namespace

TEST_CASE("Vulkan shader pool return is best effort", "[video_core][shader_pool_reuse]") {
    bool released = false;
    auto pools = std::make_shared<Pools>(released);
    const std::weak_ptr<Pools> returned{pools};
    std::mutex mutex;

    SECTION("The spare cache cannot grow") {
        std::pmr::vector<std::shared_ptr<Pools>> spares{std::pmr::null_memory_resource()};
        CHECK_NOTHROW(Vulkan::ReturnShaderPools(std::move(pools), mutex, spares));
        CHECK(released);
        CHECK(returned.expired());
        CHECK(spares.empty());
    }

    SECTION("Pool contents cannot be consolidated") {
        std::vector<std::shared_ptr<Pools>> spares;
        pools->fail_release = true;
        CHECK_NOTHROW(Vulkan::ReturnShaderPools(std::move(pools), mutex, spares));
        CHECK(released);
        CHECK(returned.expired());
        CHECK(spares.empty());
    }

    SECTION("A successful return keeps the released pool for reuse") {
        std::vector<std::shared_ptr<Pools>> spares;
        Vulkan::ReturnShaderPools(std::move(pools), mutex, spares);
        CHECK(released);
        REQUIRE(spares.size() == 1);
        CHECK(spares.back() == returned.lock());
    }
}
