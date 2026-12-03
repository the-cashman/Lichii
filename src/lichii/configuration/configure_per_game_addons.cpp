// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2016 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <memory>
#include <utility>

#include <fmt/format.h>

#include <QDesktopServices>
#include <QHash>
#include <QHeaderView>
#include <QMenu>
#include <QMessageBox>
#include <QSignalBlocker>
#include <QStandardItemModel>
#include <QStandardPaths>
#include <QString>
#include <QStyle>
#include <QTimer>
#include <QTreeView>

#include "common/common_types.h"
#include "configuration/addon/mod_select_dialog.h"
#include "core/core.h"
#include "core/file_sys/patch_manager.h"
#include "core/loader/loader.h"
#include "core/loader/nup.h"
#include "frontend_common/mod_manager.h"
#include "qt_common/abstract/frontend.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/util/mod.h"
#include "ui_configure_per_game_addons.h"
#include "lichii/configuration/configure_input.h"
#include "lichii/configuration/configure_per_game_addons.h"

ConfigurePerGameAddons::ConfigurePerGameAddons(Core::System& system_, QWidget* parent)
    : QWidget(parent), ui{std::make_unique<Ui::ConfigurePerGameAddons>()}, system{system_} {
    ui->setupUi(this);

    layout = new QVBoxLayout;
    tree_view = new QTreeView;
    item_model = new QStandardItemModel(tree_view);
    tree_view->setModel(item_model);
    tree_view->setAlternatingRowColors(true);
    tree_view->setSelectionMode(QHeaderView::ExtendedSelection);
    tree_view->setSelectionBehavior(QHeaderView::SelectRows);
    tree_view->setVerticalScrollMode(QHeaderView::ScrollPerPixel);
    tree_view->setHorizontalScrollMode(QHeaderView::ScrollPerPixel);
    tree_view->setSortingEnabled(true);
    tree_view->setEditTriggers(QHeaderView::NoEditTriggers);
    tree_view->setUniformRowHeights(true);
    tree_view->setContextMenuPolicy(Qt::CustomContextMenu);

    item_model->insertColumns(0, 2);
    item_model->setHeaderData(0, Qt::Horizontal, tr("Patch Name"));
    item_model->setHeaderData(1, Qt::Horizontal, tr("Version"));

    tree_view->header()->setStretchLastSection(false);
    tree_view->header()->setSectionResizeMode(0, QHeaderView::ResizeMode::Stretch);
    tree_view->header()->setMinimumSectionSize(150);

    // We must register all custom types with the Qt Automoc system so that we are able to use it
    // with signals/slots. In this case, QList falls under the umbrella of custom types.
    qRegisterMetaType<QList<QStandardItem*>>("QList<QStandardItem*>");

    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(tree_view);

    ui->scrollArea->setLayout(layout);

    ui->scrollArea->setEnabled(!system.IsPoweredOn());

    connect(item_model, &QStandardItemModel::itemChanged, this,
            &ConfigurePerGameAddons::OnItemChanged);

    connect(ui->folder, &QAbstractButton::clicked, this, &ConfigurePerGameAddons::InstallModFolder);
    connect(ui->zip, &QAbstractButton::clicked, this, &ConfigurePerGameAddons::InstallModZip);
    connect(ui->browse_mods, &QAbstractButton::clicked, this,
            &ConfigurePerGameAddons::BrowseModsRequested);

    connect(tree_view, &QTreeView::customContextMenuRequested, this,
            &ConfigurePerGameAddons::showContextMenu);
}

ConfigurePerGameAddons::~ConfigurePerGameAddons() = default;

void ConfigurePerGameAddons::OnItemChanged(QStandardItem* item) {
    if (update_items.size() > 1 && item->checkState() == Qt::Checked) {
        auto it = std::find(update_items.begin(), update_items.end(), item);
        if (it != update_items.end()) {
            for (auto* update_item : update_items) {
                if (update_item != item && update_item->checkState() == Qt::Checked) {
                    disconnect(item_model, &QStandardItemModel::itemChanged, this,
                               &ConfigurePerGameAddons::OnItemChanged);
                    update_item->setCheckState(Qt::Unchecked);
                    connect(item_model, &QStandardItemModel::itemChanged, this,
                            &ConfigurePerGameAddons::OnItemChanged);
                }
            }
        }
    }
}

