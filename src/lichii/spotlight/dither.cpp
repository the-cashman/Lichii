// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QColor>
#include <QPainter>
#include <QWidget>

#include "common/common_types.h"
#include "lichii/spotlight/dither.h"

namespace Spotlight {

QImage Dither(const QImage& image) {
    // Spread 16-bit channel rounding across a small tile instead of making bands. Each bias is a
    // threshold within one 8-bit step of 257 16-bit levels.
    constexpr u32 bayer[4][4] = {
        {0, 8, 2, 10},
        {12, 4, 14, 6},
        {3, 11, 1, 9},
        {15, 7, 13, 5},
    };
    // (value * 65281) >> 24 is value / 257 for every value up to 65535 plus the largest bias.
    const auto to8 = [](u32 value) { return (value * 65281) >> 24; };
    QImage result(image.size(), QImage::Format_RGB32);
    const int width = result.width();
    for (int y = 0; y < result.height(); ++y) {
        const u16* source = reinterpret_cast<const u16*>(image.constScanLine(y));
        u32* target = reinterpret_cast<u32*>(result.scanLine(y));
        const u32* row = bayer[y & 3];
        for (int x = 0; x < width; ++x) {
            const u32 bias = row[x & 3] * 16 + 8;
            const u16* pixel = source + x * 4;
            target[x] = 0xff000000 | to8(pixel[0] + bias) << 16 | to8(pixel[1] + bias) << 8 |
                        to8(pixel[2] + bias);
        }
    }
    return result;
}

QImage PaintDithered(QSize pixels, qreal ratio, const std::function<void(QPainter&)>& paint) {
    QImage composite(pixels, QImage::Format_RGBX64);
    if (composite.isNull()) {
        return {};
    }
    composite.setDevicePixelRatio(ratio);
    composite.fill(Qt::black);
    {
        QPainter painter(&composite);
        paint(painter);
    }
    QImage result = Dither(composite);
    result.setDevicePixelRatio(ratio);
    return result;
}

DitheredBackdrop::DitheredBackdrop(QWidget* widget_) : widget(widget_) {
    settle.setSingleShot(true);
    settle.setInterval(SettleDelay);
    settle.callOnTimeout(widget, qOverload<>(&QWidget::update));
}

void DitheredBackdrop::Draw(QPainter& painter, const QList<QColor>& colors,
                            const std::function<void(QPainter&)>& paint) {
    const qreal ratio = widget->devicePixelRatioF();
    const QSize pixels = widget->size() * ratio;
    const bool look_changed =
        image.isNull() || image.devicePixelRatio() != ratio || painted_colors != colors;
    if (!look_changed && image.size() != pixels) {
        if (pixels != pending_pixels) {
            pending_pixels = pixels;
            settle.start();
        }
        if (settle.isActive()) {
            painter.drawImage(widget->rect(), image);
            return;
        }
    }
    if (look_changed || image.size() != pixels) {
        settle.stop();
        image = PaintDithered(pixels, ratio, paint);
        painted_colors = colors;
    }
    pending_pixels = pixels;
    painter.drawImage(QPointF{}, image);
}

} // namespace Spotlight
