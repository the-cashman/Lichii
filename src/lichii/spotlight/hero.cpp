// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QVBoxLayout>

#include "lichii/spotlight/hero.h"
#include "lichii/spotlight/nextendo_live.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace Spotlight {

namespace {

// Hero content with every row shown: metadata 24, title 50, online 20, gap 8, buttons 44 and five
// 12 px spacings. A shorter banner drops the metadata row and tightens the spacing.
constexpr int FullContent = 206;

class BannerGrip final : public QWidget {
public:
    explicit BannerGrip(Hero* hero_) : QWidget(hero_), hero(hero_) {
        setCursor(Qt::SizeVerCursor);
        setAttribute(Qt::WA_Hover);
        setStyleSheet(QStringLiteral("background: transparent;"));
    }

protected:
    void mousePressEvent(QMouseEvent* event) override {
        if (event->button() != Qt::LeftButton) {
            return;
        }
        dragging = true;
        start_y = event->globalPosition().y();
        start_height = hero->height();
        update();
    }

    void mouseMoveEvent(QMouseEvent* event) override {
        if (dragging) {
            emit hero->HeightDragged(start_height + qRound(event->globalPosition().y() - start_y));
        }
    }

    void mouseReleaseEvent(QMouseEvent*) override {
        dragging = false;
        update();
    }

    void mouseDoubleClickEvent(QMouseEvent* event) override {
        if (event->button() == Qt::LeftButton) {
            emit hero->HeightReset();
        }
    }

    bool event(QEvent* event) override {
        if (event->type() == QEvent::HoverEnter || event->type() == QEvent::HoverLeave) {
            update();
        }
        return QWidget::event(event);
    }

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen);
        const bool active = dragging || underMouse();
        painter.setBrush(active ? Color::Ink(0x8c, 0x80) : Color::Ink(0x2e, 0x30));
        const QRectF pill(width() / 2.0 - 20, height() / 2.0 - 2, 40, 4);
        painter.drawRoundedRect(pill, 2, 2);
    }

private:
    Hero* hero;
    bool dragging = false;
    qreal start_y = 0;
    int start_height = 0;
};

} // namespace

Hero::Hero(QWidget* parent)
    : QWidget(parent), details(new QWidget(this)), platform(new QLabel(this)),
      playtime(new QLabel(this)), online(new NextendoGameLine(this)), title(new QLabel(this)),
      play(new PillButton(tr("Play"), QStringLiteral("play-fill"), PillButton::Kind::Accent, 44,
                          this)),
      menu(new CircleButton(QStringLiteral("dots-three"), 44, this)),
      add(new PillButton(tr("Add game folder"), QStringLiteral("folder-open"),
                         PillButton::Kind::Accent, 44, this)),
      grip(new BannerGrip(this)) {
    setObjectName(QStringLiteral("spotlightHero"));
    setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Ignored);
    setMaximumHeight(MaximumHeight);
    auto* column = new QVBoxLayout(this);
    column->setContentsMargins(40, 8, 40, 0);
    column->setSpacing(12);

    details->setObjectName(QStringLiteral("spotlightHeroDetails"));
    details->setStyleSheet(QStringLiteral("#spotlightHeroDetails { background: transparent; }"));
    auto* metadata = new QHBoxLayout(details);
    metadata->setContentsMargins(0, 0, 0, 0);
    metadata->setSpacing(12);
    platform->setFont(Font(12, 600));
    platform->setAlignment(Qt::AlignCenter);
    platform->setFixedHeight(24);
    platform->setProperty("spotlightPlatform", true);
    metadata->addWidget(platform);
    playtime->setFont(Font(14));
    playtime->setProperty("spotlightInk", QStringLiteral("soft"));
    metadata->addWidget(playtime);
    metadata->addStretch();
    column->addWidget(details);

    title->setFont(DisplayFont(42));
    title->setFixedHeight(50);
    title->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    title->setTextFormat(Qt::PlainText);
    column->addWidget(title);
    column->addWidget(online);
    column->addSpacing(8);

    auto* buttons = new QHBoxLayout;
    buttons->setSpacing(10);
    play->setFixedWidth(play->fontMetrics().horizontalAdvance(play->text()) + 67);
    buttons->addWidget(play);
    buttons->addWidget(menu);
    buttons->addWidget(add);
    buttons->addStretch();
    column->addLayout(buttons);
    column->addStretch();

    menu->setAccessibleName(tr("Selected game actions"));
    menu->setToolTip(tr("Selected game actions"));
    connect(play, &QAbstractButton::clicked, this, &Hero::PlayRequested);
    connect(menu, &QAbstractButton::clicked, this,
            [this] { emit MenuRequested(menu->mapToGlobal(QPoint(0, menu->height() + 5))); });
    connect(add, &QAbstractButton::clicked, this, &Hero::AddDirectoryRequested);
    grip->setAccessibleName(tr("Resize banner"));
    grip->setToolTip(tr("Drag to resize the banner. Double-click to reset it."));
    SetEmpty(false, false);
}

void Hero::SetGame(const QString& name, Lichii::LibraryPlatform console, u64 seconds,
                   u64 program_id) {
    online->SetProgramId(program_id);
    using enum Lichii::LibraryPlatform;
    platform->setText(console == Switch2 ? tr("Switch 2") : tr("Switch 1"));
    platform->setVisible(console != All);
    if (seconds == 0) {
        playtime->setText(tr("Not played yet"));
    } else if (seconds >= 3600) {
        playtime->setText(tr("%1h %2m played").arg(seconds / 3600).arg(seconds / 60 % 60));
    } else {
        playtime->setText(tr("%1m played").arg(std::max<u64>(1, seconds / 60)));
    }
    playtime->show();
    play->show();
    menu->show();
    add->hide();
    has_game = true;
    UpdateDetails();
    SetTitle(name);
}

void Hero::SetEmpty(bool has_library, bool filtered) {
    online->SetProgramId(0);
    platform->hide();
    playtime->hide();
    play->hide();
    menu->hide();
    add->setVisible(!has_library);
    has_game = false;
    UpdateDetails();
    SetTitle(!has_library ? tr("Add your games")
             : filtered   ? tr("No games found")
                          : tr("Select a game"));
}

void Hero::SetTitle(const QString& text) {
    title_text = text;
    UpdateTitle();
}

void Hero::UpdateTitle() {
    const QString elided =
        title->fontMetrics().elidedText(title_text, Qt::ElideRight, title->width());
    title->setText(elided);
    title->setToolTip(elided == title_text ? QString{} : title_text.toHtmlEscaped());
}

void Hero::UpdateDetails() {
    details->setVisible(has_game && !compact);
}

void Hero::resizeEvent(QResizeEvent* event) {
    constexpr int min_margin = 8;
    compact = height() < FullContent + min_margin;
    const int top_margin = std::clamp((height() - FullContent - min_margin) / 3, min_margin, 24);
    auto* column = static_cast<QVBoxLayout*>(layout());
    column->setContentsMargins(40, top_margin, 40, 0);
    column->setSpacing(compact ? 8 : 12);
    UpdateDetails();
    constexpr int grip_height = 10;
    grip->setGeometry(0, height() - grip_height, width(), grip_height);
    grip->raise();
    QWidget::resizeEvent(event);
    UpdateTitle();
}

} // namespace Spotlight
