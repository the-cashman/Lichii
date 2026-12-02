// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QImage>

class QIcon;
class QPainter;
class QPixmap;
class QPointF;

namespace ArtworkImage {

inline constexpr qint64 MaxBytes = 8 * 1024 * 1024;
inline constexpr qint64 MaxPixels = 16 * 1024 * 1024;
inline constexpr int MaxDimension = 8192;
inline constexpr int MaxIconSize = 1024;

QImage Decode(const QByteArray& bytes, QSize fit = {});
QImage SquareIcon(const QImage& source);
/// Draws a pixmap rendered at the painter's scale pixel for pixel, at the nearest device pixel.
void DrawPixmap(QPainter& painter, const QPointF& position, const QPixmap& pixmap);
void PaintIcon(QPainter& painter, const QRectF& bounds, const QPixmap& source, qreal radius);
/// The same without the pixmap cache, for painting off the GUI thread.
void PaintIcon(QPainter& painter, const QRectF& bounds, const QImage& source, qreal radius);
void PaintMissingArt(QPainter& painter, const QRectF& bounds, qreal radius);
QIcon Icon(const QPixmap& source, int size, qreal radius);

} // namespace ArtworkImage
