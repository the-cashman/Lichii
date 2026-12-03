// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QColor>
#include <QFont>
#include <QIcon>
#include <QPixmap>
#include <QStringView>

class QPainter;

// Design tokens and assets of the Spotlight launcher (Paper: Lichii Launcher Redesign, 02 · Spotlight).
// The painter and the stylesheet share these colors.
namespace Spotlight {

inline constexpr auto DarkTheme = "lichii";
inline constexpr auto LightTheme = "lichii_light";

bool IsLight();
void SetLight(bool light);

/// How far the background surfaces move away from the look's black or white: below 0 deeper,
/// 0 the design's own, up to 100 a dark grey (Dark) or a soft grey (Light).
inline constexpr int MinBackgroundTone = -25;
inline constexpr int MaxBackgroundTone = 100;
int BackgroundTone();
void SetBackgroundTone(int tone);

QString CssColor(const QColor& color);
QString ResolveStyleSheet(QString sheet);

namespace Color {
using Source = QColor (*)();
inline QColor Pick(QRgb dark, QRgb light) { return QColor::fromRgb(IsLight() ? light : dark); }
/// A background surface, moved by the background tone so the surfaces keep their steps.
QColor Surface(QRgb dark, QRgb light);
inline QColor WithAlpha(QColor color, int alpha) {
    color.setAlpha(alpha);
    return color;
}
inline QColor Window() { return Surface(0x0b0c10, 0xf6f4f8); }
inline QColor WindowBottom() { return Surface(0x0d0e14, 0xf6f4f8); }
inline QColor Scrim() { return Surface(0x090a10, 0xf6f4f8); }
inline QColor Panel() { return Surface(0x12131a, 0xfdfbfe); }
inline QColor PanelDeep() { return Surface(0x0f1016, 0xefecf3); }
inline QColor DialogSolid() { return Surface(0x15161e, 0xfdfbfe); }
inline QColor Dialog() { return WithAlpha(Surface(0x141620, 0xfdfbfe), IsLight() ? 0xff : 0xf2); }
inline QColor MenuSurface() { return Surface(0x181a24, 0xfdfbfe); }
inline QColor MenuPanel() { return WithAlpha(MenuSurface(), 0xfa); }
inline QColor Popover() { return Dialog(); }
inline QColor Menu() { return WithAlpha(Surface(0x0e0f14, 0xfdfbfe), 0xf0); }
inline QColor Text() { return Pick(0xffffff, 0x211d29); }
inline QColor Ink(int dark_alpha, int light_alpha = -1) {
    return WithAlpha(Text(), IsLight() && light_alpha >= 0 ? light_alpha : dark_alpha);
}
/// Text ink, made stronger as the background tone lifts the surfaces so it stays readable.
QColor TextInk(int dark_alpha, int light_alpha);
inline QColor MenuInk() { return Pick(0xf2f3f7, 0x211d29); }
inline QColor TextSoft() { return TextInk(0xb8, 0xd4); }
inline QColor TextSecondary() { return TextInk(0x9e, 0xbf); }
inline QColor TextMuted() { return TextInk(0x8c, 0xa3); }
inline QColor TextFaint() { return TextInk(0x73, 0x91); }
inline QColor TextDisabled() { return Ink(0x5c, 0x70); }
inline QColor InverseInk() { return Pick(0x191a22, 0xffffff); }
inline QColor InverseHover() { return Pick(0xf2f3f7, 0x3c3547); }
inline QColor SwitchKnob() { return QColor(0xff, 0xff, 0xff); }
inline QColor Accent() { return Pick(0xff6b95, 0xa61e53); }
inline QColor AccentSoft() { return WithAlpha(Accent(), 0x24); }
inline QColor AccentLight() { return Pick(0xff8fae, 0x97234c); }
inline QColor OnAccent() { return Pick(0x2a0a14, 0xffffff); }
inline QColor RowHover() { return Ink(0x1a); }
inline QColor Control() { return Ink(0x1f, 0x13); }
inline QColor ControlHover() { return Ink(0x2e, 0x25); }
inline QColor Fill() { return Ink(0x14); }
inline QColor FillFaint() { return Ink(0x0d); }
inline QColor SegmentFrame() { return Ink(0x0f); }
inline QColor Stroke() { return Ink(0x2e, 0x3a); }
inline QColor StrokeSubtle() { return Ink(0x14, 0x20); }
inline QColor Divider() { return Ink(0x12, 0x22); }
inline QColor Field() { return Ink(0x0f); }
inline QColor MenuStroke() { return Ink(0x1f, 0x30); }
inline QColor Success() { return Pick(0x7ee2a8, 0x176c46); }
inline QColor Warning() { return Pick(0xffd37a, 0x795307); }
inline QColor Info() { return Pick(0x8fb5ff, 0x2858a7); }
inline QColor Purple() { return Pick(0xc9b3ff, 0x673da3); }
inline QColor SettingsTop() { return Surface(0x0f1420, 0xf3eef8); }
inline QColor SettingsBottom() { return Surface(0x171619, 0xf9f6fa); }
inline QColor SettingsSidebar() { return Surface(0x202125, 0xefebf2); }
inline QColor SettingsSidebarBottom() { return Surface(0x1e1b1f, 0xe9e4ef); }
inline QColor Destructive() { return Pick(0xff8fae, 0x9a2543); }
inline QColor DestructiveText() { return Pick(0xffc2d2, 0x85213c); }
inline QColor WarningText() { return Pick(0xffe7b3, 0x644708); }
inline QColor ControllerBody() { return Pick(0x343745, 0xdad3e0); }
inline QColor ControllerButton() { return Pick(0x262833, 0xc5bccd); }
inline QColor ControllerButtonDeep() { return Pick(0x1c1e27, 0xb5a9c0); }
inline QColor ControllerSlider() { return Pick(0x444756, 0xc1b8ca); }
inline QColor ControllerSliderArrow() { return Pick(0x0f1016, 0x2f2739); }
inline QColor CloseHover() { return Pick(0xe5484d, 0xa62c35); }
inline QColor OnClose() { return QColor(0xff, 0xff, 0xff); }
inline QColor Hud() { return WithAlpha(Pick(0x08090d, 0xfdfbfe), IsLight() ? 0xee : 0xb8); }
inline QColor HudSolid() { return WithAlpha(Pick(0x08090d, 0xfdfbfe), IsLight() ? 0xf5 : 0xdb); }
inline QColor DialogScrim() { return QColor(0x07, 0x08, 0x0b, IsLight() ? 0x66 : 0xb8); }
inline QColor Shadow() { return QColor(0, 0, 0, IsLight() ? 0x40 : 0x73); }
/// The edge of a frameless window, as faint as the Windows 11 border.
inline QColor WindowOutline() {
    return IsLight() ? QColor(0, 0, 0, 0x29) : QColor(0xff, 0xff, 0xff, 0x2e);
}
QColor FriendAvatar(quint64 seed);
} // namespace Color

// Surface levels, back to front, as Paper stacks them:
//   Window          #0b0c10  the window and page backgrounds
//   PanelDeep       #0f1016  side bars and footers
//   Panel           #12131a  raised panels, tooltips
//   FillFaint + StrokeSubtle  cards and group boxes (5% white, 8% stroke)
//   Fill            8% white  controls, icon tiles, rows
//   Control + Stroke 12% white, 18% stroke: outlined controls (combo boxes, secondary buttons)
//   DialogSolid / MenuPanel   floating cards and menus over everything, dialogs over DialogScrim
// Each level's radius comes from Radius below.
namespace Radius {
inline constexpr int Track = 3;   // 6 px progress tracks and scroll bar handles
inline constexpr int KeyCap = 7;  // 24 px chips, key caps and check boxes
inline constexpr int Small = 10;  // 36 px menu and list rows, tooltips
inline constexpr int Field = 12;  // multi-line fields, compact 34 px chips
inline constexpr int Row = 13;    // 40-44 px rows and icon tiles
inline constexpr int Tile = 14;   // library tiles, 56 px rows, windows
inline constexpr int Panel = 16;  // menus, popovers, HUD panels, focused card rows
inline constexpr int Inset = 18;  // panels inside a dialog card
inline constexpr int Card = 20;   // settings cards and group boxes
inline constexpr int Dialog = 22; // dialog cards and message boxes
/// Buttons, fields and segmented controls are pills: half their height.
constexpr qreal Pill(qreal height) {
    return height / 2;
}
} // namespace Radius

/// Registers the bundled Lexend and Cal Sans faces. Call once before any widget is created.
void LoadFonts();

/// Lexend, the interface face. Sizes are in pixels, as in the design.
QFont Font(int pixel_size, int weight = 500);

/// Cal Sans, the display face for the wordmark and page titles.
QFont DisplayFont(int pixel_size);

/// A Phosphor icon from :/spotlight/icons, tinted with color, at size device-independent pixels.
/// Names are Phosphor's, such as "gear-six" or "play-fill".
QPixmap IconPixmap(QStringView name, int size, const QColor& color, qreal device_pixel_ratio);

/// The same icon for actions and buttons, with a dimmed variant for the disabled state.
QIcon Icon(QStringView name, Color::Source color = Color::Text, int size = 20);
QIcon Icon(QStringView name, const QColor& color, int size = 20);

QPixmap TintPixmap(QPixmap pixmap, const QColor& color);
void PaintWholeIcon(QPainter& painter, const QRectF& rect, const QPixmap& icon, qreal radius);

} // namespace Spotlight
