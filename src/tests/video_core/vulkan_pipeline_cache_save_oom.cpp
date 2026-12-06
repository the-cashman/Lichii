// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <iterator>
#include <memory_resource>
#include <ostream>
#include <streambuf>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "video_core/renderer_vulkan/vk_pipeline_cache_data.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache_report.h"

TEST_CASE("Pipeline cache save handles a failed host allocation", "[video_core][vk_cache_data]") {
    std::pmr::vector<char> bytes{std::pmr::null_memory_resource()};
    size_t size = 0;
    unsigned reads = 0;
    const auto read = [&](size_t* read_size, void* data) {
        REQUIRE(data == nullptr);
        ++reads;
        *read_size = 64;
        return VK_SUCCESS;
    };

    REQUIRE(Vulkan::TryReadVulkanPipelineCacheData(read, size, bytes) ==
            VK_ERROR_OUT_OF_HOST_MEMORY);
    REQUIRE(bytes.empty());
    REQUIRE(reads == 1);
}

TEST_CASE("Pipeline cache save queries the size then reads the bytes",
          "[video_core][vk_cache_data]") {
    std::vector<char> bytes;
    size_t size = 0;
    unsigned reads = 0;
    const auto read = [&](size_t* read_size, void* data) {
        if (++reads == 1) {
            REQUIRE(data == nullptr);
            *read_size = 64;
        } else {
            REQUIRE(*read_size == 64);
            REQUIRE(data != nullptr);
            static_cast<char*>(data)[0] = 'V';
        }
        return VK_SUCCESS;
    };

    REQUIRE(Vulkan::TryReadVulkanPipelineCacheData(read, size, bytes) == VK_SUCCESS);
    REQUIRE(reads == 2);
    REQUIRE(size == 64);
    REQUIRE(bytes.size() == 64);
    REQUIRE(bytes.front() == 'V');
}

TEST_CASE("Pipeline cache save stops at a failed size query", "[video_core][vk_cache_data]") {
    std::vector<char> bytes;
    size_t size = 99;
    unsigned reads = 0;
    const auto read = [&](size_t* read_size, void*) {
        ++reads;
        *read_size = 64;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    };
    REQUIRE(Vulkan::TryReadVulkanPipelineCacheData(read, size, bytes) ==
            VK_ERROR_OUT_OF_DEVICE_MEMORY);
    REQUIRE(reads == 1);
    REQUIRE(size == 0);
    REQUIRE_FALSE(Vulkan::UsableVulkanPipelineCacheData(VK_ERROR_OUT_OF_DEVICE_MEMORY, size));
}

TEST_CASE("Pipeline cache save keeps a smaller cache a build overtook",
          "[video_core][vk_cache_data]") {
    // A conforming driver: the size grew after the query, so the read fills what fits with a
    // smaller valid cache and returns VK_INCOMPLETE.
    std::vector<char> bytes;
    size_t size = 0;
    unsigned reads = 0;
    const auto read = [&](size_t* read_size, void* data) {
        if (++reads == 1) {
            *read_size = 256;
            return VK_SUCCESS;
        }
        REQUIRE(data != nullptr);
        *read_size = 200;
        return VK_INCOMPLETE;
    };
    REQUIRE(Vulkan::TryReadVulkanPipelineCacheData(read, size, bytes) == VK_INCOMPLETE);
    REQUIRE(size == 200);
    REQUIRE(Vulkan::UsableVulkanPipelineCacheData(VK_INCOMPLETE, size));
}

TEST_CASE("Pipeline cache save refuses a read with no cache in it", "[video_core][vk_cache_data]") {
    // A driver that serialized nothing after a build overtook the query (MoltenVK did): no bytes
    // with VK_INCOMPLETE. Saved, it would have replaced the file with an empty cache.
    std::vector<char> bytes;
    size_t size = 0;
    unsigned reads = 0;
    const auto read = [&](size_t* read_size, void*) {
        if (++reads == 1) {
            *read_size = 511;
            return VK_SUCCESS;
        }
        *read_size = 0;
        return VK_INCOMPLETE;
    };
    REQUIRE(Vulkan::TryReadVulkanPipelineCacheData(read, size, bytes) == VK_INCOMPLETE);
    REQUIRE(size == 0);
    REQUIRE_FALSE(Vulkan::UsableVulkanPipelineCacheData(VK_INCOMPLETE, size));
    REQUIRE_FALSE(Vulkan::UsableVulkanPipelineCacheData(
        VK_SUCCESS, sizeof(VkPipelineCacheHeaderVersionOne) - 1));
    REQUIRE(
        Vulkan::UsableVulkanPipelineCacheData(VK_SUCCESS, sizeof(VkPipelineCacheHeaderVersionOne)));
    // After an overtaken read, a header alone is an empty cache standing in for a full one.
    REQUIRE_FALSE(Vulkan::UsableVulkanPipelineCacheData(VK_INCOMPLETE,
                                                        sizeof(VkPipelineCacheHeaderVersionOne)));
    REQUIRE(Vulkan::UsableVulkanPipelineCacheData(VK_INCOMPLETE,
                                                  sizeof(VkPipelineCacheHeaderVersionOne) + 1));
}

