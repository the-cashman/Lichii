// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <filesystem>
#include <random>
#include <string>
#include <string_view>
#include <catch2/catch_test_macros.hpp>
#include "common/common_types.h"
#include "common/fs/file.h"
#include "common/fs/fs_util.h"

namespace {
// U+2019 is in Windows-1252, so reading its UTF-8 bytes in the ANSI code page gives mojibake
// rather than an error; the CJK characters are in no single-byte code page.
struct NonAsciiDir {
    std::filesystem::path root;
    NonAsciiDir() {
        std::u8string name = u8"lichii-fs-utf8-Yoshi\u2019s Wooly World Amiibo-\u65e5\u672c-";
        name += Common::FS::ToU8String(std::to_string(std::random_device{}()));
        root = std::filesystem::temp_directory_path() / name;
        std::filesystem::create_directories(root);
    }
    ~NonAsciiDir() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
};
} // namespace

TEST_CASE("IOFile treats std::string paths as UTF-8", "[fs]") {
    using Common::FS::FileAccessMode;
    const NonAsciiDir dir;
    const auto native = dir.root / u8"amiibo.bin";
    const std::string utf8 = Common::FS::PathToUTF8String(native);
    constexpr std::array<u8, 4> data{0x04, 0x01, 0x02, 0x03};

    {
        Common::FS::IOFile file{utf8, FileAccessMode::Write};
        REQUIRE(file.IsOpen());
        CHECK(file.GetPath() == native);
        CHECK(file.Write(data) == data.size());
    }
    REQUIRE(std::filesystem::is_regular_file(native));
    CHECK(std::filesystem::file_size(native) == data.size());

    {
        const Common::FS::IOFile file{std::string_view{utf8}, FileAccessMode::Read};
        REQUIRE(file.IsOpen());
        std::array<u8, 4> read{};
        CHECK(file.Read(read) == read.size());
        CHECK(read == data);
    }

    Common::FS::IOFile file;
    file.Open(utf8, FileAccessMode::Read);
    CHECK(file.IsOpen());
    file.Open(std::string_view{utf8}, FileAccessMode::Read);
    CHECK(file.IsOpen());
}
