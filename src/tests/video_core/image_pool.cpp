// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <deque>
#include <latch>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <random>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/texture_cache/image_pool.h"

namespace {

// Each fake image has an id; its destructor counts how many times that id was destroyed.
std::map<int, int> g_destroyed;

struct FakeImage {
    FakeImage() = default;
    explicit FakeImage(int id_) : id{id_} {}
    FakeImage(FakeImage&& other) noexcept : id{std::exchange(other.id, 0)} {}
    FakeImage& operator=(FakeImage&& other) noexcept {
        Reset();
        id = std::exchange(other.id, 0);
        return *this;
    }
    ~FakeImage() {
        Reset();
    }
    explicit operator bool() const noexcept {
        return id != 0;
    }
    void Reset() noexcept {
        if (id != 0) {
            ++g_destroyed[id];
            id = 0;
        }
    }
    int id = 0;
};

// The allocator fails the allocation numbered g_fail_at (from 0, counted in g_allocations), and
// with g_fail_rest every one after it too (memory that has run out), or none while it is negative.
long g_allocations = 0;
long g_fail_at = -1;
bool g_fail_rest = false;

template <typename T>
struct FailingAllocator {
    using value_type = T;
    FailingAllocator() = default;
    template <typename U>
    FailingAllocator(const FailingAllocator<U>&) noexcept {}
    T* allocate(std::size_t n) {
        const long index = g_allocations++;
        if (g_fail_at >= 0 && (index == g_fail_at || (g_fail_rest && index > g_fail_at))) {
            throw std::bad_alloc{};
        }
        return std::allocator<T>{}.allocate(n);
    }
    void deallocate(T* p, std::size_t n) noexcept {
        std::allocator<T>{}.deallocate(p, n);
    }
    template <typename U>
    bool operator==(const FailingAllocator<U>&) const noexcept {
        return true;
    }
};

using Pool = VideoCommon::ImagePool<FakeImage, int, FailingAllocator>;

constexpr u64 MiB = 1ULL << 20;

// The counters match the entries they count, and every image put is either in the pool exactly
// once or destroyed exactly once.
void CheckConsistent(Pool& pool, int images_put) {
    u64 bytes = 0;
    u64 doomed_bytes = 0;
    std::map<int, int> held;
    for (const auto& entry : pool.entries) {
        bytes += entry.bytes;
        REQUIRE(entry.image);
        ++held[entry.image.id];
    }
    for (const auto& entry : pool.doomed) {
        doomed_bytes += entry.bytes;
        REQUIRE(entry.image);
        ++held[entry.image.id];
    }
    CHECK(pool.bytes == bytes);
    CHECK(pool.doomed_bytes == doomed_bytes);
    CHECK(pool.RetainedBytes() == bytes + doomed_bytes);
    for (int id = 1; id <= images_put; ++id) {
        const int destroyed = g_destroyed.contains(id) ? g_destroyed[id] : 0;
        CHECK(held[id] + destroyed == 1);
    }
}

void Reset() {
    g_destroyed.clear();
    g_allocations = 0;
    g_fail_at = -1;
    g_fail_rest = false;
}

// Puts images first..first + count - 1, of `size` bytes each, under key `id % 3`.
void Fill(Pool& pool, int first, int count, u64 size) {
    for (int id = first; id < first + count; ++id) {
        pool.Put(id % 3, FakeImage{id}, size);
    }
}

// How many allocations `run` makes on a fresh pool set up by `setup`, with none failing.
template <typename Setup, typename Run>
long CountAllocations(Setup setup, Run run) {
    Reset();
    Pool pool{8 * MiB};
    setup(pool);
    const long before = g_allocations;
    run(pool);
    return g_allocations - before;
}

// Fails each allocation `run` makes in turn (and one past them, where none fails), and checks the
// pool after each: once that allocation alone, and once it and every one after it (memory that has
// run out from there on). Returns how many allocations `run` makes.
template <typename Setup, typename Run>
long FailEachAllocation(int images, Setup setup, Run run) {
    const long count = CountAllocations(setup, run);
    for (long k = 0; k <= 2 * count + 1; ++k) {
        Reset();
        {
            Pool pool{8 * MiB};
            setup(pool);
            g_fail_at = g_allocations + k / 2;
            g_fail_rest = k % 2 == 1;
            run(pool);
            g_fail_at = -1;
            g_fail_rest = false;
            CheckConsistent(pool, images);
            // Whatever is left can still be trimmed away completely.
            pool.Trim(0);
            CHECK(pool.entries.empty());
            CHECK(pool.doomed.empty());
            CHECK(pool.bytes == 0);
            CHECK(pool.doomed_bytes == 0);
            CheckConsistent(pool, images);
        }
    }
    return count;
}

} // Anonymous namespace

