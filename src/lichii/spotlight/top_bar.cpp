// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <QAction>
#include <QApplication>
#include <QCursor>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QTimer>
#include <QVBoxLayout>
#include <QWindow>

#ifdef Q_OS_WIN
#include <QtMath>
#include <qt_windows.h>
#include <shellapi.h>
#include <windowsx.h>
#endif

#include "lichii/game/search_field.h"
#include "lichii/spotlight/dialog.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/top_bar.h"
#include "lichii/spotlight/widgets.h"
#include "qt_common/config/uisettings.h"

namespace Spotlight {

bool ClientFrame() {
#ifdef Q_OS_MACOS
    return false;
#else
    static const bool client = !UISettings::values.system_title_bar.GetValue();
    return client;
#endif
}

void UseClientFrame(QWidget* window) {
#ifdef Q_OS_WIN
    if (ClientFrame()) {
        window->setWindowFlags(window->windowFlags() | Qt::WindowMinMaxButtonsHint);
        RoundWindowCorners(window);
    }
#else
    window->setWindowFlag(Qt::FramelessWindowHint, ClientFrame());
#endif
}

namespace {

// The states showNormal() and showMaximized() set, without showing the window again: a visible
// QDialog runs the whole show path again, which puts the native window back at its old normal size
// in the maximized position and replays the fade-in.
void ToggleMaximized(QWidget* window) {
    const auto state = window->windowState() & ~(Qt::WindowMinimized | Qt::WindowFullScreen);
    window->setWindowState(window->isMaximized() ? state & ~Qt::WindowMaximized
                                                 : state | Qt::WindowMaximized);
}

// A modal window has no taskbar button of its own to come back from, so it minimizes the window
// it blocks, which hides it along with that window and shows both again on restore.
void Minimize(QWidget* window) {
    while (window->isModal() && window->parentWidget() != nullptr) {
        window = window->parentWidget()->window();
    }
    window->setWindowState(window->windowState() | Qt::WindowMinimized);
}

} // namespace

class WindowButton final : public QAbstractButton {
    Q_OBJECT

public:
    enum class Kind { Minimize, Maximize, Close };

    WindowButton(Kind kind_, QWidget* parent) : QAbstractButton(parent), kind(kind_) {
        setFixedSize(28, 28);
        setFocusPolicy(Qt::TabFocus);
        setMouseTracking(true);
        connect(this, &QAbstractButton::clicked, this, [this] {
            switch (kind) {
            case Kind::Minimize:
                Minimize(window());
                break;
            case Kind::Maximize:
                ToggleMaximized(window());
                break;
            case Kind::Close:
                window()->close();
                break;
            }
        });
    }

#ifdef Q_OS_WIN
    bool IsMaximizeButton() const {
        return kind == Kind::Maximize;
    }

    void SetNativeHover(bool hover) {
        native_hover = hover;
        update();
    }
#endif

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const bool hover = underMouse() || native_hover;
        const bool focused = HasKeyboardFocus(this);
        const bool close_hover = hover && kind == Kind::Close;
        const auto ink = close_hover ? Color::OnClose() : hover ? Color::Text() : Color::TextSoft();
        if (hover || focused) {
            painter.setPen(focused ? Color::Accent() : Qt::transparent);
            painter.setBrush(close_hover ? Color::CloseHover() : Color::Fill());
            painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 7, 7);
        }
        const auto icon = kind == Kind::Minimize    ? u"minus"
                          : kind == Kind::Close     ? u"x"
                          : window()->isMaximized() ? u"copy"
                                                    : u"square";
        const int size = kind == Kind::Maximize ? 14 : 16;
        painter.drawPixmap((width() - size) / 2, (height() - size) / 2,
                           IconPixmap(icon, size, ink, devicePixelRatioF()));
    }

    void enterEvent(QEnterEvent*) override {
        update();
    }
    void leaveEvent(QEvent*) override {
        update();
    }

