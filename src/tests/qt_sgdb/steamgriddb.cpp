// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstddef>

#include <QDir>
#include <QTemporaryDir>
#include <QTest>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "lichii/util/steamgriddb.h"

class SteamGridDbTest : public QObject {
    Q_OBJECT

private slots:
    void unreachableProxySkipsLaterUncachedLookups();
};

void SteamGridDbTest::unreachableProxySkipsLaterUncachedLookups() {
    using namespace std::chrono_literals;
    using SteamGridDb::Status;
    const QTemporaryDir temp;
    QVERIFY(temp.isValid());
    Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir,
                           std::filesystem::path{temp.path().toStdU16String()});
    QVERIFY(qputenv("LICHII_SGDB_PROXY", "https://127.0.0.1:0"));
    QVERIFY(QDir{}.mkpath(QStringLiteral(LICHII_TESTS_LOG_DIR)));
    Common::FS::SetEdenPath(Common::FS::EdenPath::LogDir, std::filesystem::path{LICHII_TESTS_LOG_DIR});
    Common::Log::Initialize();
    Common::Log::SetRingCapacity(16);
    const std::atomic_bool cancel{false};
    const auto deadline = std::chrono::steady_clock::now() + 10s;

    QCOMPARE(SteamGridDb::Get("/search/autocomplete/first", {}, deadline, cancel).status,
             Status::ProxyUnavailable);
    const auto expired = std::chrono::steady_clock::time_point{};
    QCOMPARE(SteamGridDb::Get("/search/autocomplete/second", {}, expired, cancel).status,
             Status::ProxyUnavailable);
    QCOMPARE(SteamGridDb::Get("/search/autocomplete/second", "test-key", expired, cancel).status,
             Status::Timeout);
    const auto log = Common::Log::ReadRing(0);
    QCOMPARE(std::ranges::count_if(log, [](const auto& line) {
                 return line.text.find("SteamGridDB proxy failed") != std::string::npos;
             }),
             std::ptrdiff_t{1});
}

QTEST_GUILESS_MAIN(SteamGridDbTest)

#include "steamgriddb.moc"