TEST_CASE("Image pool: a put that cannot allocate destroys the image, counters intact",
          "[video_core][image_pool]") {
    // 64 puts of 1 MiB into an 8 MiB cap: puts past the cap destroy the oldest entry.
    const long injected =
        FailEachAllocation(64, [](Pool&) {}, [](Pool& pool) { Fill(pool, 1, 64, MiB); });
    CHECK(injected > 0);
}

TEST_CASE("Image pool: an entry that cannot be doomed is destroyed at once, counters intact",
          "[video_core][image_pool]") {
    // The old entries expire in one Put; each Doom can allocate.
    const long injected = FailEachAllocation(
        33,
        [](Pool& pool) {
            Fill(pool, 1, 32, MiB / 4);
            for (auto& entry : pool.entries) {
                entry.at -= 2 * Pool::MaxAge;
            }
        },
        [](Pool& pool) { pool.Put(7, FakeImage{33}, MiB / 4); });
    CHECK(injected > 0);
}

TEST_CASE("Image pool: a take that cannot doom what it drops keeps the counters intact",
          "[video_core][image_pool]") {
    // 128 entries of 64 KiB kept (8 MiB); the cap then falls to 128 KiB, so the take's DropOld
    // dooms the oldest 126 before it looks for its key: enough to fill several of the doomed
    // deque's blocks, each Doom that starts one allocating. The image it returns is destroyed with
    // the run.
    constexpr u64 Size = MiB / 16;
    const long allocations = FailEachAllocation(
        128,
        [](Pool& pool) {
            Fill(pool, 1, 128, Size);
            pool.cap = 2 * Size;
        },
        [](Pool& pool) {
            const FakeImage taken = pool.Take(128 % 3);
            CHECK(taken);
        });
    CHECK(allocations > 0);
}

TEST_CASE("Image pool: trimming and destroying what is doomed allocate nothing",
          "[video_core][image_pool]") {
    // 8 MiB kept, then 6 MiB of it doomed: 2 MiB kept, and more doomed than the cap DestroyDoomed
    // is run with, so it goes past its count.
    const auto setup = [](Pool& pool) {
        Fill(pool, 1, 8, MiB);
        std::scoped_lock lock{pool.mutex};
        pool.cap = 2 * MiB;
        pool.DropOld(Pool::Clock::now());
        pool.cap = 8 * MiB;
        REQUIRE(pool.doomed_bytes == 6 * MiB);
    };
    CHECK(CountAllocations(setup, [](Pool& pool) { pool.Trim(0); }) == 0);
    CHECK(CountAllocations(setup, [](Pool& pool) { pool.Trim(4 * MiB); }) == 0);
    CHECK(CountAllocations(setup, [](Pool& pool) {
              pool.cap = 0;
              pool.DestroyDoomed(Pool::DestroysPerCall);
          }) == 0);
    Reset();
    Pool pool{8 * MiB};
    setup(pool);
    pool.Trim(0);
    CheckConsistent(pool, 8);
    CHECK(pool.entries.empty());
    CHECK(pool.doomed.empty());
}

