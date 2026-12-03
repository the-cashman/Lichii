// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <map>
#include <set>
#include <utility>

#include <QDir>
#include <QFileInfo>
#include <QSet>
#include <QThreadPool>
#include <QTimer>

#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/crypto/key_manager.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/qt_common.h"

#include "qt_common/game_list/game_list_p.h"
#include "qt_common/game_list/model.h"
#include "qt_common/game_list/worker.h"

GameListModel::GameListModel(std::shared_ptr<FileSys::VfsFilesystem> vfs_,
                             FileSys::ManualContentProvider* provider_,
                             const PlayTime::PlayTimeManager& play_time_manager_,
                             Core::System& system_, QObject* parent)
    : QStandardItemModel{parent}, vfs{std::move(vfs_)}, provider{provider_},
      play_time_manager{play_time_manager_}, system{system_} {
    watcher = new QFileSystemWatcher(this);
    external_watcher = new QFileSystemWatcher(this);

    connect(watcher, &QFileSystemWatcher::directoryChanged, this,
            &GameListModel::QueuePathChange);
    connect(watcher, &QFileSystemWatcher::fileChanged, this,
            &GameListModel::QueuePathChange);
    connect(external_watcher, &QFileSystemWatcher::directoryChanged, this, [this](const QString& path) {
        content_changed = true;
        QueuePathChange(path);
    });

    ResetExternalWatcher();

    insertColumns(0, COLUMN_COUNT);
    RetranslateUI();

    setSortRole(GameListItemPath::SortRole);
}

GameListModel::~GameListModel() {
    StopWorker();
}

void GameListModel::SetScanEnabled(bool enabled, bool stop_worker) {
    scan_enabled = enabled;
    if (!enabled && stop_worker) {
        StopWorker();
    } else if (enabled) {
        ScheduleDirectoryChanges();
    }
}

void GameListModel::PopulateAsync(QVector<UISettings::GameDir>& game_dirs) {
    if (!scan_enabled || system.IsPoweredOn()) {
        return;
    }
    changed_paths.clear();
    StartScan(game_dirs, {});
}

void GameListModel::StartScan(QVector<UISettings::GameDir>& game_dirs, const QStringList& paths) {
    StopWorker();

    if (std::exchange(content_changed, false)) {
        if (std::exchange(keys_changed, false)) {
            Core::Crypto::KeyManager::Instance().ResetKeys();
        }
        system.GetFileSystemController().CreateFactories(*vfs);
        ResetExternalWatcher();
    }
    const bool publish_snapshot = rowCount() == 0;
    scan_in_progress = true;
    current_worker = std::make_unique<GameListWorker>(vfs, provider, game_dirs,
                                                      play_time_manager, system, paths,
                                                      publish_snapshot);

    connect(current_worker.get(), &GameListWorker::DataAvailable, this, &GameListModel::WorkerEvent,
            Qt::QueuedConnection);

    QThreadPool::globalInstance()->start(current_worker.get());
    if (publish_snapshot) {
        emit PopulatingStarted();
    }
}

void GameListModel::WorkerEvent() {
    if (current_worker) {
        current_worker->ProcessEvents(this);
    }
}

void GameListModel::AddDirEntry(GameListDir* entry_items) {
    if (m_flat) {
        flat_dirs.emplace_back(entry_items);
        return;
    }
    invisibleRootItem()->appendRow(entry_items);
}

void GameListModel::AddEntry(const QList<QStandardItem*>& entry_items, GameListDir* parent) {
    if (m_flat) {
        entry_items[COLUMN_NAME]->setData(parent->data(Qt::DisplayRole),
                                          GameListItemPath::LibraryFolderRole);
        invisibleRootItem()->appendRow(entry_items);
    } else {
        parent->appendRow(entry_items);
    }
}

void GameListModel::ShowCachedScan() {
    showing_snapshot = true;
    FinishRows();
}

void GameListModel::ResetForVerifiedScan() {
    if (rowCount() != 0) {
        emit PopulatingStarted();
    }
    showing_snapshot = false;
    removeRows(0, rowCount());
    flat_dirs.clear();
    has_library_folder_names = false;
}

void GameListModel::DonePopulating(const QStringList& watch_list) {
    SetWatchedPaths(watch_list);
    scan_in_progress = false;
    if (!std::exchange(showing_snapshot, false)) {
        FinishRows();
    }
    emit PopulatingCompleted();
    ScheduleDirectoryChanges();
}

void GameListModel::FinishRows() {
    if (m_flat) {
        NameSharedLibraryFolders();
    }
    emit ShowList(!IsEmpty());

    if (!m_flat) {
        invisibleRootItem()->appendRow(new GameListAddDir());
        invisibleRootItem()->insertRow(0, new GameListFavorites());

        for (const auto id : std::as_const(UISettings::values.favorited_ids)) {
            AddFavorite(id);
        }
    }

    emit RowsReady();
}

