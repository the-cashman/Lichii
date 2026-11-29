// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <deque>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/buffer_cache/texel_view_cache.h"

namespace {

/// A move-only stand-in for vk::BufferView, dereferenced to its raw handle like one, that counts
/// the views alive.
struct FakeView {
    static inline int alive = 0;

    FakeView() = default;
    explicit FakeView(u64 id_) : id{id_} {
        ++alive;
    }
    FakeView(FakeView&& other) noexcept : id{std::exchange(other.id, 0)} {}
    FakeView& operator=(FakeView&& other) noexcept {
        if (id != 0) {
            --alive;
        }
        id = std::exchange(other.id, 0);
        return *this;
    }
    FakeView(const FakeView&) = delete;
    FakeView& operator=(const FakeView&) = delete;
    ~FakeView() {
        if (id != 0) {
            --alive;
        }
    }

    [[nodiscard]] u64 operator*() const noexcept {
        return id;
    }

    u64 id{};
};

using Cache = VideoCommon::TexelViewCache<FakeView>;

/// What the buffer does with the handles a sweep drops: keep them for later destruction.
struct Retired {
    std::vector<FakeView> views;

    void operator()(FakeView&& view) {
        views.push_back(std::move(view));
    }
};

/// The buffer cache's delayed destruction ring, which keeps a swept handle for eight ticks.
struct Ring {
    static constexpr u64 KEEP_TICKS = 8;

    std::deque<std::pair<FakeView, u64>> views;

    void Push(FakeView&& view, u64 tick) {
        views.emplace_back(std::move(view), tick);
    }

    void Tick(u64 now) {
        while (!views.empty() && views.front().second + KEEP_TICKS <= now) {
            views.pop_front();
        }
    }

    [[nodiscard]] size_t Size() const noexcept {
        return views.size();
    }
};

} // namespace

TEST_CASE("Texel views at offsets that move every frame stay bounded",
          "[video_core][texel_view_cache]") {
    FakeView::alive = 0;
    {
        Cache cache;
        Retired retired;
        constexpr u64 frames = 20000;
        constexpr u64 draws_per_frame = 24;
        constexpr u64 frames_in_flight = 3;
        u64 next_id = 1;
        size_t peak = 0;
        for (u64 frame = 0; frame < frames; ++frame) {
            const u64 completed = frame >= frames_in_flight ? frame - frames_in_flight : 0;
            const auto is_free = [completed](u64 stamp) { return stamp < completed; };
            for (u64 draw = 0; draw < draws_per_frame; ++draw) {
                const u64 offset = (frame * draws_per_frame + draw) * 192;
                if (!cache.Find(offset, 192, 100, frame)) {
                    cache.Insert(offset, 192, 100, frame, FakeView{next_id++}, is_free, retired);
                }
            }
            peak = (std::max)(peak, cache.Size());
        }
        // Without eviction this is 480000 views, close to the ~523k NVIDIA's view table holds.
        CHECK(next_id - 1 == frames * draws_per_frame);
        CHECK(peak <= 2 * (frames_in_flight + 2) * draws_per_frame + Cache::MIN_SWEEP_SIZE);
        CHECK(FakeView::alive == static_cast<int>(cache.Size() + retired.views.size()));
    }
    CHECK(FakeView::alive == 0);
}

TEST_CASE("Texel views the GPU may still use are kept", "[video_core][texel_view_cache]") {
    Cache cache;
    Retired retired;
    const auto nothing_free = [](u64) { return false; };
    for (u64 i = 0; i < 1000; ++i) {
        cache.Insert(i * 16, 16, 98, i, FakeView{i + 1}, nothing_free, retired);
    }
    CHECK(cache.Size() == 1000);
    CHECK(retired.views.empty());
    for (u64 i = 0; i < 1000; ++i) {
        const Cache::BoundView view = cache.Find(i * 16, 16, 98, 1000);
        REQUIRE(view);
        CHECK(view.handle == i + 1);
        CHECK(view.stamp->last_use == 1000);
    }
}

