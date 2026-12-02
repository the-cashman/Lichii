// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cmath>
#include <functional>

#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/nx2_fe_dynamic.h"

namespace {
using Service::Nx2FeDynamic::Controller;

struct Run {
    double real{};      ///< sum of frame times (release to release)
    double credited{};  ///< sum of 1000 / target the frames ran with
    double min_frame{1e9};
    double max_frame{};
};

// The game works work(i) ms after each release, then presents; the controller holds the present.
Run Simulate(Controller& c, int frames, const std::function<double(int)>& work) {
    Run run;
    auto step = c.Update(0.0);
    double release = step.release_ms;
    u32 target = step.target;
    for (int i = 0; i < frames; ++i) {
        run.credited += 1000.0 / target;
        step = c.Update(release + work(i));
        const double frame = step.release_ms - release;
        run.real += frame;
        run.min_frame = (std::min)(run.min_frame, frame);
        run.max_frame = (std::max)(run.max_frame, frame);
        release = step.release_ms;
        target = step.target;
    }
    return run;
}
} // namespace

TEST_CASE("FE dynamic: steady work is paced evenly and keeps time", "[core][nx2_fe_dynamic]") {
    Controller c{30, 120};
    const auto run = Simulate(c, 6000, [](int) { return 9.1; });
    CHECK(std::abs(run.real - run.credited) < 5.0); // over ~58 s
    CHECK(c.Rate() > 100.0);
    CHECK(c.Rate() < 106.0);
    CHECK(run.max_frame - run.min_frame < 1.5);
}

TEST_CASE("FE dynamic: never faster than max, never a frame shorter than its hold",
          "[core][nx2_fe_dynamic]") {
    Controller c{30, 120};
    const auto run = Simulate(c, 600, [](int) { return 4.0; });
    CHECK(run.min_frame >= 1000.0 / 120 - 1e-6);
    CHECK(c.Current() == 120);
    CHECK(std::abs(run.real - run.credited) < 1.0);
}

TEST_CASE("FE dynamic: follows a change of load and keeps time", "[core][nx2_fe_dynamic]") {
    Controller c{30, 120};
    const auto run = Simulate(c, 1200, [](int i) { return i < 600 ? 8.4 : 14.0; });
    CHECK(std::abs(run.real - run.credited) < 15.0);
    CHECK(c.Rate() < 1000.0 / 14.0);
    CHECK(c.Rate() > 60.0);
}

TEST_CASE("FE dynamic: single slow frames are paid back, not followed", "[core][nx2_fe_dynamic]") {
    Controller c{30, 120};
    const auto run = Simulate(c, 3000, [](int i) { return i % 100 == 0 ? 25.0 : 9.0; });
    CHECK(std::abs(run.real - run.credited) < 15.0);
    CHECK(c.Rate() > 100.0);
}

TEST_CASE("FE dynamic: loads are not caught up", "[core][nx2_fe_dynamic]") {
    Controller c{30, 120};
    Simulate(c, 100, [](int i) { return i == 50 ? 500.0 : 9.0; });
    CHECK(c.ErrorMs() < 10.0);
    CHECK(c.DroppedMs() > 400.0);
    CHECK(c.Current() >= 30);
}

TEST_CASE("FE dynamic: a present that wasn't held doesn't drag the rate down",
          "[core][nx2_fe_dynamic]") {
    Controller c{30, 120};
    double now = 0.0;
    c.Update(now);
    // Presents every 9 ms that nobody holds to the release the controller asked for.
    for (int i = 0; i < 300; ++i) {
        now += 9.0;
        c.Update(now);
    }
    CHECK(c.Rate() > 90.0);
    CHECK(c.Current() > 90);
}
