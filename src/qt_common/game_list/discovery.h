// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <unordered_set>
#include <utility>
#include <vector>

namespace GameListDiscovery {

struct Result {
    std::vector<std::filesystem::path> files;
    std::vector<std::filesystem::path> directories;
    std::size_t skipped_romfs{};
    std::size_t errors{};
};

struct DirectoryEntries {
    std::vector<std::filesystem::path> directories;
    std::vector<std::filesystem::path> files;
    bool present{};
    bool error{};

    bool IsExeFS() const {
        return std::ranges::any_of(files, [](const auto& path) {
                   return path.filename() == "main";
               }) &&
               std::ranges::any_of(files, [](const auto& path) {
                   return path.filename() == "main.npdm";
               });
    }
};

template <typename Stopped>
DirectoryEntries ReadDirectory(const std::filesystem::path& path, Stopped stopped) {
    namespace fs = std::filesystem;
    DirectoryEntries result;
    std::error_code ec;
    fs::directory_iterator it{path, ec};
    if (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory) {
        return result;
    }
    result.present = !ec;
    for (; !ec && it != fs::directory_iterator{} && !stopped(); it.increment(ec)) {
        const auto& entry = *it;
        std::error_code entry_ec;
        if (entry.is_directory(entry_ec) && !entry.is_symlink(entry_ec)) {
            result.directories.push_back(entry.path());
        } else if (entry.is_regular_file(entry_ec)) {
            result.files.push_back(entry.path());
        }
        result.error |= bool(entry_ec);
    }
    result.error |= bool(ec);
    std::ranges::sort(result.directories);
    std::ranges::sort(result.files);
    return result;
}

template <typename Supported, typename Stopped, typename Read>
Result Discover(const std::filesystem::path& root, bool deep, Supported supported,
                Stopped stopped, Read read) {
    namespace fs = std::filesystem;
    Result result;
    std::unordered_set<fs::path> files;
    std::unordered_set<fs::path> directories;
    const auto add_file = [&](const fs::path& path) {
        if (files.insert(path).second) {
            result.files.push_back(path);
        }
    };
    const auto watch = [&](const fs::path& path) {
        if (directories.insert(path).second) {
            result.directories.push_back(path);
        }
    };
    const auto list = [&](const fs::path& path) {
        auto contents = read(path);
        if (contents.present) {
            watch(path);
        }
        result.errors += contents.error ? 1 : 0;
        return contents;
    };
    const auto probe = [&](const fs::path& path) {
        if (list(path).IsExeFS()) {
            add_file(path / "main");
        }
    };
    const auto probe_layouts = [&](const fs::path& path) {
        const auto probe_content = [&](const fs::path& content) {
            probe(content / "exefs");
            for (const auto& directory : list(content / "updates").directories) {
                if (stopped()) {
                    break;
                }
                if (list(directory).present) {
                    probe(directory / "exefs");
                }
            }
        };
        probe_content(path);
        if (list(path / "base").present) {
            probe_content(path / "base");
        }
    };

    std::vector<std::pair<fs::path, unsigned>> pending{{root, 0}};
    while (!pending.empty() && !stopped()) {
        auto [directory, depth] = std::move(pending.back());
        pending.pop_back();
        const auto contents = list(directory);
        if (contents.IsExeFS()) {
            add_file(directory / "main");
            continue;
        }
        if (!deep) {
            probe_layouts(directory);
        }
        for (const auto& child : contents.directories) {
            if (stopped()) {
                break;
            }
            auto name = child.filename().u8string();
            std::transform(name.begin(), name.end(), name.begin(), [](char8_t c) {
                return static_cast<char8_t>(std::tolower(static_cast<unsigned char>(c)));
            });
            if (name == u8"romfs" && list(directory / "exefs").IsExeFS()) {
                ++result.skipped_romfs;
                continue;
            }
            if (deep || depth == 0) {
                pending.emplace_back(child, depth + 1);
            }
        }
        for (const auto& file : contents.files) {
            if (stopped()) {
                break;
            }
            if ((deep || depth == 0) && supported(file)) {
                add_file(file);
            }
        }
    }
    return result;
}

template <typename Supported, typename Stopped>
Result Discover(const std::filesystem::path& root, bool deep, Supported supported,
                Stopped stopped) {
    return Discover(root, deep, supported, stopped,
                    [&](const auto& path) { return ReadDirectory(path, stopped); });
}

} // namespace GameListDiscovery