void GameListModel::SetWatchedPaths(const QStringList& paths) {
    constexpr qsizetype max_paths = 5000;
    const QStringList current = watcher->directories() + watcher->files();
    const QSet<QString> current_set(current.begin(), current.end());
    const auto limited = paths.first(std::min(paths.size(), max_paths));
    const QSet<QString> wanted(limited.begin(), limited.end());

    const auto remove = (current_set - wanted).values();
    if (!remove.isEmpty()) {
        watcher->removePaths(remove);
    }
    const auto add = (wanted - current_set).values();
    if (!add.isEmpty()) {
        watcher->addPaths(add);
    }
}

void GameListModel::NameSharedLibraryFolders() {
    std::map<QString, QString> names;
    for (const auto& dir : flat_dirs) {
        const QString folder = dir->data(Qt::DisplayRole).toString();
        QString name;
        switch (static_cast<GameListItemType>(dir->type())) {
        case GameListItemType::SdmcDir:
            name = tr("SD card");
            break;
        case GameListItemType::UserNandDir:
            name = tr("NAND");
            break;
        case GameListItemType::SysNandDir:
            name = tr("System");
            break;
        default:
            name = QDir(folder).dirName();
            break;
        }
        names.emplace(folder, name.isEmpty() ? QDir::toNativeSeparators(folder) : name);
    }

    // The same program in two folders, or the same title for homebrew without a program id.
    const auto game_key = [](const QStandardItem* game) {
        const u64 program_id = game->data(GameListItemPath::ProgramIdRole).toULongLong();
        return program_id != 0
                   ? QString::number(program_id, 16)
                   : QStringLiteral("title:") +
                         game->data(GameListItemPath::TitleRole).toString().toCaseFolded();
    };
    std::map<QString, std::set<QString>> folders_by_game;
    for (int row = 0; row < rowCount(); ++row) {
        const QStandardItem* game = item(row, COLUMN_NAME);
        folders_by_game[game_key(game)].insert(
            game->data(GameListItemPath::LibraryFolderRole).toString());
    }

    // Two folders with the same name, such as two "Games" folders, also show their parent.
    std::map<QString, std::set<QString>> folders_by_name;
    for (const auto& [game, folders] : folders_by_game) {
        if (folders.size() > 1) {
            for (const QString& folder : folders) {
                folders_by_name[names[folder]].insert(folder);
            }
        }
    }
    for (const auto& [name, folders] : folders_by_name) {
        if (folders.size() > 1) {
            for (const QString& folder : folders) {
                const QString parent = QFileInfo(QDir::cleanPath(folder)).dir().dirName();
                if (!parent.isEmpty() && parent != QStringLiteral(".")) {
                    names[folder] = parent + QDir::separator() + name;
                }
            }
        }
    }

    has_library_folder_names = false;
    for (int row = 0; row < rowCount(); ++row) {
        QStandardItem* game = item(row, COLUMN_NAME);
        if (folders_by_game[game_key(game)].size() > 1) {
            game->setData(names[game->data(GameListItemPath::LibraryFolderRole).toString()],
                          GameListItemPath::LibraryFolderNameRole);
            has_library_folder_names = true;
        }
    }
}

void GameListModel::SetFolderSize(const QString& game_path, u64 size_bytes) {
    const auto update_children = [&](QStandardItem* parent) {
        for (int row = 0; row < parent->rowCount(); ++row) {
            // Favorites rows are plain QStandardItem clones (AddFavorite), so match the stored
            // type and set the size text directly instead of relying on the item classes.
            const QStandardItem* path_item = parent->child(row, COLUMN_NAME);
            if (path_item == nullptr ||
                path_item->data(GameListItem::TypeRole).toInt() !=
                    static_cast<int>(GameListItemType::Game) ||
                path_item->data(GameListItemPath::FullPathRole).toString() != game_path) {
                continue;
            }
            if (QStandardItem* size_item = parent->child(row, COLUMN_SIZE)) {
                size_item->setData(qulonglong{size_bytes}, GameListItemSize::SizeRole);
                size_item->setData(QtCommon::ReadableByteSize(size_bytes), Qt::DisplayRole);
                size_item->setToolTip({});
            }
        }
    };
    // Games sit at the top level in the flat list, and under their folder (or Favorites) in
    // the tree.
    update_children(invisibleRootItem());
    for (int row = 0; row < rowCount(); ++row) {
        update_children(item(row));
    }
}

void GameListModel::UpdatePlayTime(u64 program_id) {
    const auto seconds = play_time_manager.GetPlayTime(program_id);
    const auto update = [&](QStandardItem* parent) {
        for (int row = 0; row < parent->rowCount(); ++row) {
            auto* game = parent->child(row, COLUMN_NAME);
            if (game->data(GameListItem::TypeRole).toInt() ==
                    static_cast<int>(GameListItemType::Game) &&
                game->data(GameListItemPath::ProgramIdRole).toULongLong() == program_id) {
                parent->setChild(row, COLUMN_PLAY_TIME, new GameListItemPlayTime(seconds));
                GameListItemPath::SetPlayTimeTooltip(game, seconds);
            }
        }
    };
    update(invisibleRootItem());
    if (!m_flat) {
        for (int row = 0; row < rowCount(); ++row) {
            update(item(row));
        }
    }
}

