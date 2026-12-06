// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <QMouseEvent>
#include <QScrollBar>
#include <QToolTip>

#include "lichii/game/game_card.h"
#include "lichii/game/game_grid.h"
#include "lichii/spotlight/nextendo_live.h"

GameGrid::GameGrid(QWidget* parent, Mode mode_)
    : QListView(parent), m_gameCard(new GameCard(this)), mode(mode_) {
    setItemDelegate(m_gameCard);
    setViewMode(QListView::IconMode);
    setMovement(QListView::Static);
    setResizeMode(QListView::Adjust);
    setUniformItemSizes(true);
    setSelectionMode(QAbstractItemView::SingleSelection);
    setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    if (mode == Mode::Grid) {
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    }
    setEditTriggers(QAbstractItemView::NoEditTriggers);
    setContextMenuPolicy(Qt::CustomContextMenu);
    setFlow(QListView::LeftToRight);
    setWrapping(mode == Mode::Grid);
    setViewportMargins(0, 0, 32, 0);
    setObjectName(mode == Mode::Grid ? QStringLiteral("spotlightGrid")
                                     : QStringLiteral("spotlightCarousel"));
    UpdateIconSize();
    connect(&Spotlight::NextendoLive::Instance(), &Spotlight::NextendoLive::Changed, viewport(),
            qOverload<>(&QWidget::update));
}

void GameGrid::UpdateIconSize() {
    const QSize cell = m_gameCard->UpdateSize(viewport()->size(), mode == Mode::Carousel);
    if (gridSize() != cell) {
        setGridSize(cell);
    }
    viewport()->update();
}

void GameGrid::SetFolderRow(bool shown) {
    m_gameCard->SetFolderRow(shown);
}

QModelIndex GameGrid::indexAt(const QPoint& point) const {
    const QModelIndex index =
        QListView::indexAt(point - QPoint(GameCard::HitShift, GameCard::HitShift));
    return index.isValid() && m_gameCard->HitTest(point, visualRect(index)) ? index : QModelIndex{};
}

// A tile reaches HitShift past the bottom of its cell, so the view scrolls to the tile instead of
// the cell, and lines rows up with the top edge so the row above is not cut off.
void GameGrid::scrollTo(const QModelIndex& index, ScrollHint hint) {
    const int row = gridSize().height();
    if (mode != Mode::Grid || hint != EnsureVisible || !index.isValid() || row <= 0) {
        QListView::scrollTo(index, hint);
        return;
    }
    const QRect cell = rectForIndex(index);
    const int first = rectForIndex(model()->index(0, modelColumn(), rootIndex())).top();
    const int bottom = cell.bottom() + 1 + GameCard::HitShift;
    int offset = verticalOffset();
    if (cell.top() < offset) {
        offset = cell.top();
    } else if (bottom > offset + viewport()->height()) {
        const int needed = bottom - viewport()->height() - first;
        offset = std::min(first + (needed + row - 1) / row * row, cell.top());
    }
    verticalScrollBar()->setValue(offset);
}

void GameGrid::updateGeometries() {
    QListView::updateGeometries();
    if (mode == Mode::Grid) {
        const int reach = contentsSize().height() + GameCard::HitShift - viewport()->height();
        verticalScrollBar()->setRange(0, std::max(0, reach));
    }
}

void GameGrid::setSelection(const QRect& rect, QItemSelectionModel::SelectionFlags command) {
    const QModelIndex index = indexAt(rect.center());
    if (index.isValid()) {
        QListView::setSelection(QRect(visualRect(index).center(), QSize(1, 1)), command);
    }
}

void GameGrid::UpdateEffects(const QModelIndex& index) {
    if (index.isValid()) {
        constexpr int margin = GameCard::EffectMargin;
        viewport()->update(visualRect(index).adjusted(-margin, -margin, margin, margin));
    }
}

void GameGrid::dataChanged(const QModelIndex& top_left, const QModelIndex& bottom_right,
                           const QList<int>& roles) {
    QListView::dataChanged(top_left, bottom_right, roles);
    viewport()->update();
}

void GameGrid::currentChanged(const QModelIndex& current, const QModelIndex& previous) {
    QListView::currentChanged(current, previous);
    UpdateEffects(previous);
    UpdateEffects(current);
}

bool GameGrid::viewportEvent(QEvent* event) {
    switch (event->type()) {
    case QEvent::ToolTip: {
        const auto* help = static_cast<QHelpEvent*>(event);
        const QModelIndex index = indexAt(help->pos());
        const QString tip = index.isValid()
                                ? m_gameCard->ToolTip(help->pos(), visualRect(index), index)
                                : QString{};
        if (tip.isEmpty()) {
            QToolTip::hideText();
        } else {
            QToolTip::showText(help->globalPos(), tip, viewport());
        }
        return true;
    }
    case QEvent::HoverEnter:
    case QEvent::HoverMove:
    case QEvent::HoverLeave:
    case QEvent::Leave: {
        const QModelIndex index =
            event->type() == QEvent::HoverEnter || event->type() == QEvent::HoverMove
                ? indexAt(static_cast<QHoverEvent*>(event)->position().toPoint())
                : QModelIndex{};
        if (index != hovered) {
            UpdateEffects(hovered);
            UpdateEffects(index);
            hovered = index;
        }
        break;
    }
    default:
        break;
    }
    return QListView::viewportEvent(event);
}

void GameGrid::paintEvent(QPaintEvent* event) {
    QPaintEvent reach(event->rect().adjusted(-GameCard::HitShift, -GameCard::HitShift, 0, 0));
    QListView::paintEvent(&reach);
}

void GameGrid::resizeEvent(QResizeEvent* event) {
    QListView::resizeEvent(event);
    UpdateIconSize();
    ClipUnderHeader();
}

void GameGrid::scrollContentsBy(int dx, int dy) {
    QListView::scrollContentsBy(dx, dy);
    ClipUnderHeader();
}

// Once scrolled, tiles stop at the header's bottom edge instead of sliding under its text; at the
// top the first row's glow still reaches up under the header.
void GameGrid::ClipUnderHeader() {
    if (mode != Mode::Grid) {
        return;
    }
    const int top = std::min(verticalOffset(), HeaderOverlap);
    viewport()->setMask(QRegion(0, top, viewport()->width(), viewport()->height() - top));
}

void GameGrid::mousePressEvent(QMouseEvent* event) {
    const auto index = indexAt(event->pos());
    if (event->button() == Qt::LeftButton && index.isValid() &&
        m_gameCard->PlayRect(visualRect(index)).contains(event->pos())) {
        pending_play = index;
    }
    QListView::mousePressEvent(event);
}

void GameGrid::mouseReleaseEvent(QMouseEvent* event) {
    const QModelIndex index = pending_play;
    pending_play = QModelIndex{};
    QListView::mouseReleaseEvent(event);
    if (event->button() == Qt::LeftButton && index.isValid() && index == indexAt(event->pos()) &&
        m_gameCard->PlayRect(visualRect(index)).contains(event->pos())) {
        emit PlayRequested(index);
    }
}
