// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QRect>
#include <QString>

class QModelIndex;
class QPainter;

/// The pill that names the library folder of a game found in more than one folder. It uses the
/// hero's platform pill style: 24 px high, 12 px semibold text, accent fill.
namespace FolderBadge {

inline constexpr int Height = 24;

/// The folder's short name, or empty when the game shows no folder.
QString Name(const QModelIndex& game);

/// The folder's path for the tooltip.
QString ToolTip(const QModelIndex& game);

/// The badge's width for at most max_width: the whole name, an elided name, only the folder icon,
/// or 0 when even the icon does not fit.
int Width(const QString& name, int max_width);

void Paint(QPainter& painter, const QRect& rect, const QString& name);

} // namespace FolderBadge
