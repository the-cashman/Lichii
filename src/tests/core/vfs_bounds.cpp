// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <limits>
#include <memory>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/file_sys/vfs/vfs_offset.h"
#include "core/file_sys/vfs/vfs_static.h"
#include "core/file_sys/vfs/vfs_vector.h"

// Reads and writes at or past the end of the in-memory files, and offset + length overflow. Each
// of these used to compute size - offset or offset + length without a check, which wraps.
namespace {

using namespace FileSys;

TEST_CASE("ArrayVfsFile reads nothing at or past its end", "[core][vfs]") {
    const ArrayVfsFile<4> file(std::array<u8, 4>{1, 2, 3, 4});
    std::array<u8, 4> out{};
    REQUIRE(file.Read(out.data(), out.size(), 2) == 2);
    REQUIRE(out[0] == 3);
    REQUIRE(file.Read(out.data(), out.size(), 4) == 0);
    REQUIRE(file.Read(out.data(), out.size(), 5) == 0);
    REQUIRE(file.Read(out.data(), out.size(), std::numeric_limits<std::size_t>::max()) == 0);
}

TEST_CASE("StaticVfsFile reads nothing at or past its end", "[core][vfs]") {
    const StaticVfsFile file(u8{0xAB}, 4);
    std::array<u8, 4> out{};
    REQUIRE(file.Read(out.data(), out.size(), 3) == 1);
    REQUIRE(out[0] == 0xAB);
    REQUIRE(file.Read(out.data(), out.size(), 4) == 0);
    REQUIRE(file.Read(out.data(), out.size(), 5) == 0);
    REQUIRE(file.ReadBytes(4, 3) == std::vector<u8>{0xAB});
    REQUIRE(file.ReadBytes(4, 4).empty());
    REQUIRE(file.ReadBytes(4, 5).empty());
}

TEST_CASE("OffsetVfsFile reads nothing at or past the end of its window", "[core][vfs]") {
    const auto parent = std::make_shared<VectorVfsFile>(std::vector<u8>{1, 2, 3, 4, 5, 6, 7, 8});
    const OffsetVfsFile window(parent, 2, 2); // bytes 3 and 4
    std::array<u8, 4> out{};
    REQUIRE(window.Read(out.data(), out.size(), 1) == 1);
    REQUIRE(out[0] == 4);
    // Past the window the parent still has bytes; none of them may be read.
    REQUIRE(window.Read(out.data(), out.size(), 2) == 0);
    REQUIRE(window.Read(out.data(), out.size(), 3) == 0);
    REQUIRE(window.ReadBytes(4, 1) == std::vector<u8>{4});
    REQUIRE(window.ReadBytes(4, 2).empty());
    REQUIRE(window.ReadBytes(4, 3).empty());
}

TEST_CASE("VectorVfsFile refuses a write whose end overflows", "[core][vfs]") {
    VectorVfsFile file(std::vector<u8>{1, 2, 3, 4});
    const std::array<u8, 2> in{9, 9};
    REQUIRE(file.Write(in.data(), in.size(), std::numeric_limits<std::size_t>::max()) == 0);
    REQUIRE(file.Write(in.data(), in.size(), std::numeric_limits<std::size_t>::max() - 1) == 0);
    REQUIRE(file.ReadAllBytes() == std::vector<u8>{1, 2, 3, 4});
    // An ordinary write past the end still grows the file.
    REQUIRE(file.Write(in.data(), in.size(), 3) == 2);
    REQUIRE(file.ReadAllBytes() == std::vector<u8>{1, 2, 3, 9, 9});
}

} // Anonymous namespace
