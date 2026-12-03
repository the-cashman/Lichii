// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QStyledItemDelegate>

#include "common/common_types.h"

class GameCard : public QStyledItemDelegate {
    Q_OBJECT
public:
    explicit GameCard(QObject* parent = nullptr);

    static constexpr int GlowBlur = 32;
    /// Where a tile starts in its cell, leaving the first row and column room for the glow. A tile
    /// reaches up to HitShift past its cell's right and bottom edges.
    static constexpr int TileOffset = 36;
    static constexpr int HitShift = 20;
    /// How far the glow and the hover shadow reach outside a cell.
    static constexpr int EffectMargin = 48 + TileOffset;

    void paint(QPainter* painter, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override;

    QRect CardRect(const QRect& cell) const;
    QRect PlayRect(const QRect& cell) const;
    bool HitTest(const QPoint& point, const QRect& cell) const;
    /// The Nextendo player pill in the tile's top-right corner; empty when it shows none.
    QRect OnlineBadgeRect(const QRect& tile, u64 program_id, bool favorite) const;
    /// The library folder badge: on the artwork of large tiles, in a row below smaller ones. Empty
    /// when the game shows no folder or the badge does not fit.
    QRect FolderBadgeRect(const QRect& cell, const QModelIndex& index, bool hover) const;
    QString ToolTip(const QPoint& point, const QRect& cell, const QModelIndex& index) const;
    /// Whether any game shows its library folder, so tiles too small for the badge on their
    /// artwork keep a row for it.
    void SetFolderRow(bool shown);
    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override;
    QSize UpdateSize(QSize available, bool carousel);

private:
    /// The smallest artwork that shows the folder badge on itself.
    static constexpr int BadgeOnArt = 96;
    static constexpr int BadgeRow = 30;
    /// The narrowest cell with a badge row, so a short folder name fits under a small tile.
    static constexpr int BadgeCell = 124;

    bool BadgeBelow() const;
    int ContentHeight() const;

    QSize cell_size;
    int tile_size = 0;
    int icon_size = 0;
    bool show_name = false;
    bool folder_row = false;
};