private:
    Kind kind;
    bool native_hover = false;
};

namespace {

/// Keeps a press on the button that opened a menu from reopening it: the press closes the menu,
/// and Qt would otherwise replay it to the button.
class MenuButtonPress final : public QObject {
public:
    MenuButtonPress(QWidget* button_, QMenu* menu) : QObject(menu), button(button_) {}

protected:
    bool eventFilter(QObject* watched, QEvent* event) override {
        if (event->type() == QEvent::MouseButtonPress) {
            const auto* press = static_cast<QMouseEvent*>(event);
            if (button->rect().contains(button->mapFromGlobal(press->globalPosition().toPoint()))) {
                static_cast<QWidget*>(watched)->setAttribute(Qt::WA_NoMouseReplay);
            }
        }
        return false;
    }

private:
    QWidget* button;
};

/// "Emulation ▾": a pill with a caret, accent-ringed while its menu is open.
class TitleMenuButton final : public QAbstractButton {
public:
    TitleMenuButton(const QString& name, QWidget* parent) : QAbstractButton(parent) {
        setText(name);
        setAccessibleName(name);
        setCheckable(true);
        setFont(Font(12, 600));
        setFixedHeight(26);
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::TabFocus);
    }

    QSize sizeHint() const override {
        return {10 + fontMetrics().horizontalAdvance(text()) + 4 + 16 + 6, 26};
    }

protected:
    void nextCheckState() override {}

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(hasFocus() || isChecked() ? QPen(Color::Accent()) : Qt::NoPen);
        const bool hovered = rect().contains(mapFromGlobal(QCursor::pos()));
        painter.setBrush(isChecked()           ? Color::AccentSoft()
                         : hovered || isDown() ? Color::ControlHover()
                                               : Color::Fill());
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 13, 13);
        painter.setFont(font());
        painter.setPen(Color::Text());
        painter.drawText(QRect{10, 0, width() - 36, height()}, Qt::AlignVCenter, text());
        painter.drawPixmap(
            width() - 22, 5,
            IconPixmap(u"caret-down", 16, Color::TextSecondary(), devicePixelRatioF()));
    }

    void enterEvent(QEnterEvent*) override {
        update();
    }
    void leaveEvent(QEvent*) override {
        update();
    }
};

} // namespace

#ifdef Q_OS_WIN
namespace {

POINT NativeClientPoint(const MSG& msg) {
    POINT point{GET_X_LPARAM(msg.lParam), GET_Y_LPARAM(msg.lParam)};
    MapWindowPoints(HWND_DESKTOP, msg.hwnd, &point, 1);
    return point;
}

QWidget* CaptionChildAt(QWidget& window, const MSG& msg) {
    const auto point = NativeClientPoint(msg);
    const auto scale = window.devicePixelRatioF();
    return window.childAt(qFloor(point.x / scale), qFloor(point.y / scale));
}

WindowButton* MaximizeButton(QWidget* child) {
    auto* button = qobject_cast<WindowButton*>(child);
    return button && button->IsMaximizeButton() && button->isEnabled() ? button : nullptr;
}

void FitMaximizedClient(RECT& bounds) {
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    const auto handle = MonitorFromRect(&bounds, MONITOR_DEFAULTTONEAREST);
    RECT client{};
    if (!GetMonitorInfoW(handle, &monitor) || !IntersectRect(&client, &bounds, &monitor.rcWork)) {
        return;
    }
    bounds = client;

    APPBARDATA bar{};
    bar.cbSize = sizeof(bar);
    bar.rc = monitor.rcMonitor;
    for (const auto edge : {ABE_LEFT, ABE_TOP, ABE_RIGHT, ABE_BOTTOM}) {
        bar.uEdge = edge;
        if (!SHAppBarMessage(ABM_GETAUTOHIDEBAREX, &bar)) {
            continue;
        }
        switch (edge) {
        case ABE_LEFT:
            bounds.left += 2;
            break;
        case ABE_TOP:
            bounds.top += 2;
            break;
        case ABE_RIGHT:
            bounds.right -= 2;
            break;
        case ABE_BOTTOM:
            bounds.bottom -= 2;
            break;
        }
    }
}

// Qt keeps the client size it last saw in WM_SIZE. A size change Qt did not record, such as one
// a DPI change makes, leaves it painting only that old size; a WM_SIZE makes it read the real one.
void SyncClientGeometry(QWidget& window) {
    const auto hwnd = reinterpret_cast<HWND>(window.internalWinId());
    RECT client{};
    if (!hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd) || !GetClientRect(hwnd, &client)) {
        return;
    }
    const qreal ratio = window.devicePixelRatioF();
    if (qAbs(client.right - qRound(window.width() * ratio)) <= 1 &&
        qAbs(client.bottom - qRound(window.height() * ratio)) <= 1) {
        return;
    }
    SendMessageW(hwnd, WM_SIZE, IsZoomed(hwnd) ? SIZE_MAXIMIZED : SIZE_RESTORED,
                 MAKELPARAM(client.right, client.bottom));
    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
}

