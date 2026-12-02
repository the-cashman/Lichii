// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <latch>
#include <new>
#include <span>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "video_core/textures/astc.h"
#include "video_core/textures/bcn.h"
#include "video_core/textures/workers.h"

namespace {

thread_local bool fail_allocations{};
thread_local size_t allowed_allocations{};

struct AllocationFailure {
    explicit AllocationFailure(size_t allowed) {
        allowed_allocations = allowed;
        fail_allocations = true;
    }

    ~AllocationFailure() {
        fail_allocations = false;
    }
};

// Fails queueing a row after some rows were queued behind busy workers, then checks that nothing
// writes the output once the conversion has thrown.
template <class Convert>
void CheckRowsFinishBeforeThrow(Convert&& convert, std::vector<u8>& output) {
    auto& workers = Tegra::Texture::GetThreadWorkers();
    std::latch release{1};
    for (int i = 0; i < 64; ++i) {
        workers.QueueWork([&release] { release.wait(); });
    }
    std::jthread releaser{[&release] {
        std::this_thread::sleep_for(std::chrono::milliseconds{200});
        release.count_down();
    }};

    std::vector<u8> at_throw;
    try {
        const AllocationFailure fail{3};
        convert();
    } catch (const std::bad_alloc&) {
        at_throw = output;
    }
    releaser.join();
    workers.WaitForRequests();

    REQUIRE_FALSE(at_throw.empty());
    CHECK(std::ranges::any_of(output, [](u8 byte) { return byte != 0; }));
    CHECK(std::ranges::equal(output, at_throw));
}

} // namespace

void* operator new(size_t size) {
    if (fail_allocations) {
        if (allowed_allocations == 0) {
            throw std::bad_alloc{};
        }
        --allowed_allocations;
    }
    if (void* ptr = std::malloc(size == 0 ? 1 : size)) {
        return ptr;
    }
    throw std::bad_alloc{};
}

void operator delete(void* ptr) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, size_t) noexcept {
    std::free(ptr);
}

TEST_CASE("ASTC decompression finishes its queued rows when queueing one fails",
          "[texture_conversion_oom]") {
    constexpr u32 size = 64;
    std::vector<u8> input((size / 4) * (size / 4) * 16, 0xFF);
    for (size_t block = 0; block < input.size(); block += 16) {
        input[block] = 0xFC;
        input[block + 1] = 0xFD;
    }
    std::vector<u8> output(size * size * 4);
    CheckRowsFinishBeforeThrow(
        [&] { Tegra::Texture::ASTC::Decompress(input, size, size, 1, 4, 4, output); }, output);
}

TEST_CASE("BC3 compression finishes its queued rows when queueing one fails",
          "[texture_conversion_oom]") {
    constexpr u32 size = 64;
    std::vector<u8> input(size * size * 4, 0x80);
    std::vector<u8> output((size / 4) * (size / 4) * 16);
    CheckRowsFinishBeforeThrow(
        [&] { Tegra::Texture::BCN::CompressBC3(input, size, size, 1, output); }, output);
}
