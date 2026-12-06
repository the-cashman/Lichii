// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QImage>
#include <QPixmap>
#include <QThreadPool>
#include <QVariantAnimation>
#include <QWidget>

class QAction;
class GameList;
class GameListPlaceholder;
class QMainWindow;
class QMenu;
class QModelIndex;
class QStackedLayout;

namespace PlayTime {
class PlayTimeManager;
}

namespace Spotlight {

class Hero;
class LibraryHeader;
class RunningTitleBar;

struct LauncherActions {
    QAction* load_file;
    QAction* load_folder;
    QAction* install;
    QAction* settings;
    QAction* search;
    QAction* grid;
    QAction* list;
    QMenu* artwork_size;
    QMenu* tools;
    QMenu* multiplayer;
    QMenu* help;
};

class Launcher final : public QWidget {
    Q_OBJECT

public:
    Launcher(QMainWindow* window, GameList* games, GameListPlaceholder* placeholder,
             RunningTitleBar* running_title, const PlayTime::PlayTimeManager& playtime,
             LauncherActions actions, QWidget* parent);
    ~Launcher() override;

    void SetLibraryAvailable(bool available);
    void SetInlineEmulation(bool running);
    void SetInlineFullscreen(bool fullscreen);

signals:
    void RescanRequested();

protected:
    void changeEvent(QEvent* event) override;
    bool event(QEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;

private:
    void UpdateChrome();
    void LayoutHero();
    int BannerLimit() const;
    void SetBannerHeight(int height);
    void UpdateSelection(const QModelIndex& game, int count);
    void ShowArt(const QImage& image, const QColor& color);
    struct BackdropScene;
    QRect HeroArea() const;
    BackdropScene Scene(QSize pixels, qreal ratio) const;
    static QImage RenderBackdrop(const BackdropScene& scene);
    void RequestBackdrop();

    QMainWindow* owner;
    GameList* games;
    RunningTitleBar* running_title;
    const PlayTime::PlayTimeManager& playtime;
    Hero* hero;
    LibraryHeader* library;
    QStackedLayout* library_stack;
    QWidget* edges = nullptr;
    QAction* pin_menu;
    bool library_available = false;
    bool showing_game = false;
    bool inline_emulation = false;
    bool inline_fullscreen = false;
    bool alt_pressed = false;
    bool temporary_menu = false;

    QImage art;
    QPixmap fallback_art;
    QColor tint;
    // Rendered off the GUI thread in device pixels; scene counts art, tint and theme changes.
    QImage backdrop;
    QImage previous_backdrop;
    qreal backdrop_ratio = 0;
    QRect backdrop_hero;
    u64 scene = 0;
    u64 backdrop_scene = 0;
    bool rendering = false;
    QThreadPool backdrop_pool;
    u64 art_id = 0;
    qint64 art_key = 0;
    QVariantAnimation fade;
};

} // namespace Spotlight
