// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string_view>
#include <vector>

#include "common/common_types.h"

// Switch 2 titles on Nextendo Network (wiki.nextendo.network/developers, "NPLN games" and
// "Switch 2 emulators and recomps"). They use NPLN only: gRPC over TLS to the title's tenant host
// <tenant>.lp1.t.npln.srv.nintendo.net, which the *.nintendo.net rule already sends to the server.
namespace Common::Nextendo {

struct Account;

struct Switch2Title {
    u64 program_id;
    std::string_view name;
    std::string_view tenant;
    // The one version the servers accept. The signed game catalogue lists no Switch 2 title.
    std::string_view version;
    // A scope the sign-in needs besides game.matchmaking, empty when none. The player also turns
    // the service on in the Nextendo App, which Lichii can't see.
    std::string_view scope;
};

// The title of program_id or of its application (updates), else null.
const Switch2Title* FindSwitch2Title(u64 program_id);

// The scope the account's sign-in lacks for program_id, else empty.
std::string_view MissingSwitch2Scope(u64 program_id, const Account& account);

// Nextendo's "Nintendo Class 2 CA - G3", which signs its NPLN servers, as DER. Titles that run
// TLS in their own OpenSSL (Mario Kart World) trust the system's built-in certificates, so the
// certificate store serves this root in place of the stock one while online play is on. Pinned
// from wiki.nextendo.network/integration ("Root certificates"), valid until 2036-06-25.
std::vector<u8> NplnRootCertificate();

} // namespace Common::Nextendo
