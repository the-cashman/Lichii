// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

struct GameListScanSettings {
    enum class Refresh { None, Verify, ReloadContent };

    struct Folder {
        std::string path;
        bool deep_scan = false;
        bool operator==(const Folder&) const = default;
    };

    struct KeyFile {
        std::filesystem::path path;
        std::uintmax_t size;
        std::filesystem::file_time_type mtime;
        bool operator==(const KeyFile&) const = default;
    };

    std::vector<Folder> folders;
    std::vector<std::string> external_content_dirs;
    std::filesystem::path nand_dir;
    std::filesystem::path sdmc_dir;
    std::filesystem::path load_dir;
    std::vector<KeyFile> keys;
    std::optional<std::filesystem::file_time_type> firmware_mtime;
    std::string locale;
    std::uint32_t language = 0;
    std::uint32_t region = 0;
    bool use_dev_keys = false;
    bool cache_enabled = true;
    bool external_content_from_folders = true;

    bool operator==(const GameListScanSettings&) const = default;

    Refresh ChangesSince(const GameListScanSettings& before) const {
        if (*this == before) {
            return Refresh::None;
        }
        if (external_content_dirs != before.external_content_dirs ||
            nand_dir != before.nand_dir || sdmc_dir != before.sdmc_dir ||
            load_dir != before.load_dir || keys != before.keys ||
            firmware_mtime != before.firmware_mtime || use_dev_keys != before.use_dev_keys) {
            return Refresh::ReloadContent;
        }
        return Refresh::Verify;
    }
};
