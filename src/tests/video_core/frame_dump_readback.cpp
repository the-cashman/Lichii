// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <memory_resource>
#include <new>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/vk_frame_dump_readback.h"

namespace {

struct Buffer {
    bool& freed;

    ~Buffer() {
        freed = true;
    }
};

struct Readback {
    std::unique_ptr<Buffer> buffer;
};

} // namespace

TEST_CASE("Frame dump does not queue a copy when it cannot keep the destination",
          "[frame_dump_readback]") {
    bool freed = false;
    bool recorded = false;
    bool added = false;
    std::pmr::vector<Readback> readbacks{std::pmr::null_memory_resource()};

    CHECK_NOTHROW(added = Vulkan::RecordFrameDumpReadback(
                      readbacks, Readback{std::make_unique<Buffer>(freed)},
                      [&] { recorded = true; }));

    CHECK_FALSE(added);
    CHECK_FALSE(recorded);
    CHECK(readbacks.empty());
    CHECK(freed);
}

TEST_CASE("Frame dump removes an unrecorded readback without disturbing queued copies",
          "[frame_dump_readback]") {
    bool first_freed = false;
    bool second_freed = false;
    std::vector<Readback> readbacks;
    Readback first{std::make_unique<Buffer>(first_freed)};
    const Buffer* const first_destination = first.buffer.get();
    REQUIRE(Vulkan::RecordFrameDumpReadback(readbacks, std::move(first), [] {}));
    CHECK(readbacks.front().buffer.get() == first_destination);
    CHECK_FALSE(first_freed);

    CHECK_THROWS_AS(Vulkan::RecordFrameDumpReadback(
                        readbacks, Readback{std::make_unique<Buffer>(second_freed)},
                        [] { throw std::bad_alloc{}; }),
                    std::bad_alloc);
    REQUIRE(readbacks.size() == 1);
    CHECK(readbacks.front().buffer.get() == first_destination);
    CHECK_FALSE(first_freed);
    CHECK(second_freed);
}