bool GameListModel::IsEmpty() const {
    for (int i = 0; i < rowCount(); i++) {
        const QStandardItem* child = invisibleRootItem()->child(i);
        const auto type = static_cast<GameListItemType>(child->type());

        if (!child->hasChildren() &&
            (type == GameListItemType::SdmcDir || type == GameListItemType::UserNandDir ||
             type == GameListItemType::SysNandDir)) {
            invisibleRootItem()->removeRow(child->row());
            i--;
        }
    }

    return !invisibleRootItem()->hasChildren();
}

void GameListModel::ToggleFavorite(u64 program_id) {
    if (!UISettings::values.favorited_ids.contains(program_id)) {
        UISettings::values.favorited_ids.append(program_id);
        AddFavorite(program_id);
    } else {
        UISettings::values.favorited_ids.removeOne(program_id);
        RemoveFavorite(program_id);
    }
    emit SaveConfig();
}

void GameListModel::AddFavorite(u64 program_id) {
    auto* favorites_row = item(0);

    for (int i = 1; i < rowCount() - 1; i++) {
        const auto* folder = item(i);
        for (int j = 0; j < folder->rowCount(); j++) {
            if (folder->child(j)->data(GameListItemPath::ProgramIdRole).toULongLong() ==
                program_id) {
                QList<QStandardItem*> list;
                for (int k = 0; k < COLUMN_COUNT; k++) {
                    list.append(folder->child(j, k)->clone());
                }
                list[0]->setData(folder->child(j)->data(GameListItem::SortRole),
                                 GameListItem::SortRole);
                list[0]->setText(folder->child(j)->data(Qt::DisplayRole).toString());

                favorites_row->appendRow(list);
                return;
            }
        }
    }
}

void GameListModel::RemoveFavorite(u64 program_id) {
    auto* favorites_row = item(0);

    for (int i = 0; i < favorites_row->rowCount(); i++) {
        const auto* game = favorites_row->child(i);
        if (game->data(GameListItemPath::ProgramIdRole).toULongLong() == program_id) {
            favorites_row->removeRow(i);
            return;
        }
    }
}

void GameListModel::StopWorker() {
    scan_in_progress = false;
    if (!current_worker) {
        return;
    }

    // The worker may still be inside ProcessEvents further up the stack (a nested event loop
    // can trigger a repopulate), so stop it now but defer freeing it to the event loop.
    current_worker->disconnect();
    current_worker->Stop();
    current_worker.release()->deleteLater();
}

void GameListModel::RefreshContent(bool reload_keys) {
    keys_changed |= reload_keys;
    content_changed = true;
    PopulateAsync(UISettings::values.game_dirs);
}

void GameListModel::InvalidateCache() {
    StopWorker();
    using Common::FS::EdenPath;
    const auto path = Common::FS::GetEdenPath(EdenPath::CacheDir) / "game_list";
    if (Common::FS::Exists(path) && !Common::FS::RemoveDirRecursively(path)) {
        LOG_WARNING(Frontend, "Failed to remove game metadata cache files");
    }
}

void GameListModel::QueuePathChange(const QString& path) {
    if (!changed_paths.contains(path)) {
        changed_paths.append(path);
    }
    ScheduleDirectoryChanges();
}

void GameListModel::ScheduleDirectoryChanges() {
    if (scan_queued || scan_in_progress || !scan_enabled || system.IsPoweredOn() ||
        (changed_paths.isEmpty() && !content_changed)) {
        return;
    }
    scan_queued = true;
    QTimer::singleShot(0, this, [this] {
        scan_queued = false;
        if (scan_in_progress || !scan_enabled || system.IsPoweredOn()) {
            return;
        }
        if (!changed_paths.isEmpty()) {
            auto paths = std::exchange(changed_paths, {});
            StartScan(UISettings::values.game_dirs, paths);
        } else if (content_changed) {
            PopulateAsync(UISettings::values.game_dirs);
        }
    });
}

void GameListModel::ResetExternalWatcher() {
    auto watch_dirs = external_watcher->directories();
    if (!watch_dirs.isEmpty()) {
        external_watcher->removePaths(watch_dirs);
    }

    for (const std::string& dir : Settings::values.external_content_dirs) {
        external_watcher->addPath(QString::fromStdString(dir));
    }
}

void GameListModel::RetranslateUI() {
    setHeaderData(COLUMN_NAME, Qt::Horizontal, tr("Name"));
    setHeaderData(COLUMN_ADD_ONS, Qt::Horizontal, tr("Add-ons"));
    setHeaderData(COLUMN_FILE_TYPE, Qt::Horizontal, tr("File type"));
    setHeaderData(COLUMN_SIZE, Qt::Horizontal, tr("Size"));
    setHeaderData(COLUMN_PLAY_TIME, Qt::Horizontal, tr("Play time"));
}

void GameListModel::SetFlat(bool flat) {
    m_flat = flat;
}
