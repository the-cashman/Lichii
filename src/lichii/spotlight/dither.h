// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <QColor>
#include <QImage>
#include <QList>
#include <QTimer>

class QPainter;
class QWidget;

namespace Spotlight {

/// Rounds a 16-bit per channel image (QImage::Format_RGBX64) to Format_RGB32 with a 4x4 ordered
/// dither, so gradients across large dark areas show no bands on 8-bit displays.
QImage Dither(const QImage& image);

/// Runs `paint` at 16 bits per channel, in device-independent pixels at `ratio`, and dithers the
/// result. The image carries `ratio`.
QImage PaintDithered(QSize pixels, qreal ratio, const std::function<void(QPainter&)>& paint);

/// A widget's dithered backdrop. It is painted again at once when the widget's scale or the colours
/// it is painted with change. While the widget is being resized, the last one is stretched over
/// it, and it is painted again once the size has held for SettleDelay.
class DitheredBackdrop {
public:
    static constexpr int SettleDelay = 150;

    explicit DitheredBackdrop(QWidget* widget);

    void Draw(QPainter& painter, const QList<QColor>& colors,
              const std::function<void(QPainter&)>& paint);

private:
    QWidget* widget;
    QTimer settle;
    QImage image;
    QList<QColor> painted_colors;
    QSize pending_pixels;
};

} // namespace Spotlight
