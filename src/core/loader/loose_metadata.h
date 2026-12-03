// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cctype>
#include <string_view>

namespace Loader::LooseMetadata {

constexpr std::size_t MaxDirectories = 4;

inline bool IsStorageDirectory(std::string_view name) {
    const auto equals = [name](std::string_view value) {
        return std::ranges::equal(name, value, [](unsigned char a, unsigned char b) {
            return std::tolower(a) == std::tolower(b);
        });
    };
    return equals("base") || equals("update") || equals("updates") ||
           (!name.empty() && name.find_first_not_of("0123456789abcdefABCDEF") == name.npos);
}

inline bool IsImageExtension(std::string_view ext) {
    return ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "bmp";
}

inline bool IsControlExtension(std::string_view ext) {
    return ext == "nacp";
}

inline bool IsSidecar(std::string_view name) {
    if (name == "main.npdm" || (name.starts_with("icon_") && name.ends_with(".dat"))) {
        return true;
    }
    const auto dot = name.rfind('.');
    if (dot == name.npos) {
        return false;
    }
    const auto ext = name.substr(dot + 1);
    return IsImageExtension(ext) || IsControlExtension(ext);
}

} // namespace Loader::LooseMetadata
