// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/nextendo.h"
#include "common/scope_exit.h"
#include "common/settings.h"

TEST_CASE("Nextendo game connections hold and release the speed lock", "[common][nextendo]") {
    auto& config = Settings::values;
    const auto old_nextendo = config.nextendo_enabled.GetValue();
    const auto old_mode = config.current_speed_mode.GetValue();
    const auto old_clock = config.cpu_clock.GetValue();
    const auto old_sync = config.sync_core_speed.GetValue();
    const auto old_host_pacing = config.frame_pacing_mode.GetValue();
    const auto old_limit_global = config.use_speed_limit.UsingGlobal();
    const auto old_percent_global = config.speed_limit.UsingGlobal();
    config.use_speed_limit.SetGlobal(false);
    config.speed_limit.SetGlobal(false);
    const auto old_limit = config.use_speed_limit.GetValue();
    const auto old_percent = config.speed_limit.GetValue();
    SCOPE_EXIT {
        config.nextendo_enabled = old_nextendo;
        config.current_speed_mode = old_mode;
        config.cpu_clock.SetValue(old_clock);
        config.sync_core_speed.SetValue(old_sync);
        config.frame_pacing_mode.SetValue(old_host_pacing);
        config.use_speed_limit.SetValue(old_limit);
        config.speed_limit.SetValue(old_percent);
        config.use_speed_limit.SetGlobal(old_limit_global);
        config.speed_limit.SetGlobal(old_percent_global);
    };

    config.nextendo_enabled = true;
    config.current_speed_mode = Settings::SpeedMode::Standard;
    config.use_speed_limit.SetValue(false);
    config.speed_limit.SetValue(175);
    config.cpu_clock.SetValue(Settings::CpuClock::Overclock);
    config.sync_core_speed.SetValue(true);
    config.frame_pacing_mode.SetValue(Settings::FramePacingMode::Target_30);

    using Connection = Common::Nextendo::GameConnection;
    using Common::Nextendo::GameSpeedLocked;
    const auto start = Connection::Clock::now() - 2 * Connection::Grace;
    std::optional<Connection> stale;
    {
        const Common::Nextendo::GameOnlinePlay online;
        Connection server;
        Connection peer;
        stale.emplace();

        CHECK(Common::Nextendo::OnlinePlayActive());
        CHECK_FALSE(Settings::OnlineSpeedLocked());
        CHECK_FALSE(Settings::SpeedLimitEnabled());
        CHECK(Settings::SpeedLimit() == 175);
        CHECK(Settings::HostFramePacingMode() == Settings::FramePacingMode::Target_30);
        peer.Datagram(false, true, start);
        CHECK_FALSE(GameSpeedLocked(start));

        server.Connect(start);
        CHECK(GameSpeedLocked(start + 10 * Connection::Grace));
        CHECK(Settings::OnlineSpeedLocked());
        CHECK(Settings::SpeedLimitEnabled());
        CHECK(Settings::SpeedLimit() == 100);
        CHECK(Settings::GuestCpuClock() == Settings::CpuClock::Normal);
        CHECK_FALSE(Settings::SyncCoreSpeedEnabled());
        CHECK(Settings::HostFramePacingMode() == Settings::FramePacingMode::Target_Auto);

        Settings::ToggleTurboMode();
        Settings::ToggleSlowMode();
        Settings::ToggleStandardMode();
        Settings::SetSpeedLimitEnabled(false);
        CHECK(config.current_speed_mode.GetValue() == Settings::SpeedMode::Standard);
        CHECK_FALSE(config.use_speed_limit.GetValue());

        config.nextendo_enabled = false;
        CHECK(Common::Nextendo::OnlinePlayActive());
        CHECK(Settings::OnlineSpeedLocked());

        config.current_speed_mode = Settings::SpeedMode::Turbo;
        CHECK(Settings::SpeedLimit() == 100);
        config.current_speed_mode = Settings::SpeedMode::Standard;

        server.Disconnect(start);
        CHECK(GameSpeedLocked(start + Connection::Grace / 2));
        CHECK_FALSE(GameSpeedLocked(start + Connection::Grace));
        CHECK_FALSE(Settings::OnlineSpeedLocked());
        CHECK_FALSE(Settings::SpeedLimitEnabled());
        CHECK(Settings::SpeedLimit() == 175);
        CHECK(Settings::HostFramePacingMode() == Settings::FramePacingMode::Target_30);

        server.Connect(start + Connection::Grace);
        CHECK(Settings::SpeedLimit() == 100);
        server.Connect(start + Connection::Grace);
        peer.Datagram(false, false, start + Connection::Grace);
        peer.Datagram(false, true, start + Connection::Grace);
        server.Disconnect(start + Connection::Grace);
        CHECK_FALSE(GameSpeedLocked(start + 2 * Connection::Grace));
        peer.Datagram(false, true, start + 2 * Connection::Grace);
        CHECK(GameSpeedLocked(start + 2 * Connection::Grace));
        peer.Datagram(false, true, start + 3 * Connection::Grace);
        CHECK_FALSE(GameSpeedLocked(start + 3 * Connection::Grace));
        peer.Datagram(false, false, start + 3 * Connection::Grace);
        CHECK(GameSpeedLocked(start + 3 * Connection::Grace));
    }

    CHECK_FALSE(Common::Nextendo::OnlinePlayActive());
    CHECK_FALSE(Settings::OnlineSpeedLocked());
    CHECK_FALSE(Settings::SpeedLimitEnabled());
    CHECK(Settings::SpeedLimit() == 175);
    CHECK(Settings::GuestCpuClock() == Settings::CpuClock::Overclock);
    CHECK(Settings::SyncCoreSpeedEnabled());
    CHECK(Settings::HostFramePacingMode() == Settings::FramePacingMode::Target_30);
    {
        const Common::Nextendo::GameOnlinePlay offline;
        config.nextendo_enabled = true;
        CHECK_FALSE(Common::Nextendo::OnlinePlayActive());
        CHECK_FALSE(Settings::OnlineSpeedLocked());
        CHECK(Settings::SpeedLimit() == 175);
    }
    CHECK(Common::Nextendo::OnlinePlayActive());
    {
        const Common::Nextendo::GameOnlinePlay next_launch;
        stale->Connect();
        stale->Datagram(true, true);
        CHECK_FALSE(Settings::OnlineSpeedLocked());
    }
}

TEST_CASE("Max FPS caps the host presenter for Switch 1 games only", "[common]") {
    auto& config = Settings::values;
    const auto old_pacing = config.frame_pacing_mode.GetValue();
    const auto old_fps = config.fps_limit.GetValue();
    SCOPE_EXIT {
        config.frame_pacing_mode.SetValue(old_pacing);
        config.fps_limit.SetValue(old_fps);
    };

    config.frame_pacing_mode.SetValue(Settings::FramePacingMode::Target_Auto);
    config.fps_limit.SetValue(0);
    CHECK(Settings::HostFrameRateCap(false) == 0);
    CHECK(Settings::HostFrameRateCap(true) == 0);

    config.fps_limit.SetValue(45);
    CHECK(Settings::HostFrameRateCap(false) == 45);
    CHECK(Settings::HostFrameRateCap(true) == 0);

    config.frame_pacing_mode.SetValue(Settings::FramePacingMode::Target_90);
    CHECK(Settings::HostFrameRateCap(false) == 90);
    CHECK(Settings::HostFrameRateCap(true) == 90);
}