TEST_CASE("A texel view used again keeps its handle across sweeps",
          "[video_core][texel_view_cache]") {
    Cache cache;
    Retired retired;
    const auto older_than = [](u64 limit) { return [limit](u64 stamp) { return stamp < limit; }; };
    cache.Insert(0, 64, 100, 0, FakeView{1}, older_than(0), retired);
    u64 id = 2;
    for (u64 stamp = 1; stamp < 10 * Cache::MIN_SWEEP_SIZE; ++stamp) {
        REQUIRE(cache.Find(0, 64, 100, stamp));
        cache.Insert(stamp * 64, 64, 100, stamp, FakeView{id++}, older_than(stamp), retired);
    }
    const Cache::BoundView kept = cache.Find(0, 64, 100, 0);
    REQUIRE(kept);
    CHECK(kept.handle == 1);
    CHECK_FALSE(cache.Find(64, 64, 100, 0));
    CHECK_FALSE(cache.Find(0, 64, 98, 0));
    CHECK_FALSE(cache.Find(0, 32, 100, 0));
}

TEST_CASE("A sweep on the failure path drops what the GPU finished",
          "[video_core][texel_view_cache]") {
    Cache cache;
    Retired retired;
    u64 id = 1;
    const auto nothing_free = [](u64) { return false; };
    for (u64 stamp = 0; stamp < Cache::MIN_SWEEP_SIZE; ++stamp) {
        cache.Insert(stamp * 16, 16, 100, stamp, FakeView{id++}, nothing_free, retired);
    }
    const size_t full = cache.Size();
    REQUIRE(full == Cache::MIN_SWEEP_SIZE);
    CHECK(cache.Sweep(0, nothing_free, retired) == 0);
    CHECK(cache.Size() == full);

    const auto before_newest = [](u64 stamp) { return stamp < Cache::MIN_SWEEP_SIZE - 1; };
    CHECK(cache.Sweep(Cache::MIN_SWEEP_SIZE, before_newest, retired) == Cache::MIN_SWEEP_SIZE - 1);
    REQUIRE(cache.Size() == 1);
    CHECK(retired.views.size() == Cache::MIN_SWEEP_SIZE - 1);
    CHECK(cache.Find((Cache::MIN_SWEEP_SIZE - 1) * 16, 16, 100, Cache::MIN_SWEEP_SIZE - 1));

    const auto up_to_newest = [](u64 stamp) { return stamp <= Cache::MIN_SWEEP_SIZE - 1; };
    CHECK(cache.Sweep(Cache::MIN_SWEEP_SIZE + 1, up_to_newest, retired) == 1);
    CHECK(cache.Size() == 0);
    CHECK(retired.views.size() == Cache::MIN_SWEEP_SIZE);
    CHECK(FakeView::alive == static_cast<int>(retired.views.size()));
}