QString ConfigurePerGameAddons::AddonKey(const QStandardItem& item) {
    const auto version = item.data(NUMERIC_VERSION);
    if (version.isValid() && item.text() == QStringLiteral("Update")) {
        return QStringLiteral("Update@%1").arg(version.toUInt());
    }
    return item.text();
}

void ConfigurePerGameAddons::ApplyConfiguration() {
    std::vector<std::string> disabled_addons;

    for (const auto& item : list_items) {
        if (item.front()->checkState() == Qt::Unchecked) {
            disabled_addons.push_back(AddonKey(*item.front()).toStdString());
        }
    }

    disabled_addons = FileSys::StoredDisabledAddons(title_id, std::move(disabled_addons));

    std::sort(disabled_addons.begin(), disabled_addons.end());
    auto& stored = Settings::values.disabled_addons;
    const auto previous = stored.find(title_id);
    if (previous == stored.end() ? !disabled_addons.empty()
                                 : previous->second != disabled_addons) {
        if (disabled_addons.empty()) {
            stored.erase(previous);
        } else {
            stored[title_id] = std::move(disabled_addons);
        }
        UISettings::values.is_game_list_reload_pending = true;
    }
    const QSignalBlocker block(item_model);
    for (const auto& row : list_items) {
        auto* const item = row.front();
        item->setData(static_cast<int>(item->checkState()), LOADED_CHECK_STATE);
    }
}

void ConfigurePerGameAddons::LoadFromFile(FileSys::VirtualFile file_) {
    SetFile(std::move(file_));
    LoadConfiguration();
}

void ConfigurePerGameAddons::SetFile(FileSys::VirtualFile file_) {
    file = std::move(file_);
}

void ConfigurePerGameAddons::SetTitleId(u64 id) {
    title_id = id;
    ui->browse_mods->setEnabled(id != 0 && !system.IsPoweredOn());
}

void ConfigurePerGameAddons::ReloadAfterModStore(const QSet<QString>& store_toggled) {
    QHash<QString, Qt::CheckState> pending;
    for (const auto& row : list_items) {
        const auto& item = *row.front();
        if (item.checkState() != item.data(LOADED_CHECK_STATE).toInt()) {
            const auto key = AddonKey(item);
            if (!store_toggled.contains(key)) {
                pending.insert(key, item.checkState());
            }
        }
    }

    LoadConfiguration();
    for (const auto& row : list_items) {
        auto* const item = row.front();
        const auto it = pending.constFind(AddonKey(*item));
        if (it != pending.cend()) {
            item->setCheckState(*it);
        }
    }
}

void ConfigurePerGameAddons::InstallMods(const QStringList& mods) {
    QStringList failed;
    for (const auto& mod : mods) {
        if (FrontendCommon::InstallMod(mod.toStdString(), title_id, true) ==
            FrontendCommon::Failed) {
            failed << QFileInfo(mod).baseName();
        }
    }

    if (failed.empty()) {
        QtCommon::Frontend::Success(tr("Mod Install Succeeded"),
                                    tr("Successfully installed all mods."));

        item_model->removeRows(0, item_model->rowCount());
        list_items.clear();
        LoadConfiguration();

        UISettings::values.is_game_list_reload_pending.exchange(true);
    } else {
        QtCommon::Frontend::Critical(
            tr("Mod Install Failed"),
            tr("Failed to install the following mods:\n\t%1\nCheck the log for details.")
                .arg(failed.join(QStringLiteral("\n\t"))));
    }
}

void ConfigurePerGameAddons::InstallModPath(const QString& path, const QString& fallbackName) {
    const auto mods = QtCommon::Mod::GetModFolders(path, fallbackName);

    if (mods.size() > 1) {
        ModSelectDialog* dialog = new ModSelectDialog(mods, this);
        connect(dialog, &ModSelectDialog::modsSelected, this, &ConfigurePerGameAddons::InstallMods);
        dialog->show();
    } else if (!mods.empty()) {
        InstallMods(mods);
    }
}

