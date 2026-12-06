// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/settings.h"
#include "core/launch_params.h"

namespace {
Core::LaunchParams Parse(std::vector<std::string> args) {
    std::vector<char*> argv;
    for (auto& arg : args) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    return Core::ParseLaunchParams(static_cast<int>(args.size()), argv.data());
}

std::optional<std::string> Information(std::vector<std::string> args) {
    std::vector<char*> argv;
    for (auto& arg : args) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    return Core::LaunchInformationText(static_cast<int>(args.size()), argv.data());
}
} // namespace

TEST_CASE("LaunchInformationText answers -h and --help", "[core][launch_params]") {
    for (const char* option : {"-h", "--help"}) {
        const auto text = Information({"lichii", option});
        REQUIRE(text.has_value());
        CHECK(text->starts_with("Usage: lichii [options] <filename>\n"));
        CHECK(text->find("-h, --help            Display this help and exit\n") !=
              std::string::npos);
    }
}

TEST_CASE("LaunchInformationText answers -v and --version", "[core][launch_params]") {
    for (const char* option : {"-v", "--version"}) {
        const auto text = Information({"lichii", option});
        REQUIRE(text.has_value());
        CHECK(text->starts_with("Lichii "));
        CHECK(text->ends_with("\n"));
        CHECK(text->find("Usage:") == std::string::npos);
    }
}

TEST_CASE("LaunchInformationText finds the option among other arguments", "[core][launch_params]") {
    CHECK(Information({"lichii", "game.nsp", "-h"}).has_value());
    CHECK(Information({"lichii", "-f", "-g", "game.nsp", "--version"}).has_value());
    // -u takes a name without a system to look it up in.
    CHECK(Information({"lichii", "-u", "Alice", "-v"}).has_value());
    const auto both = Information({"lichii", "-v", "-h"});
    REQUIRE(both.has_value());
    CHECK(both->starts_with("Lichii "));
    CHECK(both->find("Usage: lichii") != std::string::npos);
}

TEST_CASE("-d and --debug take a GDB stub port from 1 to 65535", "[core][launch_params]") {
    CHECK(Parse({"lichii", "-d", "6545"}).override_gdb_port == 6545);
    CHECK(Parse({"lichii", "--debug", "1", "-g", "game.nsp"}).override_gdb_port == 1);
    CHECK(Parse({"lichii", "--debug=65535"}).override_gdb_port == 65535);
    CHECK_FALSE(Parse({"lichii"}).override_gdb_port.has_value());
    for (const char* port : {"0", "65536", "-1", "12x", "port", ""}) {
        CHECK_FALSE(Parse({"lichii", "-d", port}).override_gdb_port.has_value());
    }
}

TEST_CASE("-d runs the GDB stub without changing the saved settings", "[core][launch_params]") {
    const bool saved_enabled = Settings::values.use_gdbstub.GetValue();
    const u16 saved_port = Settings::values.gdbstub_port.GetValue();
    Settings::values.use_gdbstub = false;
    CHECK_FALSE(Settings::IsGdbStubEnabled());
    CHECK(Settings::GdbStubPort() == Settings::values.gdbstub_port.GetValue());

    Core::ApplyLaunchParams(Parse({"lichii", "-d", "7000"}));
    CHECK(Settings::IsGdbStubEnabled());
    CHECK(Settings::GdbStubPort() == 7000);
    CHECK_FALSE(Settings::values.use_gdbstub.GetValue());
    CHECK(Settings::values.gdbstub_port.GetValue() == saved_port);

    Settings::values.use_gdbstub = saved_enabled;
}

TEST_CASE("LaunchInformationText leaves other launches to the frontend", "[core][launch_params]") {
    CHECK_FALSE(Information({"lichii"}).has_value());
    CHECK_FALSE(Information({"lichii", "game.nsp"}).has_value());
    CHECK_FALSE(Information({"lichii", "-f", "-g", "game.nsp"}).has_value());
    CHECK_FALSE(Information({"lichii", "-qlaunch"}).has_value());
    CHECK_FALSE(Information({"lichii", "--unknown-option"}).has_value());
    // --program and -x read the next argument, which a last option does not have.
    CHECK_FALSE(Information({"lichii", "--program"}).has_value());
    CHECK_FALSE(Information({"lichii", "-x"}).has_value());
    // Each parse starts over, after one that stopped part way.
    CHECK(Information({"lichii", "--help"}).has_value());
}
