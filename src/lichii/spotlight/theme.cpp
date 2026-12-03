// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include "lichii/spotlight/theme.h"

#include <QFontDatabase>
#include <QGuiApplication>
#include <QHash>
#include <QIconEngine>
#include <QPainter>
#include <QPainterPath>
#include <QPixmapCache>
#include <QRegularExpression>

namespace Spotlight {

namespace {
bool light_theme = false;
int background_tone = 0;

// At the highest tone Dark lifts its surfaces by 32 levels (#0b0c10 to #2b2c30) and Light lowers
// them by 24 (#f6f4f8 to #dedce0); text ink closes 35% of its gap to full strength there.
constexpr int DarkLift = 32;
constexpr int LightLift = 24;
constexpr qreal TextInkBoost = 0.35;
} // namespace

bool IsLight() {
    return light_theme;
}

void SetLight(bool light) {
    light_theme = light;
}

int BackgroundTone() {
    return background_tone;
}

void SetBackgroundTone(int tone) {
    background_tone = std::clamp(tone, MinBackgroundTone, MaxBackgroundTone);
}

QColor Color::Surface(QRgb dark, QRgb light) {
    QColor color = Pick(dark, light);
    const int lift = qRound(background_tone * (IsLight() ? -LightLift : DarkLift) / 100.0);
    if (lift == 0) {
        return color;
    }
    const auto move = [lift](int channel) { return std::clamp(channel + lift, 0, 255); };
    return QColor(move(color.red()), move(color.green()), move(color.blue()));
}

QColor Color::TextInk(int dark_alpha, int light_alpha) {
    const int alpha = IsLight() ? light_alpha : dark_alpha;
    const qreal boost = TextInkBoost * std::max(background_tone, 0) / MaxBackgroundTone;
    return WithAlpha(Text(), alpha + qRound((255 - alpha) * boost));
}

QColor Color::FriendAvatar(quint64 seed) {
    static constexpr std::pair<QRgb, QRgb> colors[]{
        {0xb9e8cf, 0x39926a}, {0xffe2a8, 0xb68025}, {0xc9d8ff, 0x5479b9},
        {0xffc9d9, 0xb95376}, {0xe3ccff, 0x8057b7},
    };
    const auto [dark, light] = colors[seed % std::size(colors)];
    return Pick(dark, light);
}

QString CssColor(const QColor& color) {
    return QStringLiteral("rgba(%1,%2,%3,%4)")
        .arg(color.red()).arg(color.green()).arg(color.blue()).arg(color.alpha());
}

QString ResolveStyleSheet(QString sheet) {
    using namespace Color;
    const std::pair<const char*, QColor> colors[]{
        {"window", Window()}, {"panel", Panel()}, {"panelDeep", PanelDeep()},
        {"menu", MenuSurface()}, {"menuStroke", MenuStroke()},
        {"text", Text()}, {"textSoft", TextSoft()}, {"textSecondary", TextSecondary()},
        {"textMuted", TextMuted()}, {"textFaint", TextFaint()}, {"textDisabled", TextDisabled()},
        {"fill", Fill()}, {"fillFaint", FillFaint()}, {"stroke", Stroke()},
        {"strokeSubtle", StrokeSubtle()}, {"divider", Divider()},
        {"control", Control()}, {"controlHover", ControlHover()}, {"field", Field()},
        {"rowHover", RowHover()}, {"accent", Accent()}, {"accentSoft", AccentSoft()},
        {"accentLight", AccentLight()}, {"onAccent", OnAccent()}, {"destructive", Destructive()},
        {"ink", Text()}, {"warning", Warning()}, {"warningText", WarningText()},
        {"info", Info()}, {"success", Success()},
        {"primaryHover", Pick(0xff5c7a, 0x8a1945)}, {"primaryDown", Pick(0xff7d95, 0x74143a)},
        {"progressFill", Pick(0xff6b95, 0xf3b9cd)}, {"disabledThumb", Pick(0x6b6d73, 0x9d97a5)},
        {"inputSection", Surface(0x232629, 0xece8ef)},
        {"inputSectionRaised", Surface(0x31363b, 0xe2dde6)},
        {"inputStroke", Pick(0x76797c, 0x7b7381)},
        {"inputStrokeSubtle", Pick(0x54575b, 0x9a92a1)},
        {"recordingStroke", Pick(0x929192, 0x6e6577)},
        {"appletWindow", Pick(0x292929, 0xf7f4f8)},
        {"appletPanel", Pick(0x474547, 0xf0ecf2)},
        {"appletScroll", Pick(0x2a2929, 0xe2dce7)},
        {"appletText", Pick(0xf0f0f0, 0x211d29)},
        {"appletSecondary", Pick(0xcccccc, 0x53495d)},
        {"appletAccent", Pick(0x01fdc9, 0x176c56)},
        {"appletOnAccent", Pick(0x000000, 0xffffff)},
        {"appletHover", Pick(0x3a3d42, 0xe6e0e9)},
        {"appletFocus", Pick(0x38bde1, 0x267087)},
        {"appletDown", Pick(0x969696, 0xddd6e1)},
        {"appletKey", Pick(0x504f50, 0xfaf8fb)},
        {"appletKeyRaised", Pick(0x5f5e5f, 0xe9e4ec)},
        {"appletInverse", Pick(0x2c2c2c, 0x211d29)},
        {"appletDisabled", Pick(0x909090, 0x786e80)},
        {"cyan", Pick(0x22d3ee, 0x006a79)}, {"lime", Pick(0xa3d95e, 0x4e661d)},
        {"orange", Pick(0xff8a4c, 0x983a19)}, {"magenta", Pick(0xe879f9, 0x8c3478)},
        {"gpu", Pick(0xf5b942, 0x795307)}, {"dock", Pick(0x60a5fa, 0x2858a7)},
        {"filter", Pick(0xa78bfa, 0x673da3)}, {"recording", Pick(0x39ff14, 0x267510)},
    };
    sheet.replace(QStringLiteral("@asset@"), IsLight() ? QStringLiteral("_light") : QString{});
    sheet.replace(QStringLiteral("@appletAsset@"), IsLight() ? QString{} : QStringLiteral("_dark"));
    static const QRegularExpression pattern(QStringLiteral("@([a-zA-Z]+)(\\d+)?@"));
    auto matches = pattern.globalMatch(sheet);
    QString resolved;
    resolved.reserve(sheet.size());
    qsizetype offset = 0;
    while (matches.hasNext()) {
        const auto match = matches.next();
        const auto entry = std::ranges::find_if(colors, [&match](const auto& candidate) {
            return match.capturedView(1) == QLatin1String(candidate.first);
        });
        if (entry != std::end(colors)) {
            resolved += QStringView(sheet).mid(offset, match.capturedStart() - offset);
            const auto alpha = match.capturedView(2);
            resolved += CssColor(alpha.isEmpty() ? entry->second
                                                : WithAlpha(entry->second, alpha.toInt()));
            offset = match.capturedEnd();
        }
    }
    resolved += QStringView(sheet).mid(offset);
    return resolved;
}

void LoadFonts() {
    for (const char* face : {"Lexend-Regular", "Lexend-Medium", "Lexend-SemiBold", "Lexend-Bold",
                             "CalSans-Regular"}) {
        QFontDatabase::addApplicationFont(QStringLiteral(":/spotlight/fonts/%1.ttf").arg(QLatin1String(face)));
    }
}

QFont Font(int pixel_size, int weight) {
    QFont font(QStringLiteral("Lexend"));
    font.setPixelSize(pixel_size);
    font.setWeight(QFont::Weight(weight));
    font.setHintingPreference(QFont::PreferNoHinting);
    return font;
}

QFont DisplayFont(int pixel_size) {
    QFont font(QStringLiteral("Cal Sans"));
    font.setPixelSize(pixel_size);
    font.setHintingPreference(QFont::PreferNoHinting);
    return font;
}

QPixmap IconPixmap(QStringView name, int size, const QColor& color, qreal device_pixel_ratio) {
    const QString cache_key = QStringLiteral("spotlight-icon:%1:%2:%3:%4")
                                  .arg(name)
                                  .arg(size)
                                  .arg(color.rgba(), 0, 16)
                                  .arg(device_pixel_ratio);
    if (QPixmap cached; QPixmapCache::find(cache_key, &cached)) {
        return cached;
    }
    static QHash<QString, QImage> masks;
    const QString key = name.toString();
    auto it = masks.find(key);
    if (it == masks.end()) {
        it = masks.insert(key, QImage(QStringLiteral(":/spotlight/icons/%1.png").arg(key))
                                   .convertToFormat(QImage::Format_ARGB32_Premultiplied));
    }
    const int pixels = qMax(1, qRound(size * device_pixel_ratio));
    QImage image = it->isNull() ? QImage(pixels, pixels, QImage::Format_ARGB32_Premultiplied)
                                : it->scaled(pixels, pixels, Qt::IgnoreAspectRatio,
                                             Qt::SmoothTransformation);
    if (it->isNull()) {
        image.fill(Qt::transparent);
    }
    {
        QPainter painter(&image);
        painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
        painter.fillRect(image.rect(), color);
    }
    QPixmap pixmap = QPixmap::fromImage(std::move(image));
    pixmap.setDevicePixelRatio(device_pixel_ratio);
    QPixmapCache::insert(cache_key, pixmap);
    return pixmap;
}

QIcon Icon(QStringView name, const QColor& color, int size) {
    QColor disabled = color;
    disabled.setAlphaF(color.alphaF() * 0.35f);
    QIcon icon;
    for (const qreal ratio : {1.0, 1.5, 2.0}) {
        icon.addPixmap(IconPixmap(name, size, color, ratio), QIcon::Normal);
        icon.addPixmap(IconPixmap(name, size, color, ratio), QIcon::Active);
        icon.addPixmap(IconPixmap(name, size, color, ratio), QIcon::Selected);
        icon.addPixmap(IconPixmap(name, size, disabled, ratio), QIcon::Disabled);
    }
    return icon;
}

namespace {
class ThemedIcon final : public QIconEngine {
public:
    ThemedIcon(QString name_, Color::Source color_, int size_)
        : name(std::move(name_)), color(color_), size(size_) {}

