// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <string>
#include <vector>

#include <fmt/ranges.h>

#include "common/alignment.h"
#include "common/nextendo.h"
#include "common/nextendo_switch2.h"
#include "core/core.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/nca_metadata.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/ssl/cert_store.h"
#include "core/internal_network/local_redirect.h"

namespace Service::SSL {

// https://switchbrew.org/wiki/SSL_services#CertStore

namespace {

std::pair<const CaCertificateId, CertStore::Certificate> ProviderCa() {
    return {CaCertificateId::NintendoClass2CAG3,
            {
                .status = TrustedCertStatus::EnabledTrusted,
                .der_data = Common::Nextendo::NplnRootCertificate(),
            }};
}

} // namespace

CertStore::CertStore(std::map<CaCertificateId, Certificate> certs)
    : m_certs{std::move(certs)}, m_provider_ca{ProviderCa()} {
    AddTestCa();
}

void CertStore::AddTestCa() {
    if (const auto test_ca = Network::LocalRedirect::TestCa(); !test_ca.empty()) {
        constexpr auto TestCaId = static_cast<CaCertificateId>(0x7FFF0001);
        m_test_ca.emplace(TestCaId, Certificate{
                                        .status = TrustedCertStatus::EnabledTrusted,
                                        .der_data = {test_ca.begin(), test_ca.end()},
                                    });
    }
}

CertStore::CertStore(Core::System& system) : m_provider_ca{ProviderCa()} {
    constexpr u64 CertStoreDataId = 0x0100000000000800ULL;

    AddTestCa();

    auto& fsc = system.GetFileSystemController();

    // Attempt to load certificate data from storage
    const auto nca =
        fsc.GetSystemNANDContents()->GetEntry(CertStoreDataId, FileSys::ContentRecordType::Data);
    if (!nca) {
        return;
    }
    const auto romfs = nca->GetRomFS();
    if (!romfs) {
        return;
    }
    const auto extracted = FileSys::ExtractRomFS(romfs);
    if (!extracted) {
        LOG_ERROR(Service_SSL, "CertStore could not be extracted, corrupt RomFS?");
        return;
    }
    const auto cert_store_file = extracted->GetFile("ssl_TrustedCerts.bdf");
    if (!cert_store_file) {
        LOG_ERROR(Service_SSL, "Failed to find trusted certificates in CertStore");
        return;
    }

    // Read and verify the header.
    CertStoreHeader header;
    cert_store_file->ReadObject(std::addressof(header));

    if (header.magic != Common::MakeMagic('s', 's', 'l', 'T')) {
        LOG_ERROR(Service_SSL, "Invalid certificate store magic");
        return;
    }

    // Ensure the file can contains the number of entries it says it does.
    const u64 expected_size = sizeof(header) + sizeof(CertStoreEntry) * header.num_entries;
    const u64 actual_size = cert_store_file->GetSize();
    if (actual_size < expected_size) {
        LOG_ERROR(Service_SSL, "Size mismatch, expected at least {} bytes, got {}", expected_size,
                  actual_size);
        return;
    }

    // Read entries.
    std::vector<CertStoreEntry> entries(header.num_entries);
    cert_store_file->ReadArray(entries.data(), header.num_entries, sizeof(header));

    // Insert into memory store.
    for (const auto& entry : entries) {
        m_certs.emplace(entry.certificate_id,
                        Certificate{
                            .status = entry.certificate_status,
                            .der_data = cert_store_file->ReadBytes(
                                entry.der_size, entry.der_offset + sizeof(header)),
                        });
    }
}

CertStore::~CertStore() = default;

template <typename F>
void CertStore::ForEachCertificate(std::span<const CaCertificateId> certificate_ids, bool provider,
                                   F&& f) {
    if (m_test_ca) {
        f(*m_test_ca);
    }
    if (provider) {
        f(m_provider_ca);
    }
    const auto replaced = [this, provider](const CaCertificateId id) {
        return provider && id == m_provider_ca.first;
    };
    if (certificate_ids.size() == 1 && certificate_ids.front() == CaCertificateId::All) {
        for (const auto& entry : m_certs) {
            if (!replaced(entry.first)) {
                f(entry);
            }
        }
    } else {
        for (const auto certificate_id : certificate_ids) {
            const auto entry = m_certs.find(certificate_id);
            if (entry == m_certs.end() || replaced(certificate_id)) {
                continue;
            }
            f(*entry);
        }
    }
}

void CertStore::LogRequest(std::string_view call, std::span<const CaCertificateId> certificate_ids,
                           bool provider) {
    std::vector<s32> requested;
    for (const auto certificate_id : certificate_ids) {
        requested.push_back(static_cast<s32>(certificate_id));
    }
    std::vector<s32> returned;
    this->ForEachCertificate(certificate_ids, provider, [&](const auto& entry) {
        returned.push_back(static_cast<s32>(entry.first));
    });
    LOG_INFO(Service_SSL, "{}: ids [{}] -> {} entries [{}], provider root {}", call,
             fmt::join(requested, ", "), returned.size(), fmt::join(returned, ", "),
             provider ? "added" : "no");
}

Result CertStore::GetCertificates(u32* out_num_entries, std::span<u8> out_data,
                                  std::span<const CaCertificateId> certificate_ids) {
    const bool provider = Common::Nextendo::OnlinePlayActive();
    LogRequest("GetCertificates", certificate_ids, provider);

    // Ensure the buffer is large enough to hold the output.
    u32 required_size;
    R_TRY(this->GetCertificateBufSize(std::addressof(required_size), out_num_entries,
                                      certificate_ids, provider));
    R_UNLESS(out_data.size_bytes() >= required_size, ResultUnknown);

    // Make parallel arrays.
    std::vector<BuiltInCertificateInfo> cert_infos;
    std::vector<u8> der_datas;

    const u32 der_data_offset = (*out_num_entries + 1) * sizeof(BuiltInCertificateInfo);
    u32 cur_der_offset = der_data_offset;

    // Fill output.
    this->ForEachCertificate(certificate_ids, provider, [&](auto& entry) {
        const auto& [status, cur_der_data] = entry.second;
        BuiltInCertificateInfo cert_info{
            .cert_id = entry.first,
            .status = status,
            .der_size = cur_der_data.size(),
            .der_offset = cur_der_offset,
        };

        cert_infos.push_back(cert_info);
        der_datas.insert(der_datas.end(), cur_der_data.begin(), cur_der_data.end());
        cur_der_offset += static_cast<u32>(cur_der_data.size());
    });

    // Append terminator entry.
    cert_infos.push_back(BuiltInCertificateInfo{
        .cert_id = CaCertificateId::All,
        .status = TrustedCertStatus::Invalid,
        .der_size = 0,
        .der_offset = 0,
    });

    // Write to output span.
    std::memcpy(out_data.data(), cert_infos.data(),
                cert_infos.size() * sizeof(BuiltInCertificateInfo));
    std::memcpy(out_data.data() + der_data_offset, der_datas.data(), der_datas.size());

    R_SUCCEED();
}

Result CertStore::GetCertificateBufSize(u32* out_size, u32* out_num_entries,
                                        std::span<const CaCertificateId> certificate_ids) {
    const bool provider = Common::Nextendo::OnlinePlayActive();
    LogRequest("GetCertificateBufSize", certificate_ids, provider);
    return GetCertificateBufSize(out_size, out_num_entries, certificate_ids, provider);
}

Result CertStore::GetCertificateBufSize(u32* out_size, u32* out_num_entries,
                                        std::span<const CaCertificateId> certificate_ids,
                                        bool provider) {
    // Output size is at least the size of the terminator entry.
    *out_size = sizeof(BuiltInCertificateInfo);
    *out_num_entries = 0;

    this->ForEachCertificate(certificate_ids, provider, [&](auto& entry) {
        *out_size += sizeof(BuiltInCertificateInfo);
        *out_size += Common::AlignUp(static_cast<u32>(entry.second.der_data.size()), 4);
        (*out_num_entries)++;
    });

    R_SUCCEED();
}

} // namespace Service::SSL