TEST_CASE("Image pool: Trim keeps what it kept before", "[video_core][image_pool]") {
    Reset();
    Pool pool{8 * MiB};
    Fill(pool, 1, 8, MiB);
    pool.cap = 2 * MiB;
    {
        std::scoped_lock lock{pool.mutex};
        pool.DropOld(Pool::Clock::now());
    }
    pool.cap = 8 * MiB;
    // 2 MiB kept (images 7 and 8), 6 MiB doomed (1 to 6, oldest first).
    REQUIRE(pool.bytes == 2 * MiB);
    REQUIRE(pool.doomed_bytes == 6 * MiB);

    SECTION("kept bytes within the target: the oldest doomed go until the total is") {
        pool.Trim(5 * MiB);
        CHECK(pool.bytes == 2 * MiB);
        CHECK(pool.doomed_bytes == 3 * MiB);
        CHECK(pool.doomed.front().image.id == 4);
        CHECK(pool.trimmed == 0);
    }
    SECTION("kept bytes over the target: every doomed one goes, then the oldest kept") {
        pool.Trim(MiB);
        CHECK(pool.bytes == MiB);
        CHECK(pool.doomed.empty());
        CHECK(pool.entries.front().image.id == 8);
        CHECK(pool.trimmed == 1);
    }
    CheckConsistent(pool, 8);
}

TEST_CASE("Image pool: DestroyDoomed goes past its count while the doomed exceed the cap",
          "[video_core][image_pool]") {
    Reset();
    Pool pool{8 * MiB};
    Fill(pool, 1, 8, MiB);
    pool.cap = MiB;
    {
        std::scoped_lock lock{pool.mutex};
        pool.DropOld(Pool::Clock::now());
    }
    // The single reusable image already occupies the cap, so all seven doomed images go.
    pool.DestroyDoomed(Pool::DestroysPerCall);
    CHECK(pool.doomed_bytes == 0);
    CHECK(pool.RetainedBytes() == MiB);
    CheckConsistent(pool, 8);
}

TEST_CASE("Image pool: replacement admissions count images waiting to be destroyed",
          "[video_core][image_pool]") {
    Reset();
    Pool pool{4 * Pool::MaxPoolBytes};
    REQUIRE(pool.fixed_cap == Pool::MaxPoolBytes);
    Fill(pool, 1, 1024, MiB);
    for (auto& entry : pool.entries) {
        entry.at -= 2 * Pool::MaxAge;
    }
    pool.Put(-1, FakeImage{1025}, MiB);
    REQUIRE(pool.doomed_bytes != 0);
    for (int id = 1026; id <= 1064; ++id) {
        pool.Put(id, FakeImage{id}, 24 * MiB);
        CHECK(pool.RetainedBytes() <= Pool::MaxPoolBytes);
    }
    CHECK(pool.bytes == 937 * MiB);
    CheckConsistent(pool, 1064);
    pool.Trim(0);
    CHECK(pool.RetainedBytes() == 0);
    CheckConsistent(pool, 1064);
}

TEST_CASE("Image pool: a destructor still running occupies its allocation budget",
          "[video_core][image_pool]") {
    struct Gate {
        std::latch entered{1};
        std::latch leave{1};
    } gate;
    struct Image {
        explicit Image(Gate* gate_ = nullptr) noexcept : gate{gate_} {}
        Image(Image&& rhs) noexcept : gate{std::exchange(rhs.gate, nullptr)} {}
        Image& operator=(Image&& rhs) noexcept {
            std::swap(gate, rhs.gate);
            return *this;
        }
        ~Image() {
            if (gate != nullptr) {
                gate->entered.count_down();
                gate->leave.wait();
            }
        }
        Gate* gate;
    };
    VideoCommon::ImagePool<Image, int> pool;
    pool.SetCap(MiB);
    pool.Put(1, Image{&gate}, MiB);
    std::jthread trim([&pool] { pool.Trim(0); });
    gate.entered.wait();
    pool.Put(2, Image{}, MiB);
    {
        std::scoped_lock lock{pool.mutex};
        CHECK(pool.entries.empty());
        CHECK(pool.doomed.empty());
        CHECK(pool.RetainedBytes() == MiB);
    }
    gate.leave.count_down();
    trim.join();
    CHECK(pool.RetainedBytes() == 0);
    pool.Put(3, Image{}, MiB);
    CHECK(pool.RetainedBytes() == MiB);
    pool.SetCap(0);
    CHECK(pool.RetainedBytes() == 0);
}

