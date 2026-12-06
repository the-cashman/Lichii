// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

class QString;
class QWidget;

namespace SteamGridDb {

// Asks which SteamGridDB game a title's art comes from, searching by name (adapted from XSEmu's
// launcher, ArtworkCard). Returns the game id, 0 for the automatic match, or -1 when cancelled.
int ChooseGame(QWidget* parent, const QString& title, int chosen_id);

} // namespace SteamGridDb
