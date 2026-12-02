// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>
#include <map>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/nextendo_switch2.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/hle/service/ssl/cert_store.h"
#include "core/internal_network/local_redirect.h"

namespace SSL = Service::SSL;
using SSL::CaCertificateId;

namespace {

using Entry = std::pair<CaCertificateId, std::vector<u8>>;

// Without the host redirect's CA, which would be in every list.
void ResetSettings() {
    Settings::values.nextendo_enabled = false;
    Settings::values.online_service_redirect.SetValue(false);
    Settings::values.online_redirect_ca.SetValue({});
    Network::LocalRedirect::Configure();
}

std::map<CaCertificateId, SSL::CertStore::Certificate> StockCertificates() {
    constexpr auto Trusted = SSL::TrustedCertStatus::EnabledTrusted;
    return {
        {CaCertificateId::NintendoCAG3, {Trusted, {0x11}}},
        {CaCertificateId::NintendoClass2CAG3, {Trusted, {0x22, 0x22}}},
        {CaCertificateId::AmazonRootCA1, {Trusted, {0x33, 0x33, 0x33}}},
    };
}

std::vector<Entry> Certificates(SSL::CertStore& store, std::vector<CaCertificateId> ids) {
    u32 size = 0;
    u32 count = 0;
    REQUIRE(store.GetCertificateBufSize(&size, &count, ids).IsSuccess());
    std::vector<u8> buffer(size);
    REQUIRE(store.GetCertificates(&count, buffer, ids).IsSuccess());
    std::vector<Entry> entries;
    for (u32 i = 0; i < count; ++i) {
        SSL::BuiltInCertificateInfo info;
        std::memcpy(&info, buffer.data() + i * sizeof(info), sizeof(info));
        REQUIRE(info.status == SSL::TrustedCertStatus::EnabledTrusted);
        entries.emplace_back(info.cert_id,
                             std::vector<u8>(buffer.begin() + info.der_offset,
                                             buffer.begin() + info.der_offset + info.der_size));
    }
    SSL::BuiltInCertificateInfo terminator;
    std::memcpy(&terminator, buffer.data() + count * sizeof(terminator), sizeof(terminator));
    REQUIRE(terminator.cert_id == CaCertificateId::All);
    return entries;
}

} // namespace

TEST_CASE("CertStore: the stock certificates while online play is off", "[core]") {
    ResetSettings();
    SSL::CertStore store{StockCertificates()};
    REQUIRE(Certificates(store, {CaCertificateId::All}) ==
            std::vector<Entry>{{CaCertificateId::NintendoCAG3, {0x11}},
                               {CaCertificateId::NintendoClass2CAG3, {0x22, 0x22}},
                               {CaCertificateId::AmazonRootCA1, {0x33, 0x33, 0x33}}});
    REQUIRE(Certificates(store, {CaCertificateId::NintendoClass2CAG3}) ==
            std::vector<Entry>{{CaCertificateId::NintendoClass2CAG3, {0x22, 0x22}}});
    REQUIRE(Certificates(store, {CaCertificateId::AmazonRootCA1}) ==
            std::vector<Entry>{{CaCertificateId::AmazonRootCA1, {0x33, 0x33, 0x33}}});
}

TEST_CASE("CertStore: the provider's NPLN root replaces the stock one while online play is on",
          "[core]") {
    // A store made while the provider was off follows it being turned on during the game.
    ResetSettings();
    SCOPE_EXIT {
        Settings::values.nextendo_enabled = false;
    };
    SSL::CertStore store{StockCertificates()};
    Settings::values.nextendo_enabled = true;
    const Entry root{CaCertificateId::NintendoClass2CAG3, Common::Nextendo::NplnRootCertificate()};

    REQUIRE(Certificates(store, {CaCertificateId::All}) ==
            std::vector<Entry>{root,
                               {CaCertificateId::NintendoCAG3, {0x11}},
                               {CaCertificateId::AmazonRootCA1, {0x33, 0x33, 0x33}}});
    REQUIRE(Certificates(store, {CaCertificateId::NintendoClass2CAG3}) == std::vector<Entry>{root});
    // Titles that run TLS themselves build their store from whatever list they ask for.
    REQUIRE(Certificates(store, {CaCertificateId::NintendoCAG3}) ==
            std::vector<Entry>{root, {CaCertificateId::NintendoCAG3, {0x11}}});

    Settings::values.nextendo_enabled = false;
    REQUIRE(Certificates(store, {CaCertificateId::NintendoClass2CAG3}) ==
            std::vector<Entry>{{CaCertificateId::NintendoClass2CAG3, {0x22, 0x22}}});
}
