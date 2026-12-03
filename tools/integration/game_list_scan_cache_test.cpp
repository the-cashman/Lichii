// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <source_location>

#include <QFile>
#include <QTemporaryDir>

#include "qt_common/game_list/scan_cache.h"

namespace {

using namespace GameListScanCache;

void Check(bool condition, std::source_location location = std::source_location::current()) {
    if (!condition) {
        std::cerr << "Game-list cache regression failed at line " << location.line() << '\n';
        std::exit(1);
    }
}

void CheckStamps(const QString& root) {
    const auto path = root + QStringLiteral("/fixture-\u00e9.nsp");
    const std::filesystem::path native{path.toStdU16String()};
    QFile file{path};
    Check(!ReadStamp(path));
    Check(file.open(QIODevice::WriteOnly));
    Check(file.write("first") == 5);
    file.close();

    const auto initial = ReadStamp(path);
    Check(initial && initial->size == 5);
    Check(ReadStamp(path) == initial);

    using namespace std::chrono_literals;
    const auto modified = std::filesystem::last_write_time(native) - 4s;
    std::filesystem::last_write_time(native, modified);
    const auto same_size = ReadStamp(path);
    Check(same_size && same_size->size == initial->size && same_size->mtime != initial->mtime);

    const auto previous_mtime = std::filesystem::last_write_time(native);
    Check(file.open(QIODevice::Append));
    Check(file.write("!") == 1);
    file.close();
    std::filesystem::last_write_time(native, previous_mtime);
    const auto same_mtime = ReadStamp(path);
    Check(same_mtime && same_mtime->size == 6 && same_mtime->mtime == same_size->mtime);
    Check(file.remove());
    Check(!ReadStamp(path));

    const auto directory = ReadStamp(root);
    Check(directory && directory->size == -1);
}

void CheckPersistence(const QString& root) {
    const auto game_dir = root + QStringLiteral("/games");
    const auto other_dir = root + QStringLiteral("/games-archive");
    const auto game = game_dir + QStringLiteral("/folder/Fixture.nup");
    const auto hidden = game_dir + QStringLiteral("/folder/Update.nsp");
    const auto folder = game_dir + QStringLiteral("/folder");
    Check(InDirectory(game, game_dir));
    Check(InDirectory(game_dir, game_dir));
    Check(InDirectory(game, game_dir + u'/'));
    Check(!InDirectory(other_dir + QStringLiteral("/Fixture.nup"), game_dir));

    const auto loose = game_dir + QStringLiteral("/game/updates/0100000000000800/exefs");
    const auto dirs = LooseMetadataDirectories(loose + QStringLiteral("/main"));
    Check(dirs == QStringList{loose, game_dir + QStringLiteral("/game/updates/0100000000000800"),
                              game_dir + QStringLiteral("/game/updates"),
                              game_dir + QStringLiteral("/game")});
    Check(Loader::LooseMetadata::IsSidecar("main.npdm"));
    Check(Loader::LooseMetadata::IsSidecar("control.nacp"));
    Check(Loader::LooseMetadata::IsSidecar("icon_AmericanEnglish.dat"));
    Check(Loader::LooseMetadata::IsSidecar("art.png"));
    Check(!Loader::LooseMetadata::IsSidecar("main"));

    const Row row{
        .path = game,
        .name = QStringLiteral("Fixture"),
        .file_type = QStringLiteral("NUP"),
        .patches = QStringLiteral("Update (1.1.0)"),
        .missing_key_reason = {},
        .icon = "icon",
        .configuration = "config",
        .program_id = 0x0400000000001000ULL,
        .size = 1824,
        .switch2 = true,
        .loose = false,
        .can_forward = true,
    };
    const File cached_game{
        .stamp = {1824, 5},
        .sidecars = {{loose + QStringLiteral("/main.npdm"), {64, 4}},
                     {game_dir + QStringLiteral("/game/control.nacp"), {1024, 5}}},
        .rebuild_manual = false,
        .tickets = {{20, 16, QStringLiteral("Fixture.tik")}},
        .manual_entries = {{{200, 600, QStringLiteral("Fixture.nca")},
                            row.program_id, 1, QStringLiteral("1.1.0"), 0x80, 0x01}},
        .manual_titles = {row.program_id},
        .rows = {row},
    };
    const File cached_hidden{
        .stamp = {64, 9},
        .sidecars = {},
        .rebuild_manual = true,
        .tickets = {},
        .manual_entries = {},
        .manual_titles = {},
        .rows = {},
    };
    const Cache initial{
        .context = "metadata context",
        .dependencies = "content dependencies",
        .firmware = "firmware context",
        .storage_titles = {{row.program_id, "installed update"}},
        .sources = {
            {
                .path = game_dir,
                .deep_scan = true,
                .directories = {
                    {game_dir, {{-1, 16}, true, {folder}, {}}},
                    {folder, {{-1, 32}, true, {}, {game, hidden}}},
                },
                .files = {{game, cached_game}, {hidden, cached_hidden}},
                .installed_rows = {},
                .watch_paths = {game_dir, folder},
                .watch_files = {game, hidden},
            },
            {
                .path = QStringLiteral("UserNAND"),
                .deep_scan = false,
                .directories = {},
                .files = {},
                .installed_rows = {row},
                .watch_paths = {},
                .watch_files = {},
            },
        },
    };

    const auto path = root + QStringLiteral("/cache/library.bin");
    Check(Cache::Load(path) == Cache{});
    Check(initial.Save(path));
    Check(Cache::Load(path) == initial);

    auto changed = initial;
    changed.sources[0].files.remove(game);
    changed.sources[0].directories[folder].files.removeOne(game);
    changed.sources[0].watch_files.removeOne(game);
    Check(changed.Save(path));
    Check(Cache::Load(path) == changed);

    QFile file{path};
    Check(file.open(QIODevice::ReadWrite));
    Check(file.resize(file.size() - 1));
    file.close();
    Check(Cache::Load(path) == Cache{});
}

} // namespace

int main() {
    const QTemporaryDir dir;
    Check(dir.isValid());
    CheckStamps(dir.path());
    CheckPersistence(dir.path());
}