TEST_CASE("A tick that completes between the bind and the record keeps the view",
          "[video_core][texel_view_cache]") {
    // A draw binds its texel view at tick 4. The render target update inside the same configure
    // finishes tick 4, and the draw is recorded at tick 5. The bind's stamp would then read as
    // finished while the draw still reads the view, so the binding holds the stamp and the draw
    // refreshes it where its binding is recorded, and a view stamped in the sweep's own tick is
    // never dropped.
    const auto finished_through = [](u64 tick) {
        return [tick](u64 stamp) { return stamp <= tick; };
    };
    constexpr u64 bind_tick = 4;
    constexpr u64 record_tick = 5;

    // Without the refresh, the sweep in the next tick drops the view the draw is about to read.
    {
        Cache cache;
        Retired retired;
        cache.Insert(0, 2112, 100, bind_tick, FakeView{1}, finished_through(3), retired);
        CHECK(cache.Sweep(record_tick, finished_through(bind_tick), retired) == 1);
        CHECK(retired.views.size() == 1);
    }

    // With it, neither the finished tick before nor a driver that reports the record's own tick as
    // finished drops the view, and the held stamp stays writable after a sweep would have dropped
    // the entry.
    Cache cache;
    Retired retired;
    const Cache::BoundView bound =
        cache.Insert(0, 2112, 100, bind_tick, FakeView{2}, finished_through(3), retired);
    bound.stamp->last_use = record_tick;
    CHECK(cache.Sweep(record_tick, finished_through(bind_tick), retired) == 0);
    CHECK(cache.Sweep(record_tick, finished_through(record_tick), retired) == 0);
    REQUIRE(cache.Find(0, 2112, 100, record_tick));

    // Once the draw has finished, the entry goes and its handle is retired rather than destroyed.
    CHECK(cache.Sweep(record_tick + 2, finished_through(record_tick + 1), retired) == 1);
    CHECK(cache.Size() == 0);
    CHECK(retired.views.size() == 1);

    // A binding whose entry a sweep dropped keeps its stamp alive to be refreshed.
    const Cache::BoundView dropped = cache.Insert(0, 2112, 100, record_tick + 3, FakeView{3},
                                                  finished_through(record_tick + 3), retired);
    CHECK(cache.Sweep(record_tick + 6, finished_through(record_tick + 6), retired) == 1);
    dropped.stamp->last_use = record_tick + 7;
    CHECK(dropped.stamp->last_use == record_tick + 7);
}

TEST_CASE("A long compute-only run keeps the held stamps bounded",
          "[video_core][texel_view_cache]") {
    // Every dispatch binds four texel buffers at offsets that move, and the queue is acquired again
    // for the next one. Restamping at the dispatch's record boundary releases the batch, so a run
    // that only ever dispatches holds at most one batch's stamps and view objects; a queue that
    // neither restamps nor clears retains every binding it was ever handed.
    FakeView::alive = 0;
    Cache cache;
    Ring ring;
    VideoCommon::TexelViewStamps stamps;
    constexpr u64 dispatches = 100000;
    constexpr u64 bindings = 4;
    constexpr u64 frames_in_flight = 3;
    u64 next_id = 1;
    size_t peak_stamps = 0;
    size_t peak_alive = 0;
    for (u64 dispatch = 0; dispatch < dispatches; ++dispatch) {
        const u64 completed = dispatch >= frames_in_flight ? dispatch - frames_in_flight : 0;
        const auto is_free = [completed](u64 stamp) { return stamp < completed; };
        const auto retire = [&ring, dispatch](FakeView&& view) {
            ring.Push(std::move(view), dispatch);
        };
        stamps.Clear();
        for (u64 binding = 0; binding < bindings; ++binding) {
            const u64 offset = (dispatch * bindings + binding) * 2112;
            Cache::BoundView view = cache.Find(offset, 2112, 100, dispatch);
            if (!view) {
                view =
                    cache.Insert(offset, 2112, 100, dispatch, FakeView{next_id++}, is_free, retire);
            }
            stamps.Add(view.stamp);
        }
        stamps.Restamp(dispatch);
        ring.Tick(dispatch);
        peak_stamps = (std::max)(peak_stamps, stamps.Size());
        peak_alive = (std::max)(peak_alive, static_cast<size_t>(FakeView::alive));
    }
    CHECK(stamps.Size() == 0);
    CHECK(peak_stamps <= bindings);
    // The cache keeps the views in flight, the ring the handles it swept; neither grows with the
    // number of dispatches, where retaining every binding would reach 400000 view objects.
    CHECK(peak_alive <= 2 * bindings * (frames_in_flight + 2) + Cache::MIN_SWEEP_SIZE +
                            Ring::KEEP_TICKS * bindings);
    CHECK(FakeView::alive == static_cast<int>(cache.Size() + ring.Size()));
}
