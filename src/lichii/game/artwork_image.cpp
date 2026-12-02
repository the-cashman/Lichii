// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/game/artwork_image.h"
#include "lichii/spotlight/theme.h"

#include <algorithm>
#include <QBuffer>
#include <QIcon>
#include <QImageReader>
#include <QPainter>
#include <QPixmapCache>

namespace ArtworkImage {

QImage Decode(const QByteArray& bytes, QSize fit) {
    if (bytes.isEmpty() || bytes.size() > MaxBytes) {
        return {};
    }
    QBuffer buffer;
    buffer.setData(bytes);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer);
    const auto format = reader.format();
    if (format != "png" && format != "jpeg" && format != "bmp" && format != "webp") {
        return {};
    }
    const auto size = reader.size();
    if (size.isEmpty() || size.width() > MaxDimension || size.height() > MaxDimension ||
        qint64{size.width()} * size.height() > MaxPixels) {
        return {};
    }
    if (fit.isValid() && (size.width() > fit.width() || size.height() > fit.height())) {
        reader.setScaledSize(size.scaled(fit, Qt::KeepAspectRatio).expandedTo(QSize{1, 1}));
    }
    return reader.read();
}

QImage SquareIcon(const QImage& source) {
    if (source.isNull()) {
        return {};
    }
    const int side = std::min(source.width(), source.height());
    const int x = (source.width() - side) / 2;
    const int y = (source.height() - side) / (source.height() > source.width() ? 3 : 2);
    QImage image = source.copy(x, y, side, side).convertToFormat(QImage::Format_RGBA8888);
    if (side > MaxIconSize) {
        image = image.scaled(MaxIconSize, MaxIconSize, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }
    return image;
}

namespace {

QRectF IconTarget(QSizeF source, const QRectF& bounds) {
    const QSizeF size = source.scaled(bounds.size(), Qt::KeepAspectRatio);
    return {bounds.center() - QPointF(size.width() / 2, size.height() / 2), size};
}

QImage RoundedIcon(const QImage& source, QSize pixels, qreal radius, qreal ratio) {
    QImage rounded(pixels, QImage::Format_ARGB32_Premultiplied);
    rounded.fill(Qt::transparent);
    {
        QPainter canvas(&rounded);
        canvas.setRenderHint(QPainter::Antialiasing);
        canvas.setPen(Qt::NoPen);
        canvas.setBrush(source.scaled(pixels, Qt::IgnoreAspectRatio, Qt::SmoothTransformation));
        canvas.drawRoundedRect(QRectF(rounded.rect()), radius * ratio, radius * ratio);
    }
    rounded.setDevicePixelRatio(ratio);
    return rounded;
}

} // namespace

void DrawPixmap(QPainter& painter, const QPointF& position, const QPixmap& pixmap) {
    const qreal ratio = pixmap.devicePixelRatio();
    const QTransform world = painter.worldTransform();
    if (ratio != painter.device()->devicePixelRatioF() || world.type() > QTransform::TxTranslate) {
        painter.drawPixmap(position, pixmap);
        return;
    }
    // At a fractional scale a logical position falls between device pixels, and Qt resamples the
    // whole pixmap to get there; snapping to a device pixel copies it instead.
    const QPointF device = world.map(position) * ratio;
    painter.save();
    painter.setTransform(QTransform::fromScale(1 / ratio, 1 / ratio));
    painter.drawPixmap(QRectF(QPointF(qRound(device.x()), qRound(device.y())), pixmap.size()),
                       pixmap, QRectF(QPointF(), pixmap.size()));
    painter.restore();
}

void PaintIcon(QPainter& painter, const QRectF& bounds, const QPixmap& source, qreal radius) {
    if (source.isNull() || bounds.isEmpty()) {
        return;
    }
    const QRectF target = IconTarget(source.size(), bounds);
    const qreal ratio = painter.device()->devicePixelRatioF();
    const QSize pixels = (target.size() * ratio).toSize().expandedTo({1, 1});
    const QString key = QStringLiteral("artwork-icon:%1:%2x%3:%4:%5")
                            .arg(source.cacheKey())
                            .arg(pixels.width())
                            .arg(pixels.height())
                            .arg(radius)
                            .arg(ratio);
    QPixmap rounded;
    if (!QPixmapCache::find(key, &rounded)) {
        rounded = QPixmap::fromImage(RoundedIcon(source.toImage(), pixels, radius, ratio));
        QPixmapCache::insert(key, rounded);
    }
    DrawPixmap(painter, target.topLeft(), rounded);
}

void PaintIcon(QPainter& painter, const QRectF& bounds, const QImage& source, qreal radius) {
    if (source.isNull() || bounds.isEmpty()) {
        return;
    }
    const QRectF target = IconTarget(source.size(), bounds);
    const qreal ratio = painter.device()->devicePixelRatioF();
    const QSize pixels = (target.size() * ratio).toSize().expandedTo({1, 1});
    painter.drawImage(target.topLeft(), RoundedIcon(source, pixels, radius, ratio));
}

void PaintMissingArt(QPainter& painter, const QRectF& bounds, qreal radius) {
    if (bounds.isEmpty()) {
        return;
    }
    using namespace Spotlight;
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    const QRectF tile = bounds.adjusted(0.5, 0.5, -0.5, -0.5);
    painter.setPen(Qt::NoPen);
    painter.setBrush(Color::Panel());
    painter.drawRoundedRect(tile, radius, radius);
    painter.setPen(QPen(Color::StrokeSubtle(), 1));
    painter.setBrush(Color::Fill());
    painter.drawRoundedRect(tile, radius, radius);
    const int glyph = std::max(12, qRound(bounds.height() * 0.3));
    painter.drawPixmap(bounds.center() - QPointF(glyph / 2.0, glyph / 2.0),
                       IconPixmap(u"game-controller", glyph, Color::TextFaint(),
                                  painter.device()->devicePixelRatioF()));
    painter.restore();
}

QIcon Icon(const QPixmap& source, int size, qreal radius) {
    if (source.isNull()) {
        return {};
    }
    QIcon icon;
    for (const qreal ratio : {1.0, 1.5, 2.0}) {
        QPixmap pixmap(qRound(size * ratio), qRound(size * ratio));
        pixmap.setDevicePixelRatio(ratio);
        pixmap.fill(Qt::transparent);
        {
            QPainter painter(&pixmap);
            PaintIcon(painter, QRectF(0, 0, size, size), source, radius);
        }
        icon.addPixmap(pixmap);
    }
    return icon;
}

} // namespace ArtworkImage
