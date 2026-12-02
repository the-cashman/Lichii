// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/fs/path_util.h"

using namespace Common::FS;

TEST_CASE("Lichii keeps its data apart from Eden's", "[fs]") {
    const auto& data = GetEdenPath(EdenPath::EdenDir);
    if (data.filename() == "user") {
        SKIP("portable user directory in use");
    }
    CHECK(data.filename() == "lichii");
    CHECK(GetLegacyPath(LegacyEdenDir).filename() == "eden");
    CHECK(GetLegacyPath(LegacyEdenDir).parent_path() == data.parent_path());
}

#ifndef _WIN32
#include <cstdlib>
#include <string>

TEST_CASE("XDG directories ignore empty and relative values", "[fs]") {
    const char* const saved = std::getenv("XDG_DATA_HOME");
    const std::string saved_value = saved ? saved : "";
    const auto restore = [&] {
        if (saved) {
            setenv("XDG_DATA_HOME", saved_value.c_str(), 1);
        } else {
            unsetenv("XDG_DATA_HOME");
        }
    };

    unsetenv("XDG_DATA_HOME");
    const auto fallback = GetDataDirectory("XDG_DATA_HOME");
    CHECK(fallback.is_absolute());

    setenv("XDG_DATA_HOME", "", 1);
    CHECK(GetDataDirectory("XDG_DATA_HOME") == fallback);
    setenv("XDG_DATA_HOME", "relative/dir", 1);
    CHECK(GetDataDirectory("XDG_DATA_HOME") == fallback);
    setenv("XDG_DATA_HOME", "/tmp/xdg-data", 1);
    CHECK(GetDataDirectory("XDG_DATA_HOME") == "/tmp/xdg-data");
    restore();
}
#endif

#ifdef _WIN32
#include <cstdlib>
#include <optional>
#include <string>

namespace {
// Sets EDEN_APPDATA_ROAMING for the scope (unset for an empty value), restoring it after.
struct AppDataOverride {
    std::optional<std::wstring> saved;
    explicit AppDataOverride(const wchar_t* value) {
        if (const wchar_t* const old = _wgetenv(L"EDEN_APPDATA_ROAMING")) {
            saved = old;
        }
        _wputenv_s(L"EDEN_APPDATA_ROAMING", value);
    }
    ~AppDataOverride() {
        _wputenv_s(L"EDEN_APPDATA_ROAMING", saved ? saved->c_str() : L"");
    }
};
} // namespace

TEST_CASE("EDEN_APPDATA_ROAMING stands in for %APPDATA% when absolute and not when unset or "
          "relative",
          "[fs]") {
    std::filesystem::path known_folder;
    {
        // An empty value unsets the variable on Windows.
        const AppDataOverride unset{L""};
        known_folder = GetAppDataRoamingDirectory();
        CHECK(known_folder.is_absolute());
    }
    {
        const AppDataOverride relative{L"relative\\dir"};
        CHECK(GetAppDataRoamingDirectory() == known_folder);
    }
    {
        const AppDataOverride absolute{L"C:\\eden-appdata-test"};
        CHECK(GetAppDataRoamingDirectory() == std::filesystem::path{L"C:\\eden-appdata-test"});
    }
}

TEST_CASE("EDEN_APPDATA_ROAMING reaches the emulator's folder and every legacy folder", "[fs]") {
    if (IsPortableMode()) {
        SKIP("portable user directory in use");
    }
    const std::filesystem::path root{L"C:\\eden-appdata-test"};
    const auto under_root = [&](const std::filesystem::path& path) {
        const auto relative = path.lexically_relative(root);
        return !relative.empty() && *relative.begin() != "..";
    };
    {
        const AppDataOverride absolute{root.c_str()};
        // Every path is derived again from the variable (and nothing is created).
        SetAppDirectory("");
        CHECK(under_root(GetEdenPath(EdenPath::EdenDir)));
        CHECK(under_root(GetEdenPath(EdenPath::ConfigDir)));
        CHECK(under_root(GetEdenPath(EdenPath::CacheDir)));
        for (int path = LegacyEdenDir; path <= RyujinxDir; ++path) {
            INFO("legacy path " << path);
            CHECK(under_root(GetLegacyPath(static_cast<EmuPath>(path))));
        }
    }
    // Derived again from the variable as it was before the test.
    SetAppDirectory("");
}
#endif
