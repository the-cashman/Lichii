// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/configuration/steamgriddb_match_dialog.h"

#include <atomic>
#include <chrono>
#include <memory>

#include <QDialogButtonBox>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>

#include "lichii/spotlight/dialog.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"
#include "lichii/util/steamgriddb.h"
#include "qt_common/config/uisettings.h"

namespace SteamGridDb {
namespace {

struct SearchResult {
    Status status{Status::NetworkError};
    std::vector<Match> matches;
};

QString MatchLabel(const Match& match) {
    QString text = QString::fromStdString(match.name);
    if (match.year > 0) {
        text = QObject::tr("%1 (%2)").arg(text).arg(match.year);
    }
    if (match.verified) {
        text = QObject::tr("%1, verified").arg(text);
    }
    return text;
}

} // namespace

int ChooseGame(QWidget* parent, const QString& title, int chosen_id) {
    Spotlight::Dialog dialog(parent);
    dialog.setWindowTitle(QObject::tr("Choose the SteamGridDB Game"));
    dialog.SetSubtitle(QObject::tr("Pick the game %1 takes its banner from. Your choice stays "
                                   "until you go back to the automatic match.")
                           .arg(title));
    dialog.SetIcon(u"magnifying-glass", Spotlight::Color::Accent());
    auto* layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(12);

    auto* search_row = new QHBoxLayout;
    search_row->setSpacing(8);
    auto* term = new QLineEdit(title, &dialog);
    term->setPlaceholderText(QObject::tr("Game name"));
    term->setFixedHeight(40);
    term->setFont(Spotlight::Font(14, 500));
    auto* search = new QPushButton(QObject::tr("Search"), &dialog);
    search->setFixedHeight(40);
    search_row->addWidget(term, 1);
    search_row->addWidget(search);
    layout->addLayout(search_row);

    auto* status = new QLabel(&dialog);
    status->setFont(Spotlight::Font(12, 400));
    Spotlight::SetTextColor(status, Spotlight::Color::TextMuted());
    status->setWordWrap(true);
    layout->addWidget(status);

    auto* list = new QListWidget(&dialog);
    list->setSelectionMode(QAbstractItemView::SingleSelection);
    list->setFont(Spotlight::Font(13, 500));
    layout->addWidget(list, 1);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    auto* automatic =
        buttons->addButton(QObject::tr("Use the automatic match"), QDialogButtonBox::ResetRole);
    automatic->setEnabled(chosen_id > 0);
    auto* ok = buttons->button(QDialogButtonBox::Ok);
    ok->setEnabled(false);
    layout->addWidget(buttons);

    int result = -1;
    auto cancel = std::make_shared<std::atomic_bool>(false);
    QFutureWatcher<SearchResult> watcher;
    const auto run = [&] {
        const std::string text = SearchTerm(term->text().toStdString());
        if (text.empty() || watcher.isRunning()) {
            return;
        }
        list->clear();
        ok->setEnabled(false);
        search->setEnabled(false);
        status->setText(QObject::tr("Searching…"));
        watcher.setFuture(QtConcurrent::run(
            [text, key = UISettings::values.steamgriddb_api_key.GetValue(), cancel] {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{15};
                const auto response = Get(AutocompletePath(text), key, deadline, *cancel);
                SearchResult out{response.status, {}};
                if (response.status == Status::Ok) {
                    out.matches = ParseSearch(response.body);
                }
                return out;
            }));
    };
    QObject::connect(&watcher, &QFutureWatcher<SearchResult>::finished, &dialog, [&] {
        search->setEnabled(true);
        const SearchResult found = watcher.result();
        if (found.status != Status::Ok && found.status != Status::NotFound) {
            status->setText(found.status == Status::RateLimited || found.status == Status::Timeout
                                ? QObject::tr("SteamGridDB is busy. Try again in a minute.")
                                : QObject::tr("SteamGridDB could not be reached."));
            return;
        }
        if (found.matches.empty()) {
            status->setText(QObject::tr("No games found. Try another name."));
            return;
        }
        status->setText(QObject::tr("%n game(s) found", nullptr,
                                    static_cast<int>(found.matches.size())));
        for (const Match& match : found.matches) {
            auto* item = new QListWidgetItem(MatchLabel(match), list);
            item->setData(Qt::UserRole, match.id);
            if (match.id == chosen_id) {
                list->setCurrentItem(item);
            }
        }
    });
    QObject::connect(search, &QPushButton::clicked, &dialog, run);
    QObject::connect(term, &QLineEdit::returnPressed, &dialog, run);
    QObject::connect(list, &QListWidget::currentItemChanged, &dialog,
                     [ok](QListWidgetItem* item) { ok->setEnabled(item != nullptr); });
    QObject::connect(list, &QListWidget::itemDoubleClicked, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QObject::connect(automatic, &QPushButton::clicked, &dialog, [&] {
        result = 0;
        dialog.done(QDialog::Rejected);
    });
    dialog.resize(520, 420);
    run();
    const int code = dialog.exec();
    // The search holds no reference to the dialog, so it is left to stop on its own.
    *cancel = true;
    if (code == QDialog::Accepted && list->currentItem() != nullptr) {
        return list->currentItem()->data(Qt::UserRole).toInt();
    }
    return result;
}

} // namespace SteamGridDb
