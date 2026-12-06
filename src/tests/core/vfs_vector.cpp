// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/file_sys/vfs/vfs_vector.h"

namespace {
// A null buffer the compiler cannot see is null: read from a volatile, so it is not propagated
// into an inlined memcpy, where GCC 13 reports a null argument (-Wnonnull) on a path the length
// check never takes.
u8* NullBuffer() {
    static u8* volatile null_buffer = nullptr;
    return null_buffer;
}

TEST_CASE("VectorVfsFile reads stop at the end of the data", "[core][vfs]") {
    const FileSys::VectorVfsFile file(std::vector<u8>{1, 2, 3, 4});
    std::array<u8, 8> out{};

    REQUIRE(file.Read(out.data(), out.size(), 2) == 2);
    REQUIRE(out[0] == 3);
    REQUIRE(out[1] == 4);
    REQUIRE(file.Read(out.data(), out.size(), 4) == 0);
    REQUIRE(file.Read(out.data(), out.size(), 100) == 0);

    const FileSys::VectorVfsFile empty;
    REQUIRE(empty.Read(out.data(), out.size(), 0) == 0);
}

// A zero-length copy may come with a null buffer (an empty vector's data()). memcpy must not be
// given a null pointer even to copy nothing, which only UBSan reports; these pin the results.
TEST_CASE("VectorVfsFile reads nothing into a null buffer", "[core][vfs]") {
    const FileSys::VectorVfsFile file(std::vector<u8>{1, 2, 3, 4});
    REQUIRE(file.Read(NullBuffer(), 0, 0) == 0);
    REQUIRE(file.Read(NullBuffer(), 0, 3) == 0);

    const FileSys::VectorVfsFile empty;
    REQUIRE(empty.Read(NullBuffer(), 0, 0) == 0);
}

TEST_CASE("VectorVfsFile writes nothing from a null buffer and still grows", "[core][vfs]") {
    FileSys::VectorVfsFile file;
    REQUIRE(file.Write(NullBuffer(), 0, 0) == 0);
    REQUIRE(file.GetSize() == 0);
    // A zero-length write past the end still grows the file to its offset, as before.
    REQUIRE(file.Write(NullBuffer(), 0, 6) == 0);
    REQUIRE(file.ReadAllBytes() == std::vector<u8>(6, 0));
}

TEST_CASE("ArrayVfsFile reads nothing into a null buffer", "[core][vfs]") {
    const FileSys::ArrayVfsFile<4> file(std::array<u8, 4>{1, 2, 3, 4});
    REQUIRE(file.Read(NullBuffer(), 0, 0) == 0);
    REQUIRE(file.Read(NullBuffer(), 0, 4) == 0);
}
} // namespace