qintptr NativeResizeHit(QWidget& window, const MSG& msg) {
    RECT bounds{};
    if (IsZoomed(msg.hwnd) || !GetWindowRect(msg.hwnd, &bounds)) {
        return HTCLIENT;
    }
    const auto dpi = GetDpiForWindow(msg.hwnd);
    const int padding = GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
    const int width = GetSystemMetricsForDpi(SM_CXSIZEFRAME, dpi) + padding;
    const int height = GetSystemMetricsForDpi(SM_CYSIZEFRAME, dpi) + padding;
    const int x = GET_X_LPARAM(msg.lParam);
    const int y = GET_Y_LPARAM(msg.lParam);
    const bool horizontal = window.minimumWidth() != window.maximumWidth();
    const bool vertical = window.minimumHeight() != window.maximumHeight();
    const bool left = horizontal && x < bounds.left + width;
    const bool right = horizontal && x >= bounds.right - width;
    if (vertical && y < bounds.top + height) {
        return left ? HTTOPLEFT : right ? HTTOPRIGHT : HTTOP;
    }
    if (vertical && y >= bounds.bottom - height) {
        return left ? HTBOTTOMLEFT : right ? HTBOTTOMRIGHT : HTBOTTOM;
    }
    return left ? HTLEFT : right ? HTRIGHT : HTCLIENT;
}

} // namespace