    QIconEngine* clone() const override {
        return new ThemedIcon(name, color, size);
    }

    QPixmap scaledPixmap(const QSize& target, QIcon::Mode mode, QIcon::State,
                         qreal scale) override {
        QColor tint = color();
        if (mode == QIcon::Disabled) {
            tint.setAlphaF(tint.alphaF() * 0.35f);
        }
#if QT_VERSION < QT_VERSION_CHECK(6, 8, 0)
        const int side = qRound(std::min(target.width(), target.height()) / scale);
#else
        const int side = std::min(target.width(), target.height());
#endif
        return IconPixmap(name, std::clamp(side, 1, size), tint, scale);
    }

    QPixmap pixmap(const QSize& target, QIcon::Mode mode, QIcon::State state) override {
        return scaledPixmap(target, mode, state, 1);
    }

    void paint(QPainter* painter, const QRect& rect, QIcon::Mode mode,
               QIcon::State state) override {
        const qreal scale = painter->device()->devicePixelRatioF();
        QSize target = rect.size();
#if QT_VERSION < QT_VERSION_CHECK(6, 8, 0)
        target *= scale;
#endif
        const auto image = scaledPixmap(target, mode, state, scale);
        const QSizeF extent = image.deviceIndependentSize();
        painter->drawPixmap(QRectF(rect).center() - QPointF(extent.width(), extent.height()) / 2,
                            image);
    }

private:
    QString name;
    Color::Source color;
    int size;
};
} // namespace

QIcon Icon(QStringView name, Color::Source color, int size) {
    return QIcon(new ThemedIcon(name.toString(), color, size));
}

QPixmap TintPixmap(QPixmap pixmap, const QColor& color) {
    if (!pixmap.isNull()) {
        QPainter painter(&pixmap);
        painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
        painter.fillRect(QRectF({}, pixmap.deviceIndependentSize()), color);
    }
    return pixmap;
}

void PaintWholeIcon(QPainter& painter, const QRectF& rect, const QPixmap& icon, qreal radius) {
    painter.save();
    QPainterPath clip;
    clip.addRoundedRect(rect, radius, radius);
    painter.setClipPath(clip, Qt::IntersectClip);
    painter.fillRect(rect, Color::Panel());
    if (icon.isNull()) {
        const int size = qRound(rect.width() / 2);
        painter.drawPixmap(rect.center() - QPointF{size / 2.0, size / 2.0},
                           IconPixmap(u"game-controller", size, Color::TextMuted(),
                                      painter.device()->devicePixelRatioF()));
    } else {
        QSizeF size = icon.deviceIndependentSize();
        size.scale(rect.size(), Qt::KeepAspectRatio);
        painter.drawPixmap(
            QRectF{rect.center() - QPointF{size.width() / 2, size.height() / 2}, size}, icon,
            QRectF{icon.rect()});
    }
    painter.restore();
}

} // namespace Spotlight