TEST_CASE("Pipeline cache save reports the size asked for when the buffer can't be allocated",
          "[video_core][vk_cache_data]") {
    std::pmr::vector<char> bytes{std::pmr::null_memory_resource()};
    size_t size = 0;
    const auto read = [&](size_t* read_size, void*) {
        *read_size = 4096;
        return VK_SUCCESS;
    };
    REQUIRE(Vulkan::TryReadVulkanPipelineCacheData(read, size, bytes) ==
            VK_ERROR_OUT_OF_HOST_MEMORY);
    CHECK(size == 4096);
    CHECK_FALSE(Vulkan::UsableVulkanPipelineCacheData(VK_ERROR_OUT_OF_HOST_MEMORY, size));
}

namespace {
// Takes `room` bytes, then fails every write, as a full disk does.
class FullDiskBuffer final : public std::streambuf {
public:
    explicit FullDiskBuffer(std::size_t room_) : room{room_} {}
    std::string written;

protected:
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        const auto take = static_cast<std::streamsize>(
            (std::min)(room - written.size(), static_cast<std::size_t>(n)));
        written.append(s, static_cast<std::size_t>(take));
        return take;
    }
    int_type overflow(int_type ch) override {
        if (traits_type::eq_int_type(ch, traits_type::eof()) || written.size() >= room) {
            return traits_type::eof();
        }
        written.push_back(traits_type::to_char_type(ch));
        return ch;
    }

private:
    std::size_t room;
};
} // namespace

TEST_CASE("Pipeline cache file write throws when the last piece is cut short",
          "[video_core][vk_cache_data]") {
    constexpr std::array<char, 8> magic{'m', 'a', 'g', 'i', 'c', '0', '0', '1'};
    const std::vector<char> data(100, 'x');
    unsigned progress = 0;
    SECTION("Room for everything") {
        FullDiskBuffer buffer{8 + 4 + data.size()};
        std::ostream out{&buffer};
        Vulkan::WriteVulkanPipelineCacheFile(out, magic, 7, data, 32, [&] { ++progress; });
        CHECK(buffer.written.size() == 8 + 4 + data.size());
        CHECK(progress == 1 + 4);
    }
    SECTION("A chunk of 0 is taken as 1") {
        FullDiskBuffer buffer{8 + 4 + data.size()};
        std::ostream out{&buffer};
        Vulkan::WriteVulkanPipelineCacheFile(out, magic, 7, data, 0, [&] { ++progress; });
        CHECK(buffer.written.size() == 8 + 4 + data.size());
    }
    SECTION("The disk fills in the last piece") {
        FullDiskBuffer buffer{8 + 4 + data.size() - 1};
        std::ostream out{&buffer};
        CHECK_THROWS_AS(
            Vulkan::WriteVulkanPipelineCacheFile(out, magic, 7, data, 32, [&] { ++progress; }),
            std::ios_base::failure);
    }
}

TEST_CASE("Runtime pipeline report formatting cannot lose the pipeline on allocation failure",
          "[video_core][vk_pipeline_report]") {
    std::string log;
    const auto build = [&](std::pmr::memory_resource* resource) {
        const auto report = Vulkan::MakeRuntimePipelineReportGuard([&] {
            fmt::basic_memory_buffer<char, 1, std::pmr::polymorphic_allocator<char>> message{
                std::pmr::polymorphic_allocator<char>{resource}};
            fmt::format_to(std::back_inserter(message), "pipeline={:016x}", 42);
            log.assign(message.data(), message.size());
        });
        return 42;
    };

    REQUIRE(build(std::pmr::null_memory_resource()) == 42);
    REQUIRE(log.empty());
    REQUIRE(build(std::pmr::new_delete_resource()) == 42);
    REQUIRE(log == "pipeline=000000000000002a");
}
