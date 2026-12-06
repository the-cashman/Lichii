// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SteamGridDB API v2 access for artwork lookups, ported from XSEmu's launcher (zortos293/XSEmu,
// launcher/src/core/CoverArtService). Without a key of the user's own, requests go through the
// keyless proxy XSEmu runs (tools/sgdb-proxy in that repository), which holds a SteamGridDB key.

#pragma once

#include <atomic>
#include <chrono>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"

namespace SteamGridDb {

enum class Status {
    Ok,
    NotFound,
    BadApiKey,
    RateLimited,
    NetworkError,
    ProxyUnavailable,
    Timeout,
    Cancelled,
};

struct Response {
    Status status{Status::NetworkError};
    std::string body;
    std::string detail; // Never contains the API key.
};

// GETs an API v2 path such as "/grids/game/1?types=static" from SteamGridDB with api_key, or from
// the proxy when it is empty. Answers are kept on disk for the proxy's own TTLs, so a cached answer
// costs no request. Requests for the same path at the same time share one, at most two run at once,
// and a 429 or 503 holds every request for its Retry-After. Blocking; it gives up at the deadline
// or as soon as cancel is set. An unreachable proxy disables further proxy requests until restart.
Response Get(const std::string& path, const std::string& api_key,
             std::chrono::steady_clock::time_point deadline, const std::atomic_bool& cancel);

struct Match {
    int id{};
    std::string name;
    int year{};
    s64 release{};
    bool verified{};
};

std::string AutocompletePath(std::string_view term);
std::vector<Match> ParseSearch(const std::string& body);

// The entry to use for a title, or -1: an entry of the year a trailing "(2026)" names, else an
// exact name match (verified first), else SteamGridDB's first. prefer_newest picks the newest entry
// of that name instead, since remakes share the name of the original.
int BestMatch(const std::vector<Match>& matches, std::string_view title, bool prefer_newest);

// The title without a trailing "(2026)", which SteamGridDB does not have in its names.
std::string SearchTerm(std::string_view title);

// The SteamGridDB game the user chose for a program, or 0 to look it up by name.
int ChosenGame(u64 program_id);
void SetChosenGame(u64 program_id, int game_id);

// Set when the user removed a program's looked up artwork, so automatic lookups leave it alone.
bool ArtworkDeclined(u64 program_id);
void SetArtworkDeclined(u64 program_id, bool declined);

} // namespace SteamGridDb