TEST_CASE("Image pool: Trim matches the move-to-doomed policy over seeded cases",
          "[video_core][image_pool]") {
    // The policy Trim had before it went one image at a time: the oldest kept entries move to the
    // back of the doomed FIFO while the kept bytes are over the target, then the oldest doomed ones
    // are destroyed while the total is. Pools of 0-64 images of 1-1024 bytes, with some doomed
    // first, against targets from 0 to past the total, compared in full: the kept and doomed ids
    // in order, the ids destroyed, both byte counters and both counts. A Trim(0) then destroys the
    // rest, each once.
    struct Model {
        std::deque<std::pair<int, u64>> entries;
        std::deque<std::pair<int, u64>> doomed;
        u64 bytes = 0;
        u64 doomed_bytes = 0;
        u64 trimmed = 0;
        std::vector<int> destroyed;
    };
    std::mt19937 random{0x1955};
    for (int round = 0; round < 4000; ++round) {
        Reset();
        constexpr u64 Unlimited = u64{1} << 40;
        Pool pool{Unlimited};
        Model model;
        const int count = static_cast<int>(random() % 65);
        std::vector<u64> sizes(static_cast<size_t>(count));
        for (int id = 1; id <= count; ++id) {
            const u64 size = 1 + random() % 1024;
            sizes[static_cast<size_t>(id - 1)] = size;
            pool.Put(id % 3, FakeImage{id}, size);
            model.entries.emplace_back(id, size);
            model.bytes += size;
        }
        // Doom the oldest `doom` of them, as DropOld does over a cap that leaves the rest.
        const int doom = count == 0 ? 0 : static_cast<int>(random() % (count + 1));
        u64 rest = 0;
        for (int i = doom; i < count; ++i) {
            rest += sizes[static_cast<size_t>(i)];
        }
        {
            std::scoped_lock lock{pool.mutex};
            pool.cap = rest;
            pool.DropOld(Pool::Clock::now());
            pool.cap = Unlimited;
            pool.trimmed = 0;
            pool.destroyed = 0;
        }
        for (int i = 0; i < doom; ++i) {
            model.doomed.push_back(model.entries.front());
            model.bytes -= model.entries.front().second;
            model.doomed_bytes += model.entries.front().second;
            model.entries.pop_front();
        }
        REQUIRE(pool.bytes == model.bytes);
        REQUIRE(pool.doomed_bytes == model.doomed_bytes);

        const u64 total = model.bytes + model.doomed_bytes;
        const u64 target = random() % (total + 64);
        pool.Trim(target);
        while (!model.entries.empty() && model.bytes > target) {
            ++model.trimmed;
            model.bytes -= model.entries.front().second;
            model.doomed_bytes += model.entries.front().second;
            model.doomed.push_back(model.entries.front());
            model.entries.pop_front();
        }
        while (!model.doomed.empty() && model.bytes + model.doomed_bytes > target) {
            model.doomed_bytes -= model.doomed.front().second;
            model.destroyed.push_back(model.doomed.front().first);
            model.doomed.pop_front();
        }

        INFO("round " << round << ", " << count << " images, " << doom << " doomed, target "
                      << target);
        std::vector<int> kept;
        for (const auto& entry : pool.entries) {
            kept.push_back(entry.image.id);
        }
        std::vector<int> model_kept;
        for (const auto& [id, size] : model.entries) {
            model_kept.push_back(id);
        }
        CHECK(kept == model_kept);
        std::vector<int> deferred;
        for (const auto& entry : pool.doomed) {
            deferred.push_back(entry.image.id);
        }
        std::vector<int> model_deferred;
        for (const auto& [id, size] : model.doomed) {
            model_deferred.push_back(id);
        }
        CHECK(deferred == model_deferred);
        std::vector<int> destroyed;
        for (const auto& [id, times] : g_destroyed) {
            REQUIRE(times == 1);
            destroyed.push_back(id);
        }
        std::vector<int> model_destroyed = model.destroyed;
        std::ranges::sort(model_destroyed);
        CHECK(destroyed == model_destroyed);
        CHECK(pool.bytes == model.bytes);
        CHECK(pool.doomed_bytes == model.doomed_bytes);
        CHECK(pool.trimmed == model.trimmed);
        CHECK(pool.destroyed == model.destroyed.size());

        pool.Trim(0);
        CHECK(pool.entries.empty());
        CHECK(pool.doomed.empty());
        CHECK(pool.bytes == 0);
        CHECK(pool.doomed_bytes == 0);
        CheckConsistent(pool, count);
    }
}