void ConfigurePerGameAddons::InstallModFolder() {
    const auto path = QtCommon::Frontend::GetExistingDirectory(
        tr("Mod Folder"), QStandardPaths::writableLocation(QStandardPaths::DownloadLocation));
    if (path.isEmpty()) {
        return;
    }

    InstallModPath(path);
}

void ConfigurePerGameAddons::InstallModZip() {
    // TODO(crueter): use GetOpenFileName to allow select multiple ZIPs
    const auto path = QtCommon::Frontend::GetOpenFileName(
        tr("Zipped Mod Location"),
        QStandardPaths::writableLocation(QStandardPaths::DownloadLocation),
        tr("Zipped Archives (*.zip)"));
    if (path.isEmpty()) {
        return;
    }

    const QString extracted = QtCommon::Mod::ExtractMod(path);
    if (!extracted.isEmpty())
        InstallModPath(extracted, QFileInfo(path).baseName());
}

void ConfigurePerGameAddons::AddonDeleteRequested(QList<QModelIndex> selected) {
    QList<QModelIndex> filtered;
    for (const QModelIndex& index : selected) {
        if (!index.data(PATCH_LOCATION).toString().isEmpty())
            filtered << index;
    }

    if (filtered.empty()) {
        QtCommon::Frontend::Critical(tr("Invalid Selection"),
                                     tr("Only mods, cheats, and patches can be deleted.\nTo delete "
                                        "NAND-installed updates, right-click the game in the game "
                                        "list and click Remove -> Remove Installed Update."));
        return;
    }

    QStringList lines{tr("You are about to delete the following installed mods:\n").trimmed()};
    for (const QModelIndex& index : filtered) {
        lines << index.data().toString();
    }
    lines << tr("\nOnce deleted, these can NOT be recovered. Are you 100% sure "
                "you want to delete them?")
                 .trimmed();

    QString text;
    for (const auto& line : lines) {
        text += QStringLiteral("<p style=\"margin-top:%1px; margin-bottom:0\">%2</p>")
                    .arg(text.isEmpty() ? 0 : 7)
                    .arg(line.toHtmlEscaped());
    }
    QMessageBox prompt(QMessageBox::Warning, tr("Delete add-on(s)?"), text,
                       QMessageBox::Yes | QMessageBox::No, this);
    prompt.setTextFormat(Qt::RichText);
    auto* yes = prompt.button(QMessageBox::Yes);
    yes->setProperty("kind", QStringLiteral("destructive"));
    yes->style()->unpolish(yes);
    yes->style()->polish(yes);
    if (prompt.exec() != QMessageBox::Yes)
        return;

    for (const QModelIndex& index : filtered) {
        std::filesystem::remove_all(index.data(PATCH_LOCATION).toString().toStdString());
    }

    QtCommon::Frontend::Success(tr("Successfully deleted"),
                                tr("Successfully deleted all selected mods."));

    item_model->removeRows(0, item_model->rowCount());
    list_items.clear();
    LoadConfiguration();

    UISettings::values.is_game_list_reload_pending.exchange(true);
}

void ConfigurePerGameAddons::showContextMenu(const QPoint& pos) {
    const QModelIndex index = tree_view->indexAt(pos);
    auto selected = tree_view->selectionModel()->selectedRows();
    if (index.isValid() && selected.empty()) {
        QModelIndex idx = item_model->index(index.row(), 0);
        if (idx.isValid())
            selected << idx;
    }

    if (selected.empty())
        return;

    QMenu menu(this);

    QAction* remove = menu.addAction(tr("&Delete"));
    remove->setEnabled(std::any_of(selected.cbegin(), selected.cend(), [](const auto& row) {
        return !row.data(PATCH_LOCATION).toString().isEmpty();
    }));
    connect(remove, &QAction::triggered, this,
            [this, selected]() { AddonDeleteRequested(selected); });

    if (selected.length() == 1) {
        auto loc = selected.at(0).data(PATCH_LOCATION).toString();
        if (QFileInfo::exists(loc)) {
            QAction* open = menu.addAction(tr("&Open in File Manager"));
            connect(open, &QAction::triggered, this,
                    [selected, loc]() { QDesktopServices::openUrl(QUrl::fromLocalFile(loc)); });
        }
    }

    menu.exec(tree_view->viewport()->mapToGlobal(pos));
}

