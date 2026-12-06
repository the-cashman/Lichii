// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "tests/common/temp_dir.h"

// One process per test case: the log backend is made once per process.
TEST_CASE("Lines logged from several threads all reach the log file whole",
          "[common][logging]") {
    const Tests::TempDir dir{"lichii-log-threads-test"};
    Common::FS::SetEdenPath(Common::FS::EdenPath::LogDir, dir.Path());
    // The file backend replaces the user's name in every line, which could rewrite the lines
    // this test reads back.
    const bool censor = Settings::values.censor_username.GetValue();
    Settings::values.censor_username.SetValue(false);
    SCOPE_EXIT {
        Settings::values.censor_username.SetValue(censor);
    };
    Common::Log::Initialize();
    Common::Log::Start();

    constexpr int Threads = 4;
    constexpr int Lines = 2000;
    std::vector<std::thread> threads;
    for (int thread = 0; thread < Threads; ++thread) {
        threads.emplace_back([thread] {
            for (int line = 0; line < Lines; ++line) {
                LOG_INFO(Log, "log threads marker {} {}", thread, line);
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    Common::Log::Flush();

    // Every (thread, line) pair exactly once, each line ending with its marker and numbers.
    std::vector<int> seen(Threads * Lines, 0);
    int malformed = 0;
    std::ifstream in{Common::Log::FilePath(), std::ios::binary};
    for (std::string text; std::getline(in, text);) {
        const auto at = text.find("log threads marker ");
        if (at == std::string::npos) {
            continue;
        }
        int thread = -1;
        int line = -1;
        int end = 0;
        if (!text.empty() && text.back() == '\r') {
            text.pop_back();
        }
        const std::string tail = text.substr(at);
        if (std::sscanf(tail.c_str(), "log threads marker %d %d%n", &thread, &line, &end) != 2 ||
            static_cast<std::size_t>(end) != tail.size() || thread < 0 || thread >= Threads ||
            line < 0 || line >= Lines) {
            ++malformed;
            continue;
        }
        ++seen[static_cast<std::size_t>(thread * Lines + line)];
    }
    CHECK(malformed == 0);
    CHECK(std::ranges::all_of(seen, [](int count) { return count == 1; }));
}