TEST_CASE("Image pool: a pool that cannot be made is absent, not an exception",
          "[video_core][image_pool]") {
    // How many allocations making one takes. With libstdc++ an empty deque allocates; where none
    // do (libc++, MSVC release), there is no failure to test and the loop below runs no times:
    // the case says so rather than pass as coverage.
    g_allocations = 0;
    g_fail_at = -1;
    {
        std::optional<Pool> storage;
        Pool* const made = VideoCommon::TryMakePool(storage, 64 * MiB);
        REQUIRE(storage.has_value());
        CHECK(made == &*storage);
    }
    const long allocations = g_allocations;
    if (allocations == 0) {
        SUCCEED("making a pool allocates nothing here: no failure to test");
    } else {
        SUCCEED(allocations << " allocations to fail in turn");
    }
    // Each of them failing, alone or with every one after it: no pool, and nothing thrown.
    for (const bool rest : {false, true}) {
        for (long at = 0; at < allocations; ++at) {
            g_allocations = 0;
            g_fail_at = at;
            g_fail_rest = rest;
            std::optional<Pool> storage;
            bool absent = false;
            CHECK_NOTHROW(absent = VideoCommon::TryMakePool(storage, 64 * MiB) == nullptr);
            CHECK(absent);
            CHECK_FALSE(storage.has_value());
        }
    }
    g_fail_at = -1;
    g_fail_rest = false;
    // With memory again, it is made.
    std::optional<Pool> storage;
    Pool* const made = VideoCommon::TryMakePool(storage, 64 * MiB);
    REQUIRE(made != nullptr);
    CHECK(made->fixed_cap == 64 * MiB);
}

TEST_CASE("Image pool: images of 64 MiB or more are not kept", "[video_core][image_pool]") {
    g_fail_at = -1;
    Pool pool{1024 * MiB};
    const int before = g_destroyed[41];
    pool.Put(1, FakeImage{41}, Pool::MaxImageBytes);
    // Destroyed at once, and counted with its bytes in the log's window.
    CHECK(g_destroyed[41] == before + 1);
    CHECK(pool.entries.empty());
    CHECK(pool.too_large == 1);
    CHECK(pool.too_large_bytes == Pool::MaxImageBytes);
    CHECK(pool.put_bytes == Pool::MaxImageBytes);
    // Just under the limit is kept.
    pool.Put(1, FakeImage{42}, Pool::MaxImageBytes - 1);
    CHECK(pool.entries.size() == 1);
    CHECK(pool.bytes == Pool::MaxImageBytes - 1);
    CHECK(pool.put_bytes == 2 * Pool::MaxImageBytes - 1);
}

TEST_CASE("Image pool: an image of 64 MiB or more in guest memory is neither kept nor taken",
          "[video_core][image_pool]") {
    g_fail_at = -1;
    Pool pool{1024 * MiB};
    // Small on the host (a re-encoded or compact image), at the limit in guest memory.
    const int before = g_destroyed[43];
    pool.Put(1, FakeImage{43}, 8 * MiB, Pool::MaxImageBytes);
    CHECK(g_destroyed[43] == before + 1);
    CHECK(pool.entries.empty());
    CHECK(pool.too_large == 1);
    CHECK(pool.too_large_bytes == 8 * MiB);
    // One under the limit is kept.
    pool.Put(1, FakeImage{44}, 8 * MiB, Pool::MaxImageBytes - 1);
    CHECK(pool.entries.size() == 1);
    // The taker side (Vulkan's Image asks for no key at or over the limit) uses the same test.
    CHECK(Pool::KeepsGuestSize(Pool::MaxImageBytes - 1));
    CHECK_FALSE(Pool::KeepsGuestSize(Pool::MaxImageBytes));
    CHECK_FALSE(Pool::KeepsGuestSize(Pool::MaxImageBytes + 1));
}
