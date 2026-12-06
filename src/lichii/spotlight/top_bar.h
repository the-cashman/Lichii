// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QWidget>

#ifdef Q_OS_WIN
#include <QPointer>
#endif

#include "lichii/game/common.h"

class QAction;
class GameListSearchField;
class QLabel;
class QHBoxLayout;
class QMenu;

namespace Spotlight {

class SegmentedControl;

#ifdef Q_OS_MACOS
inline constexpr bool HiddenMenuBar = false;
#else
/// The main window's menu bar stays hidden until Alt or the pin in the More menu shows it, and the
/// running game's menus sit in RunningTitleBar.
inline constexpr bool HiddenMenuBar = true;
#endif

/// Whether windows draw their own title bar, window controls and resize edges instead of the
/// system's. Off on macOS and with the system title bar setting; read once, so a change applies
/// after a restart.
bool ClientFrame();

#ifdef Q_OS_WIN
inline constexpr bool NativeMainWindowFrame = true;

class WindowButton;

class WindowsWindowFrame {
public:
    bool HandleMessage(QWidget& window, void* message, qintptr* result);
    /// Call from the window's event(): a new native window has its frame computed again, now
    /// that HandleMessage sees its messages.
    static void HandleEvent(QWidget& window, QEvent* event);

private:
    void SetHoveredMaximize(WindowButton* button);
    void ScheduleGeometrySync(QWidget& window);

    QPointer<WindowButton> hovered_maximize;
    bool geometry_sync_pending = false;
};
#else
inline constexpr bool NativeMainWindowFrame = false;
#endif

/// Gives a top-level window other than the main window the client frame when ClientFrame() is on.
/// On Windows it keeps the native frame with minimize and maximize, as the main window does, and
/// must forward its native messages to a WindowsWindowFrame; elsewhere it is a Qt frameless window.
/// Call it before the window is created.
void UseClientFrame(QWidget* window);

/// Whether the main window is a Qt frameless window with FrameEdges for resizing. On Windows it
/// keeps its native frame, and WindowsWindowFrame removes the caption.
inline bool QtFramelessMainWindow() {
    return ClientFrame() && !NativeMainWindowFrame;
}

/// Resize handles along the edges of a frameless window, masked to leave the inside clickable.
/// They also draw the window's 1 px outline, which Windows 11 draws itself. On Windows they only
/// draw it: the native frame handles resizing.
class FrameEdges final : public QWidget {
public:
    explicit FrameEdges(QWidget* parent);

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;

private:
    Qt::Edges EdgesAt(QPoint point) const;

    static constexpr int Size = 6;
};

class WindowDragBar : public QWidget {
    Q_OBJECT

public:
    explicit WindowDragBar(QWidget* parent);
    void AddWindowControls(QHBoxLayout* row);

protected:
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;

private:
    QPoint drag_origin;
    bool drag_pending = false;
};

class TopBar final : public WindowDragBar {
    Q_OBJECT

public:
    TopBar(GameListSearchField* search, QMenu* add, QAction* settings, QMenu* more,
           QWidget* parent = nullptr);

    QSize minimumSizeHint() const override;

signals:
    void PlatformChanged(Lichii::LibraryPlatform platform);

protected:
    void resizeEvent(QResizeEvent* event) override;

private:
    QHBoxLayout* row;
    QHBoxLayout* compact_row;
    SegmentedControl* platforms;
    GameListSearchField* search_field;
    int wide_minimum = 0;
    int compact_minimum = 0;
    bool compact = false;
};

class RunningTitleBar final : public WindowDragBar {
    Q_OBJECT

public:
    static constexpr int Height = 36;

    explicit RunningTitleBar(QWidget* parent);
    void SetGameTitle(const QString& value);
    /// Floats only the window controls over `screen` while it is shown, without a bar or title.
    void FloatOver(QWidget* screen);
    /// Adds a dropdown button after the game title that opens `menu` below it.
    void AddMenu(const QString& name, QMenu* menu);
    /// Grows the docked bar past its base height, with its row centred, to take up letterboxing.
    void SetExtraHeight(int extra);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void paintEvent(QPaintEvent* event) override;

private:
    void SetFloating(bool value);

    QLabel* title;
    QWidget* menus;
    QHBoxLayout* menu_row;
    QHBoxLayout* row;
    QWidget* floating_screen = nullptr;
    bool floating = false;
    int extra_height = 0;
};

} // namespace Spotlight