void ConfigurePerGameAddons::changeEvent(QEvent* event) {
    if (event->type() == QEvent::LanguageChange) {
        RetranslateUI();
    }

    QWidget::changeEvent(event);
}

void ConfigurePerGameAddons::RetranslateUI() {
    ui->retranslateUi(this);
}

void ConfigurePerGameAddons::LoadConfiguration() {
    if (file == nullptr) {
        return;
    }

    const FileSys::PatchManager pm{title_id, system.GetFileSystemController(),
                                   system.GetContentProvider()};
    const auto loader = Loader::GetLoader(system, file, title_id);
    if (!loader) {
        return;
    }

    FileSys::VirtualFile update_raw;
    loader->ReadUpdateRaw(update_raw);

    const auto& disabled = Settings::values.disabled_addons[title_id];

    update_items.clear();
    list_items.clear();
    item_model->removeRows(0, item_model->rowCount());

    std::vector<FileSys::Patch> patches = pm.GetPatches(update_raw);

    bool has_enabled_update = false;

    if (loader->GetFileType() == Loader::FileType::NUP) {
        const auto& nup = static_cast<const Loader::AppLoader_NUP&>(*loader);
        if (const auto version = nup.ReadContainerUpdateVersion()) {
            auto* const name = new QStandardItem(tr("Update (NUP)"));
            name->setData(static_cast<int>(FileSys::PatchType::Update), PATCH_TYPE);
            name->setToolTip(tr("This update is part of the NUP and cannot be disabled here."));
            item_model->appendRow({name, new QStandardItem(QString::fromStdString(*version))});
        }
    }

    for (const auto& patch : patches) {
        const auto name = QString::fromStdString(patch.name);

        auto* const first_item = new QStandardItem;
        first_item->setText(name);
        first_item->setCheckable(true);
        first_item->setData(static_cast<int>(patch.type), PATCH_TYPE);
        if (!patch.description.empty()) {
            first_item->setToolTip(QString::fromStdString(patch.description));
        }

        const bool is_external_update = patch.type == FileSys::PatchType::Update &&
                                        patch.source == FileSys::PatchSource::External &&
                                        patch.numeric_version != 0;

        const bool is_mod = patch.type == FileSys::PatchType::Mod;

        if (is_external_update) {
            first_item->setData(static_cast<quint32>(patch.numeric_version), NUMERIC_VERSION);
        } else if (is_mod) {
            first_item->setData(QString::fromStdString(patch.location), PATCH_LOCATION);
        }

        bool patch_disabled = false;
        if (patch.off_by_default) {
            patch_disabled = !patch.enabled;
        } else if (is_external_update) {
            std::string disabled_key = fmt::format("Update@{}", patch.numeric_version);
            patch_disabled =
                std::find(disabled.begin(), disabled.end(), disabled_key) != disabled.end();
        } else {
            patch_disabled =
                std::find(disabled.begin(), disabled.end(), name.toStdString()) != disabled.end();
        }

        bool should_enable = !patch_disabled;

        if (patch.type == FileSys::PatchType::Update) {
            if (should_enable) {
                if (has_enabled_update) {
                    should_enable = false;
                } else {
                    has_enabled_update = true;
                }
            }
            update_items.push_back(first_item);
        }

        const auto check_state = should_enable ? Qt::Checked : Qt::Unchecked;
        first_item->setCheckState(check_state);
        first_item->setData(static_cast<int>(check_state), LOADED_CHECK_STATE);

        list_items.push_back(QList<QStandardItem*>{
            first_item, new QStandardItem{QString::fromStdString(patch.version)}});
        item_model->appendRow(list_items.back());
    }

    tree_view->resizeColumnToContents(1);
}
