// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <memory>
#include <QCache>
#include <QColor>
#include <QImage>
#include <QList>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QThreadPool>

#include "common/common_types.h"

class QPainter;
class QPixmap;
class QRectF;

namespace IiDB {
class Client;
}

namespace Spotlight {

// Wide art for the launcher hero and the loading screen: the user's own banner, else a SteamGridDB
// hero (with the user's key or through the proxy), else the widest iiDB box art with an iiDB key,
// cached under <user>/artwork/hero. Each game is looked up at most once, in the background, and
// only while automatic artwork is on. SteamGridDB misses use its expiring API cache; iiDB misses
// are recorded in a marker.
class HeroArt final : public QObject {
    Q_OBJECT

public:
    static HeroArt& Instance();

    // Null while the art loads and for a game without art.
    QImage Image(u64 program_id) const;
    void Request(u64 program_id, const QString& title);
    // Looks a game up behind every game shown, once per session; art already on disk stays there.
    void Prefetch(u64 program_id, const QString& title);

    bool HasCustom(u64 program_id) const;
    bool IsPending(u64 program_id) const {
        return pending.contains(program_id);
    }
    // The user's own banner, shown instead of the looked up one until Reset.
    bool SetCustom(u64 program_id, const QString& title, const QImage& image);
    // Takes the banner from this SteamGridDB game from now on (0: the game found by name).
    void SetChosenGame(u64 program_id, const QString& title, int game_id);
    // Drops the user's banner and chosen game, and looks the banner up again.
    void Reset(u64 program_id, const QString& title);

    // Draws art sharp into bounds: wide art covers them, narrower art fills their height on the
    // right and fades out to the left.
    static void Paint(QPainter& painter, const QRectF& bounds, const QImage& image);
    // The same with the window colour given, for painting off the GUI thread.
    static void Paint(QPainter& painter, const QRectF& bounds, const QImage& image,
                      const QColor& window);
    // A faint average colour of the icon, for a game without art.
    static QColor Tint(const QPixmap& icon);

signals:
    // A game's art loaded or changed, or its lookup ended without art.
    void Ready(u64 program_id);

private:
    struct Lookup {
        u64 program_id;
        QString title;
        bool prefetch;
    };

    explicit HeroArt(QObject* parent);
    ~HeroArt() override;

    void StartNext();
    void SearchIiDB(const Lookup& lookup, QStringList searched, bool failed);
    void Finish(const Lookup& lookup, const QImage& image, const QStringList& searched,
                bool failed, bool keep_asking = false);
    void LookUpAgain(u64 program_id, const QString& title);

    QCache<u64, QImage> images;
    QSet<u64> pending;
    QSet<u64> without_art;
    // Games shown while their lookup was pending, and games whose files changed during one.
    QSet<u64> requested;
    QSet<u64> redo;
    QSet<u64> prefetched;
    QList<Lookup> queue;
    bool running = false;
    std::shared_ptr<std::atomic_bool> cancel{std::make_shared<std::atomic_bool>(false)};
    QThreadPool pool;
    std::unique_ptr<IiDB::Client> iidb;
};

} // namespace Spotlight
