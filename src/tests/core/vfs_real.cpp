// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>

#include <catch2/catch_test_macros.hpp>
#include "common/fs/file.h"
#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/fsa/fs_i_filesystem.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "tests/common/temp_dir.h"

TEST_CASE("Closing and committing a save keeps its bytes unchanged", "[core][vfs]") {
    const Tests::TempDir temp{"lichii-save-close"};
    FileSys::RealVfsFilesystem real;
    const auto root = real.OpenDirectory(Common::FS::PathToUTF8String(temp.Path()),
                                         FileSys::OpenMode::ReadWrite);
    FileSys::Fsa::IFileSystem save{root, true};
    const std::array<u8, 5> data{0x42, 0, 0x0a, 0x0d, 0xff};
    {
        const auto file = root->CreateFile("game_data.sav");
        REQUIRE(file);
        REQUIRE(file->Write(data.data(), data.size(), 0) == data.size());
    }
    CHECK(save.Commit() == ResultSuccess);
    const Common::FS::IOFile file{temp / "game_data.sav", Common::FS::FileAccessMode::Read};
    REQUIRE(file.IsOpen());
    CHECK(file.GetSize() == data.size());
    std::array<u8, data.size()> stored{};
    REQUIRE(file.ReadSpan(std::span<u8>{stored}) == data.size());
    CHECK(stored == data);
}

#ifdef __linux__
#include <csignal>
#include <sys/resource.h>

TEST_CASE("Save commit reports a buffered write that failed on close", "[core][vfs]") {
    const Tests::TempDir temp{"lichii-save-close"};
    FileSys::RealVfsFilesystem real;
    const auto root = real.OpenDirectory(Common::FS::PathToUTF8String(temp.Path()),
                                         FileSys::OpenMode::ReadWrite);
    FileSys::Fsa::IFileSystem save{root, true};
    const auto nested = root->CreateSubdirectory("second_save");
    REQUIRE(nested);
    FileSys::Fsa::IFileSystem other_save{nested, true};
    auto file = root->CreateFile("game_data.sav");
    REQUIRE(file);

    struct rlimit previous_limit {};
    REQUIRE(getrlimit(RLIMIT_FSIZE, &previous_limit) == 0);
    const auto previous_handler = std::signal(SIGXFSZ, SIG_IGN);
    REQUIRE(previous_handler != SIG_ERR);
    SCOPE_EXIT { std::signal(SIGXFSZ, previous_handler); };
    const struct rlimit blocked_limit {0, previous_limit.rlim_max};
    REQUIRE(setrlimit(RLIMIT_FSIZE, &blocked_limit) == 0);
    SCOPE_EXIT { setrlimit(RLIMIT_FSIZE, &previous_limit); };

    REQUIRE(file->WriteByte(0x42));
    SECTION("the pending bytes are flushed by close") {}
    SECTION("a size query already tried to flush the pending bytes") {
        CHECK(file->GetSize() == 0);
    }
    file.reset();
    CHECK(std::filesystem::file_size(temp / "game_data.sav") == 0);
    CHECK(save.Commit() == ResultUnknown);
    CHECK(save.Commit() == ResultUnknown);
    CHECK(other_save.Commit() == ResultSuccess);
}
#endif

TEST_CASE("Real VFS can replace a file while its old reference is live", "[core][vfs]") {
    const Tests::TempDir temp{"lichii-vfs"};
    const auto path = Common::FS::PathToUTF8String(temp / "trial.ghost");
    FileSys::RealVfsFilesystem fs;
    const auto ghost = fs.CreateFile(path);
    REQUIRE(ghost);
    REQUIRE(ghost->WriteByte(0x42));
    REQUIRE(ghost->ReadByte(0) == 0x42);

    REQUIRE(fs.DeleteFile(path));
    REQUIRE_FALSE(fs.OpenFile(path));
    const auto replacement = fs.CreateFile(path);
    REQUIRE(replacement);
    REQUIRE(replacement->WriteByte(0x24));
    CHECK(replacement->ReadByte(0) == 0x24);
#ifdef _WIN32
    CHECK_FALSE(ghost->ReadByte(0));
    CHECK_FALSE(ghost->WriteByte(0x55));
#else
    CHECK(ghost->ReadByte(0) == 0x42);
    REQUIRE(ghost->WriteByte(0x55));
#endif
    CHECK(replacement->ReadByte(0) == 0x24);
}

TEST_CASE("Real VFS can rename a file while its reference is live", "[core][vfs]") {
    const Tests::TempDir temp{"lichii-vfs"};
    const auto old_path = Common::FS::PathToUTF8String(temp / "old.ghost");
    const auto new_path = Common::FS::PathToUTF8String(temp / "new.ghost");
    FileSys::RealVfsFilesystem fs;
    const auto ghost = fs.CreateFile(old_path);
    REQUIRE(ghost);
    REQUIRE(ghost->WriteByte(0x42));

    {
        const auto other = fs.CreateFile(new_path);
        REQUIRE(other);
        REQUIRE(other->WriteByte(0x24));
        CHECK_FALSE(ghost->Rename("new.ghost"));
        CHECK(ghost->ReadByte(0) == 0x42);
        CHECK(other->ReadByte(0) == 0x24);
        REQUIRE(fs.DeleteFile(new_path));
    }
    REQUIRE(ghost->Rename("new.ghost"));
    REQUIRE_FALSE(fs.OpenFile(old_path));
    const auto renamed = fs.OpenFile(new_path);
    REQUIRE(renamed);
    CHECK(renamed == ghost);
    CHECK(renamed->GetSize() == 1);
    CHECK(renamed->ReadAllBytes() == std::vector<u8>{0x42});
    const auto replacement = fs.CreateFile(old_path);
    REQUIRE(replacement);
    REQUIRE(replacement->Resize(2));
    CHECK(renamed->GetSize() == 1);
    CHECK(renamed->ReadByte(0) == 0x42);
}

#ifdef _WIN32
TEST_CASE("Real VFS reports a genuinely locked delete", "[core][vfs]") {
    const Tests::TempDir temp{"lichii-vfs"};
    const auto path = temp / "trial.ghost";
    FileSys::RealVfsFilesystem fs;
    const auto dir = fs.OpenDirectory(Common::FS::PathToUTF8String(temp.Path()));
    {
        const auto seed = fs.CreateFile(Common::FS::PathToUTF8String(path));
        REQUIRE(seed);
        REQUIRE(seed->WriteByte('a'));
    }
    const auto ghost = dir->GetFile("trial.ghost");
    REQUIRE(ghost);
    REQUIRE(ghost->ReadByte(0) == 'a');
    Common::FS::IOFile external{path, Common::FS::FileAccessMode::Read};
    REQUIRE(external.IsOpen());

    CHECK(dir->DeleteFileWithResult("trial.ghost") == FileSys::ResultTargetLocked);
    CHECK(std::filesystem::exists(path));
    CHECK(dir->GetFile("trial.ghost") == ghost);
    CHECK(ghost->ReadByte(0) == 'a');
    external.Close();
    CHECK(dir->DeleteFileWithResult("trial.ghost") == ResultSuccess);
    CHECK_FALSE(std::filesystem::exists(path));
}
#endif