bool WindowsWindowFrame::HandleMessage(QWidget& window, void* message, qintptr* result) {
    const auto& msg = *static_cast<const MSG*>(message);
    if (msg.message == WM_NCMOUSELEAVE || msg.message == WM_MOUSEMOVE ||
        (msg.message == WM_SHOWWINDOW && !msg.wParam)) {
        SetHoveredMaximize(nullptr);
        return false;
    }

    const auto style = GetWindowLongPtrW(msg.hwnd, GWL_STYLE);
    constexpr auto caption_frame = WS_CAPTION | WS_THICKFRAME;
    if ((style & caption_frame) != caption_frame) {
        return false;
    }

    switch (msg.message) {
    case WM_NCCALCSIZE: {
        auto& bounds = msg.wParam ? reinterpret_cast<NCCALCSIZE_PARAMS*>(msg.lParam)->rgrc[0]
                                  : *reinterpret_cast<RECT*>(msg.lParam);
        if (IsZoomed(msg.hwnd)) {
            FitMaximizedClient(bounds);
        }
        // Repaint the whole client after a resize instead of keeping the old pixels in a corner.
        *result = msg.wParam ? WVR_REDRAW : 0;
        return true;
    }
    case WM_WINDOWPOSCHANGED:
        if (const auto flags = reinterpret_cast<const WINDOWPOS*>(msg.lParam)->flags;
            !(flags & SWP_NOSIZE) || (flags & SWP_SHOWWINDOW)) {
            ScheduleGeometrySync(window);
        }
        return false;
    case WM_DPICHANGED:
        ScheduleGeometrySync(window);
        return false;
    case WM_NCHITTEST: {
        *result = HTCLIENT;
        if (QApplication::activePopupWidget()) {
            return true;
        }
        auto* child = CaptionChildAt(window, msg);
        if ((style & WS_MAXIMIZEBOX) && MaximizeButton(child)) {
            *result = HTMAXBUTTON;
            return true;
        }
        for (auto* parent = child ? child->parentWidget() : nullptr; parent && parent != &window;
             parent = parent->parentWidget()) {
            if (qobject_cast<WindowDragBar*>(parent)) {
                return true;
            }
        }
        *result = NativeResizeHit(window, msg);
        if (*result == HTCLIENT && qobject_cast<WindowDragBar*>(child)) {
            *result = HTCAPTION;
        }
        return true;
    }
    case WM_NCMOUSEMOVE: {
        auto* button =
            msg.wParam == HTMAXBUTTON ? MaximizeButton(CaptionChildAt(window, msg)) : nullptr;
        if (button && !hovered_maximize) {
            TRACKMOUSEEVENT track{sizeof(TRACKMOUSEEVENT), TME_LEAVE | TME_NONCLIENT, msg.hwnd, 0};
            TrackMouseEvent(&track);
        }
        SetHoveredMaximize(button);
        return false;
    }
    case WM_NCLBUTTONDOWN:
    case WM_NCLBUTTONDBLCLK:
    case WM_NCLBUTTONUP:
        if (msg.wParam == HTMAXBUTTON) {
            const auto point = NativeClientPoint(msg);
            const bool pressed = msg.message != WM_NCLBUTTONUP;
            const auto keys = (pressed ? MK_LBUTTON : 0) |
                              (GetKeyState(VK_SHIFT) < 0 ? MK_SHIFT : 0) |
                              (GetKeyState(VK_CONTROL) < 0 ? MK_CONTROL : 0);
            SendMessageW(msg.hwnd, pressed ? WM_LBUTTONDOWN : WM_LBUTTONUP, keys,
                         MAKELPARAM(point.x, point.y));
            *result = 0;
            return true;
        }
        break;
    }
    return false;
}

