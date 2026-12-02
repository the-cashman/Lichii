// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <map>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "core/hle/result.h"
#include "core/hle/service/ssl/ssl_types.h"

namespace Core {
class System;
}

namespace Service::SSL {

class CertStore {
public:
    struct Certificate {
        TrustedCertStatus status;
        std::vector<u8> der_data;
    };

    explicit CertStore(Core::System& system);
    /// The store with these system certificates. For tests.
    explicit CertStore(std::map<CaCertificateId, Certificate> certs);
    ~CertStore();

    Result GetCertificates(u32* out_num_entries, std::span<u8> out_data,
                           std::span<const CaCertificateId> certificate_ids);
    Result GetCertificateBufSize(u32* out_size, u32* out_num_entries,
                                 std::span<const CaCertificateId> certificate_ids);

private:
    /// provider: whether the network provider's root replaces the stock one, read once per request
    /// because the provider can be turned on or off while a game runs.
    template <typename F>
    void ForEachCertificate(std::span<const CaCertificateId> certs, bool provider, F&& f);
    void LogRequest(std::string_view call, std::span<const CaCertificateId> certificate_ids,
                    bool provider);
    Result GetCertificateBufSize(u32* out_size, u32* out_num_entries,
                                 std::span<const CaCertificateId> certificate_ids, bool provider);

private:
    void AddTestCa();

    std::map<CaCertificateId, Certificate> m_certs;
    /// The host redirect's CA (online_redirect_ca), under an id no system certificate uses. It
    /// is in every list the store hands out: titles that run TLS in-process build their trust
    /// store from these lists, whatever ids they ask for.
    std::optional<std::pair<const CaCertificateId, Certificate>> m_test_ca;
    /// The network provider's root for its NPLN servers. While the provider is on, it takes the
    /// place of the stock NintendoClass2CAG3, which has the same name, and is in every list for the
    /// same reason as m_test_ca.
    std::pair<const CaCertificateId, Certificate> m_provider_ca;
};

} // namespace Service::SSL
