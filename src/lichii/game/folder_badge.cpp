// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cmath>

#include <QCoreApplication>
#include <QDir>
#include <QFontMetrics>
#include <QModelIndex>
#include <QPainter>

#include "lichii/game/folder_badge.h"
#include "lichii/spotlight/theme.h"
#include "qt_common/game_list/game_list_p.h"

namespace FolderBadge {

namespace {

constexpr int Padding = 10;
constexpr int IconSize = 12;
constexpr int IconGap = 5;
constexpr int TextStart = Padding + IconSize + IconGap;

const QFont& BadgeFont() {
    static const QFont font = Spotlight::Font(12, 600);
    return font;
}

} // namespace

QString Name(const QModelIndex& game) {
    return game.siblingAtColumn(0).data(GameListItemPath::LibraryFolderNameRole).toString();
}

QString ToolTip(const QModelIndex& game) {
    const QString folder =
        game.siblingAtColumn(0).data(GameListItemPath::LibraryFolderRole).toString();
    return QCoreApplication::translate("FolderBadge", "Library folder: %1")
        .arg(QDir::toNativeSeparators(folder));
}

int Width(const QString& name, int max_width) {
    const QFontMetricsF metrics(BadgeFont());
    const auto text_width = [&metrics](const QString& text) {
        return static_cast<int>(std::ceil(metrics.horizontalAdvance(text)));
    };
    const int whole = TextStart + text_width(name) + Padding;
    if (whole <= max_width) {
        return whole;
    }
    if (max_width >= TextStart + text_width(name.left(2) + QChar(0x2026)) + Padding) {
        return max_width;
    }
    return max_width >= Height ? Height : 0;
}

void Paint(QPainter& painter, const QRect& rect, const QString& name) {
    if (rect.isEmpty()) {
        return;
    }
    using namespace Spotlight;
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(Color::Accent());
    painter.drawRoundedRect(rect, rect.height() / 2.0, rect.height() / 2.0);
    const bool icon_only = rect.width() <= Height;
    const int icon_x = icon_only ? rect.center().x() - IconSize / 2 + 1 : rect.x() + Padding;
    painter.drawPixmap(
        icon_x, rect.center().y() - IconSize / 2 + 1,
        IconPixmap(u"folder", IconSize, Color::OnAccent(), painter.device()->devicePixelRatioF()));
    if (!icon_only) {
        painter.setFont(BadgeFont());
        painter.setPen(Color::OnAccent());
        const QRect text = rect.adjusted(TextStart, 0, -Padding, 0);
        painter.drawText(text, Qt::AlignVCenter | Qt::AlignLeft,
                         QFontMetricsF(BadgeFont()).elidedText(name, Qt::ElideRight, text.width()));
    }
    painter.restore();
}

} // namespace FolderBadge