void WindowsWindowFrame::HandleEvent(QWidget& window, QEvent* event) {
    if (event->type() == QEvent::WinIdChange && window.internalWinId() &&
        !window.windowFlags().testFlag(Qt::FramelessWindowHint)) {
        SetWindowPos(reinterpret_cast<HWND>(window.internalWinId()), nullptr, 0, 0, 0, 0,
                     SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

void WindowsWindowFrame::ScheduleGeometrySync(QWidget& window) {
    if (geometry_sync_pending) {
        return;
    }
    geometry_sync_pending = true;
    // Late enough that Qt has delivered the geometry of the WM_SIZE it handled itself.
    QTimer::singleShot(200, &window, [this, &window] {
        geometry_sync_pending = false;
        SyncClientGeometry(window);
    });
}

void WindowsWindowFrame::SetHoveredMaximize(WindowButton* button) {
    if (hovered_maximize == button) {
        return;
    }
    if (hovered_maximize) {
        hovered_maximize->SetNativeHover(false);
    }
    hovered_maximize = button;
    if (button) {
        button->SetNativeHover(true);
    }
}
#endif

FrameEdges::FrameEdges(QWidget* parent) : QWidget(parent) {
    setAttribute(Qt::WA_NoSystemBackground);
    setMouseTracking(true);
}

void FrameEdges::paintEvent(QPaintEvent*) {
    const QWidget* frame = window();
    // On Windows the main window keeps its native frame without the caption.
    if ((!frame->windowFlags().testFlag(Qt::FramelessWindowHint) && !NativeMainWindowFrame) ||
        (frame->windowState() & (Qt::WindowMaximized | Qt::WindowFullScreen))) {
        return;
    }
    // DWM draws the border of the rounded windows ApplyDarkToTopLevel asks for.
    if (SystemRoundsWindows()) {
        return;
    }
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(QPen(Color::WindowOutline(), 1));
    painter.setBrush(Qt::NoBrush);
    const qreal radius = std::max(0.0, frame->property(WindowCornerRadiusProperty).toReal() - 0.5);
    painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
}

void FrameEdges::resizeEvent(QResizeEvent*) {
    setMask(QRegion(rect()) - QRegion(rect().adjusted(Size, Size, -Size, -Size)));
}

void FrameEdges::mouseMoveEvent(QMouseEvent* event) {
    const auto edges = EdgesAt(event->pos());
    const bool horizontal = edges & (Qt::LeftEdge | Qt::RightEdge);
    const bool vertical = edges & (Qt::TopEdge | Qt::BottomEdge);
    if (horizontal && vertical) {
        const bool descending =
            edges == (Qt::TopEdge | Qt::LeftEdge) || edges == (Qt::BottomEdge | Qt::RightEdge);
        setCursor(descending ? Qt::SizeFDiagCursor : Qt::SizeBDiagCursor);
    } else {
        setCursor(horizontal ? Qt::SizeHorCursor : Qt::SizeVerCursor);
    }
}

void FrameEdges::mousePressEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton && window()->windowHandle() &&
        window()->windowHandle()->startSystemResize(EdgesAt(event->pos()))) {
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

Qt::Edges FrameEdges::EdgesAt(QPoint point) const {
    Qt::Edges result;
    if (point.x() < Size) {
        result |= Qt::LeftEdge;
    } else if (point.x() >= width() - Size) {
        result |= Qt::RightEdge;
    }
    if (point.y() < Size) {
        result |= Qt::TopEdge;
    } else if (point.y() >= height() - Size) {
        result |= Qt::BottomEdge;
    }
    return result;
}

WindowDragBar::WindowDragBar(QWidget* parent) : QWidget(parent) {}

void WindowDragBar::AddWindowControls(QHBoxLayout* row) {
    if (!ClientFrame()) {
        return;
    }
    auto* controls = new QHBoxLayout;
    controls->setContentsMargins(5, 0, 0, 0);
    controls->setSpacing(3);
    using enum WindowButton::Kind;
    const auto add = [&](WindowButton::Kind kind, const QString& description) {
        auto* button = new WindowButton(kind, this);
        button->setToolTip(description);
        button->setAccessibleName(description);
        controls->addWidget(button);
    };
    add(Minimize, QWidget::tr("Minimize window"));
    add(Maximize, QWidget::tr("Maximize or restore window"));
    add(Close, QWidget::tr("Close window"));
    row->addLayout(controls);
}

void WindowDragBar::mousePressEvent(QMouseEvent* event) {
    if (ClientFrame() && event->button() == Qt::LeftButton) {
        drag_origin = event->position().toPoint();
        drag_pending = true;
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void WindowDragBar::mouseMoveEvent(QMouseEvent* event) {
    if (drag_pending && (event->buttons() & Qt::LeftButton) &&
        (event->position().toPoint() - drag_origin).manhattanLength() >=
            QApplication::startDragDistance()) {
        drag_pending = false;
        if (window()->windowHandle() && window()->windowHandle()->startSystemMove()) {
            event->accept();
            return;
        }
    }
    QWidget::mouseMoveEvent(event);
}

void WindowDragBar::mouseReleaseEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton) {
        drag_pending = false;
    }
    QWidget::mouseReleaseEvent(event);
}

void WindowDragBar::mouseDoubleClickEvent(QMouseEvent* event) {
    if (ClientFrame() && event->button() == Qt::LeftButton) {
        drag_pending = false;
        ToggleMaximized(window());
        event->accept();
        return;
    }
    QWidget::mouseDoubleClickEvent(event);
}

TopBar::TopBar(GameListSearchField* search, QMenu* add, QAction* settings, QMenu* more,
               QWidget* parent)
    : WindowDragBar(parent), row(new QHBoxLayout), compact_row(new QHBoxLayout),
      platforms(new SegmentedControl({tr("All"), tr("Switch 2"), tr("Switch 1")},
                                     SegmentedControl::Kind::Light, 40, this)),
      search_field(search) {
    setObjectName(QStringLiteral("spotlightTopBar"));
    setFixedHeight(64);
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addLayout(row, 1);
    layout->addLayout(compact_row);
    row->setContentsMargins(22, 0, ClientFrame() ? 14 : 20, 0);
    row->setSpacing(10);
    compact_row->setContentsMargins(row->contentsMargins());
    compact_row->setSpacing(row->spacing());

    auto* logo = new QLabel(this);
    logo->setPixmap(
        QIcon(QStringLiteral(":/img/lichii.ico")).pixmap({26, 26}, devicePixelRatioF()));
    logo->setFixedSize(26, 26);
    logo->setAttribute(Qt::WA_TransparentForMouseEvents);
    row->addWidget(logo);

    auto* wordmark = new QLabel(tr("Lichii"), this);
    wordmark->setFont(DisplayFont(18));
    wordmark->setAttribute(Qt::WA_TransparentForMouseEvents);
    row->addWidget(wordmark);
    row->addSpacing(21);

    platforms->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    platforms->setAccessibleName(tr("Filter by console"));
    connect(platforms, &SegmentedControl::CurrentChanged, this, [this](int index) {
        emit PlatformChanged(static_cast<Lichii::LibraryPlatform>(index));
    });
    row->addWidget(platforms);
    row->addStretch();
    row->addWidget(search);

    const auto add_button = [&](QString icon, const QString& description) {
        auto* button = new CircleButton(std::move(icon), 38, this);
        button->setToolTip(description);
        button->setAccessibleName(description);
        row->addWidget(button);
        return button;
    };
    const auto link_menu = [this](CircleButton* button, QMenu* menu) {
        menu->installEventFilter(new MenuButtonPress(button, menu));
        connect(button, &QAbstractButton::pressed, this, [button, menu] {
            button->setDown(false);
            menu->popup(button->mapToGlobal(
                QPoint(button->width() - menu->sizeHint().width(), button->height() + 5)));
        });
    };
    link_menu(add_button(QStringLiteral("plus"), tr("Add or load games")), add);
    auto* configure = add_button(QStringLiteral("gear-six"), tr("Settings"));
    configure->setEnabled(settings->isEnabled());
    connect(settings, &QAction::changed, configure,
            [configure, settings] { configure->setEnabled(settings->isEnabled()); });
    connect(configure, &QAbstractButton::clicked, settings, &QAction::trigger);
    link_menu(add_button(QStringLiteral("dots-three"), tr("More menus")), more);
    AddWindowControls(row);
    wide_minimum = row->minimumSize().width();
    const int filters_width = platforms->sizeHint().width() + search_field->minimumWidth();
    compact_minimum = std::max(wide_minimum - filters_width - 2 * row->spacing(),
                               filters_width + row->spacing() + row->contentsMargins().left() +
                                   row->contentsMargins().right());
}

QSize TopBar::minimumSizeHint() const {
    return {compact_minimum, height()};
}

void TopBar::resizeEvent(QResizeEvent* event) {
    const bool needs_compact = event->size().width() < wide_minimum;
    if (needs_compact != compact) {
        compact = needs_compact;
        if (compact) {
            compact_row->addWidget(platforms);
            compact_row->addWidget(search_field, 1);
        } else {
            row->insertWidget(3, platforms);
            row->insertWidget(5, search_field);
        }
        setFixedHeight(compact ? 108 : 64);
    }
    WindowDragBar::resizeEvent(event);
}

RunningTitleBar::RunningTitleBar(QWidget* parent)
    : WindowDragBar(parent), title(new QLabel(this)), menus(new QWidget(this)),
      menu_row(new QHBoxLayout(menus)), row(new QHBoxLayout(this)) {
    setFixedHeight(Height);
    row->setContentsMargins(14, 0, 10, 0);
    row->setSpacing(9);
    title->setFont(Font(13, 600));
    title->setAttribute(Qt::WA_TransparentForMouseEvents);
    row->addWidget(title);
    row->addSpacing(6);
    menus->setStyleSheet(QStringLiteral("background: transparent;"));
    menu_row->setContentsMargins(0, 0, 0, 0);
    menu_row->setSpacing(6);
    row->addWidget(menus);
    row->addStretch(1);
    AddWindowControls(row);
    hide();
}

void RunningTitleBar::SetGameTitle(const QString& value) {
    title->setText(title->fontMetrics().elidedText(value, Qt::ElideRight, 320));
    title->setToolTip(title->text() == value ? QString{} : value);
}

void RunningTitleBar::AddMenu(const QString& name, QMenu* menu) {
    auto* button = new TitleMenuButton(name, menus);
    menu_row->addWidget(button);
    menu->installEventFilter(new MenuButtonPress(button, menu));
    connect(button, &QAbstractButton::pressed, menu, [button, menu] {
        button->setDown(false);
        button->setChecked(true);
        menu->popup(button->mapToGlobal(QPoint{0, button->height() + 6}));
    });
    connect(menu, &QMenu::aboutToHide, button, [button] { button->setChecked(false); });
}

void RunningTitleBar::SetExtraHeight(int extra) {
    extra_height = extra;
    if (!floating) {
        setFixedHeight(Height + extra_height);
    }
}

void RunningTitleBar::FloatOver(QWidget* screen) {
    floating_screen = screen;
    screen->installEventFilter(this);
    parentWidget()->installEventFilter(this);
    SetFloating(screen->isVisible());
}

bool RunningTitleBar::eventFilter(QObject* watched, QEvent* event) {
    if (watched == floating_screen &&
        (event->type() == QEvent::Show || event->type() == QEvent::Hide)) {
        SetFloating(event->type() == QEvent::Show);
    } else if (floating && watched == parentWidget() && event->type() == QEvent::Resize) {
        setGeometry(0, 0, parentWidget()->width(), height());
    }
    return WindowDragBar::eventFilter(watched, event);
}

void RunningTitleBar::SetFloating(bool value) {
    auto* frame = qobject_cast<QBoxLayout*>(parentWidget()->layout());
    if (floating == value || !frame) {
        return;
    }
    floating = value;
    // Without window controls the floating bar shows nothing, so clicks go to the screen below.
    setAttribute(Qt::WA_TransparentForMouseEvents, floating && !ClientFrame());
    title->setVisible(!floating);
    menus->setVisible(!floating);
    setFixedHeight(floating ? 52 : Height + extra_height);
    row->setContentsMargins(14, 0, floating ? 14 : 10, 0);
    if (floating) {
        frame->removeWidget(this);
        setGeometry(0, 0, parentWidget()->width(), height());
        raise();
    } else {
        frame->insertWidget(0, this);
    }
    update();
}

void RunningTitleBar::paintEvent(QPaintEvent*) {
    if (floating) {
        return;
    }
    QPainter painter(this);
    painter.fillRect(rect(), Color::Panel());
    painter.setPen(Color::Divider());
    painter.drawLine(rect().bottomLeft(), rect().bottomRight());
}

} // namespace Spotlight

#include "top_bar.moc"
