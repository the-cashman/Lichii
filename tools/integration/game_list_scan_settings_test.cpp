// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <source_location>

#include "qt_common/game_list/scan_settings.h"

namespace {

void Check(bool condition, std::source_location location = std::source_location::current()) {
    if (!condition) {
        std::cerr << "Game-list settings regression failed at line " << location.line() << '\n';
        std::exit(1);
    }
}

} // namespace

int main() {
    using Refresh = GameListScanSettings::Refresh;

    const GameListScanSettings initial{
        .folders = {{"games", false}, {"homebrew", true}},
        .external_content_dirs = {"updates"},
        .nand_dir = "nand",
        .sdmc_dir = "sdcard",
        .load_dir = "mods",
        .keys = {},
        .firmware_mtime = {},
        .locale = "en",
        .language = 1,
        .region = 1,
        .use_dev_keys = false,
        .cache_enabled = true,
    };
    Check(GameListScanSettings{initial}.ChangesSince(initial) == Refresh::None);
    const auto change_result = [&](auto change) {
        auto settings = initial;
        change(settings);
        return settings.ChangesSince(initial);
    };
    const auto verify = [&](auto change) { return change_result(change) == Refresh::Verify; };
    const auto reload = [&](auto change) { return change_result(change) == Refresh::ReloadContent; };
    Check(verify([](auto& settings) { settings.folders[0].path = "new-games"; }));
    Check(verify([](auto& settings) { settings.folders[0].deep_scan = true; }));
    Check(verify([](auto& settings) { settings.folders.pop_back(); }));
    Check(verify([](auto& settings) { settings.locale = "nl"; }));
    Check(verify([](auto& settings) { ++settings.language; }));
    Check(verify([](auto& settings) { ++settings.region; }));
    Check(verify([](auto& settings) { settings.cache_enabled = false; }));
    Check(verify([](auto& settings) {
        settings.external_content_from_folders = !settings.external_content_from_folders;
    }));
    Check(reload([](auto& settings) { settings.external_content_dirs.clear(); }));
    Check(reload([](auto& settings) { settings.nand_dir = "new-nand"; }));
    Check(reload([](auto& settings) { settings.sdmc_dir = "new-sdcard"; }));
    Check(reload([](auto& settings) { settings.load_dir = "new-mods"; }));
    Check(reload([](auto& settings) { settings.use_dev_keys = true; }));
    Check(reload([](auto& settings) {
        settings.firmware_mtime = std::filesystem::file_time_type{};
    }));

    auto keyed = initial;
    keyed.keys.push_back({"prod.keys", 10, {}});
    Check(keyed.ChangesSince(initial) == Refresh::ReloadContent);
    Check(initial.ChangesSince(keyed) == Refresh::ReloadContent);
    auto changed_key = keyed;
    ++changed_key.keys[0].size;
    Check(changed_key.ChangesSince(keyed) == Refresh::ReloadContent);
    changed_key = keyed;
    changed_key.keys[0].mtime += std::filesystem::file_time_type::duration{1};
    ++changed_key.language;
    Check(changed_key.ChangesSince(keyed) == Refresh::ReloadContent);
}
