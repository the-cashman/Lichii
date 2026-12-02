// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/file_sys/errors.h"
#include "core/file_sys/fs_file.h"
#include "core/file_sys/fsa/fs_i_file.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/service/filesystem/filesystem.h"

namespace {

// A host disk with a few bytes left: files can't grow past what remains, as on a full drive.
struct Disk {
    std::size_t free = 0;
    // Writes fail once the file exists, as when the disk fills between a create and its writes.
    bool writes_fail = false;
};

class DiskFile final : public FileSys::VectorVfsFile {
public:
    DiskFile(std::shared_ptr<Disk> disk_, std::string name_)
        : VectorVfsFile({}, std::move(name_)), disk{std::move(disk_)} {}

    bool Resize(std::size_t new_size) override {
        const auto old_size = GetSize();
        if (new_size > old_size && new_size - old_size > disk->free) {
            return false;
        }
        disk->free = disk->free + old_size - new_size;
        return VectorVfsFile::Resize(new_size);
    }

    std::size_t Write(const u8* data_, std::size_t length, std::size_t offset) override {
        if (disk->writes_fail) {
            return 0;
        }
        if (offset + length > GetSize() && !Resize(offset + length)) {
            return 0;
        }
        return VectorVfsFile::Write(data_, length, offset);
    }

private:
    std::shared_ptr<Disk> disk;
};

class DiskDirectory final : public FileSys::VectorVfsDirectory {
public:
    DiskDirectory(std::shared_ptr<Disk> disk_, std::string name_)
        : VectorVfsDirectory({}, {}, std::move(name_)), disk{std::move(disk_)} {}

    FileSys::VirtualFile CreateFile(std::string_view file_name) override {
        auto file = std::make_shared<DiskFile>(disk, std::string{file_name});
        AddFile(file);
        return file;
    }

private:
    std::shared_ptr<Disk> disk;
};

} // namespace

// BotW saves by deleting game_data.sav and creating it again at its full size. With the host
// disk full, the create left an empty file and reported success, and the writes after it were
// dropped while the game was told they had landed: the next boot found a save of size 0.
TEST_CASE("A file there is no room for is not created", "[core][filesystem_full_disk]") {
    auto disk = std::make_shared<Disk>();
    disk->free = 16;
    auto root = std::make_shared<DiskDirectory>(disk, "");
    Service::FileSystem::VfsDirectoryServiceWrapper filesystem{root};

    CHECK(filesystem.CreateFile("/game_data.sav", 1024) == FileSys::ResultNotEnoughFreeSpace);
    CHECK(root->GetFile("game_data.sav") == nullptr);

    CHECK(filesystem.CreateFile("/caption.sav", 8) == ResultSuccess);
    REQUIRE(root->GetFile("caption.sav") != nullptr);
    CHECK(root->GetFile("caption.sav")->GetSize() == 8);
}

TEST_CASE("Writes and resizes that don't fit are reported to the game",
          "[core][filesystem_full_disk]") {
    auto disk = std::make_shared<Disk>();
    disk->free = 8;
    auto backend = std::make_shared<DiskFile>(disk, "option.sav");
    REQUIRE(backend->Resize(4));
    FileSys::Fsa::IFile file{backend};
    const std::vector<u8> data(16, 0x5a);

    // In place still works.
    CHECK(file.Write(0, data.data(), 4, FileSys::WriteOption::None) == ResultSuccess);
    // Past the end needs room the disk doesn't have.
    CHECK(file.Write(0, data.data(), 16, FileSys::WriteOption::None) ==
          FileSys::ResultNotEnoughFreeSpace);
    CHECK(file.SetSize(64) == FileSys::ResultNotEnoughFreeSpace);
    CHECK(file.SetSize(2) == ResultSuccess);
    CHECK(backend->GetSize() == 2);
}

TEST_CASE("A move between folders keeps its source when the copy doesn't fit",
          "[core][filesystem_full_disk]") {
    auto disk = std::make_shared<Disk>();
    auto root = std::make_shared<DiskDirectory>(disk, "");
    auto source = std::make_shared<DiskDirectory>(disk, "source");
    auto target = std::make_shared<DiskDirectory>(disk, "target");
    root->AddDirectory(source);
    root->AddDirectory(target);
    auto save = std::make_shared<FileSys::VectorVfsFile>(std::vector<u8>(32, 1), "save");
    source->AddFile(save);
    Service::FileSystem::VfsDirectoryServiceWrapper filesystem{root};

    SECTION("no room to create the copy") {
        disk->free = 8;
    }
    SECTION("the copy's writes fail") {
        disk->free = 64;
        disk->writes_fail = true;
    }
    CHECK(filesystem.RenameFile("/source/save", "/target/save") ==
          FileSys::ResultNotEnoughFreeSpace);
    CHECK(source->GetFile("save") == save);
    CHECK(save->GetSize() == 32);
    CHECK(target->GetFile("save") == nullptr);
}
