// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>

#include <openssl/evp.h>

#include "common/nextendo.h"
#include "common/nextendo_switch2.h"

namespace Common::Nextendo {

namespace {

constexpr std::array Switch2Titles{
    Switch2Title{0x0400C3F00006E000, "Mario Kart World", "t-e96531c6-lp1", "1.8.0", ""},
    Switch2Title{0x0400486024DEC000, "The Legend of Zelda: Ocarina of Time", "t-12f3952d-lp1",
                 "1.1.1", "nextrupees.user"},
};

// nextendo-npln-class2-ca-g3.pem, SHA-256
// D7:6B:F8:D0:D7:A1:CD:81:87:4B:20:31:41:71:DE:9E:CB:64:86:48:37:D6:84:AB:68:98:31:A7:2B:6C:0A:01.
constexpr std::string_view NplnRootBase64 =
    "MIIDTTCCAjWgAwIBAgIUE3VUzsBqRzJr4mmR57zFDNFE8QkwDQYJKoZIhvcNAQEL"
    "BQAwNjEhMB8GA1UEAwwYTmludGVuZG8gQ2xhc3MgMiBDQSAtIEczMREwDwYDVQQK"
    "DAhOaW50ZW5kbzAeFw0yNjA2MjgxNDMyNTZaFw0zNjA2MjUxNDMyNTZaMDYxITAf"
    "BgNVBAMMGE5pbnRlbmRvIENsYXNzIDIgQ0EgLSBHMzERMA8GA1UECgwITmludGVu"
    "ZG8wggEiMA0GCSqGSIb3DQEBAQUAA4IBDwAwggEKAoIBAQDX9qd+gMkWxSW6swys"
    "IoKYpstpveisbdpRo/t8VMcC/Jp2kJtMo7kbYZkNxPQ6i8rnQe+vajWm9eXH7iac"
    "YrRwwKkcxhlRUgHbIxhprOiBKORNv4BMvBPQP2kBeyMVbM4jq15Ym0IdJ/CzvqW2"
    "n0Piievi+060MabftCHph5CRynmh/WUdRYG84z+fVTKqoQlUjbTZVLpWpSFPfQY7"
    "31KEeIlPmm/RsFp8z52hxvmMqZ9PkH3ygc9GghsLFmVjfW041npchn08YvFz7Bcj"
    "tcPLypnjal7q0DR6R0UZeN7A2/OvfhtJxbHC948cEnkzm7XQu0EUKCYuidlO37CU"
    "9xZTAgMBAAGjUzBRMB0GA1UdDgQWBBSDzEjsXmuITcjV0HYchd3/9odp1TAfBgNV"
    "HSMEGDAWgBSDzEjsXmuITcjV0HYchd3/9odp1TAPBgNVHRMBAf8EBTADAQH/MA0G"
    "CSqGSIb3DQEBCwUAA4IBAQBFZeIZGGVae0Q7szj1wB1pgi8cevmMNRQPqt1hAu6W"
    "6IpJobU5Hvt0o046J+3Mcw2ML5ZTbgy9ad0k0dOXmJoahQxQ5pcOzTYV1ljSRBPF"
    "SVwm35fGNFnd3GMW3768VVzTO/VBSUyik2KSTveAfTJv/e6D6GM5Vm+1zbYqUJ08"
    "hzH4wHw3ZWkNAAR5lfRjmQeouIyKzkOZxEvO/874QdSNRu9Hw4KM+5SCTWMo6SPo"
    "sbr0bZDNwV3KaGV1ECxwz7yL5020yfGF0HUOr8PKwoqDSIzV/JOMHjh+bh5CxjlD"
    "Brs/F2G+Pi5J7ye5ZSJ/r3dISgTau1Ig810gPki1OFIF";

} // namespace

const Switch2Title* FindSwitch2Title(u64 program_id) {
    const u64 application = program_id & ~u64{0xFFF};
    const auto it = std::ranges::find_if(Switch2Titles, [application](const auto& title) {
        return title.program_id == application;
    });
    return it == Switch2Titles.end() ? nullptr : &*it;
}

std::string_view MissingSwitch2Scope(u64 program_id, const Account& account) {
    const auto* title = FindSwitch2Title(program_id);
    if (title == nullptr || title->scope.empty() || HasGrantedScope(account, title->scope)) {
        return {};
    }
    return title->scope;
}

std::vector<u8> NplnRootCertificate() {
    static_assert(NplnRootBase64.size() % 4 == 0 && !NplnRootBase64.ends_with('='));
    std::vector<u8> der(NplnRootBase64.size() / 4 * 3);
    const int size =
        EVP_DecodeBlock(der.data(), reinterpret_cast<const unsigned char*>(NplnRootBase64.data()),
                        static_cast<int>(NplnRootBase64.size()));
    der.resize(static_cast<std::size_t>(std::max(size, 0)));
    return der;
}

} // namespace Common::Nextendo
