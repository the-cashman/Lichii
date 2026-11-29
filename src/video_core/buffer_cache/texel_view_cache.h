// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace VideoCommon {

/// What a draw refreshes when it records a texel buffer binding: the tick the binding was recorded
/// in. Held separately from the cache entry so a binding can keep it alive after a sweep drops the
/// entry.
struct TexelViewStamp {
    u64 last_use{};
};

/// The stamps of the texel buffer views one draw or dispatch binds. Held by shared ownership, so a
/// sweep that drops a cache entry between the bind and the record leaves the stamp alive to
/// refresh. Restamp or Clear ends the batch: a run that only ever binds would otherwise hold a
/// reference to every view it was handed, swept ones included.
class TexelViewStamps {
public:
    void Add(std::shared_ptr<TexelViewStamp> stamp) {
        if (stamp) {
            stamps.push_back(std::move(stamp));
        }
    }

    /// Stamps every held view with the tick the batch is recorded in, and releases them.
    void Restamp(u64 stamp) {
        for (const std::shared_ptr<TexelViewStamp>& held : stamps) {
            held->last_use = stamp;
        }
        stamps.clear();
    }

    void Clear() {
        stamps.clear();
    }

    [[nodiscard]] size_t Size() const noexcept {
        return stamps.size();
    }

private:
    std::vector<std::shared_ptr<TexelViewStamp>> stamps;
};

/// The texel buffer views of one buffer, by offset, size and format. Games stream per-draw data
/// through texel buffers at offsets that move every frame, so keeping every view until the buffer
/// dies holds one for each offset ever bound. NVIDIA's driver keeps buffer and image views in one
/// fixed table and fails every later view creation with VK_ERROR_OUT_OF_DEVICE_MEMORY once that
/// fills (Yoshi and the Mysterious Book, ZOR-611). Each time the cache reaches its sweep size, it
/// hands the views whose last use the GPU has finished to be destroyed, then sets the sweep size to
/// twice what is left. A failed creation sweeps too, since a full table is exactly when a sweep has
/// to run.
///
/// A view's stamp is the tick its binding was recorded in, refreshed at that point: a tick can
/// complete between the bind and the record, and the stamp taken at the bind would then read as
/// finished while the draw still reads the view. For the same reason a view stamped at or after the
/// tick a sweep runs in is never dropped, a binding holds the stamp it will refresh, and dropped
/// handles are destroyed only once the GPU is past several more ticks.
template <typename Handle>
class TexelViewCache {
public:
    static constexpr size_t MIN_SWEEP_SIZE = 64;

    struct View : TexelViewStamp {
        u64 offset;
        u64 size;
        u32 format;
        Handle handle;
    };

    /// A view a binding will use. The stamp is held so the draw can refresh it when it records the
    /// binding, whether or not a sweep dropped the entry in between.
    struct BoundView {
        decltype(*std::declval<Handle&>()) handle{};
        std::shared_ptr<TexelViewStamp> stamp;

        [[nodiscard]] explicit operator bool() const noexcept {
            return stamp != nullptr;
        }
    };

    /// The view for this key with its last use moved to `stamp`, or an empty binding.
    [[nodiscard]] BoundView Find(u64 offset, u64 size, u32 format, u64 stamp) {
        const auto it = std::ranges::find_if(views, [&](const std::shared_ptr<View>& view) {
            return view->offset == offset && view->size == size && view->format == format;
        });
        if (it == views.end()) {
            return {};
        }
        (*it)->last_use = stamp;
        return {*(*it)->handle, *it};
    }

    /// Drops the views whose last use the GPU finished before `now`, handing their handles to
    /// `retire`, and returns how many it dropped. `is_free(stamp)` tells whether the GPU finished
    /// the work recorded at a stamp.
    template <typename IsFree, typename Retire>
    size_t Sweep(u64 now, IsFree&& is_free, Retire&& retire) {
        size_t dropped = 0;
        std::erase_if(views, [&](const std::shared_ptr<View>& view) {
            if (view->last_use >= now || !is_free(view->last_use)) {
                return false;
            }
            retire(std::move(view->handle));
            ++dropped;
            return true;
        });
        sweep_size = (std::max)(MIN_SWEEP_SIZE, views.size() * 2);
        return dropped;
    }

    /// Adds a view last used at `stamp`, sweeping first when the cache is full.
    template <typename IsFree, typename Retire>
    BoundView Insert(u64 offset, u64 size, u32 format, u64 stamp, Handle&& handle, IsFree&& is_free,
                     Retire&& retire) {
        if (views.size() >= sweep_size) {
            Sweep(stamp, is_free, retire);
        }
        views.push_back(std::make_shared<View>(
            View{VideoCommon::TexelViewStamp{stamp}, offset, size, format, std::move(handle)}));
        return {*views.back()->handle, views.back()};
    }

    [[nodiscard]] size_t Size() const noexcept {
        return views.size();
    }

private:
    std::vector<std::shared_ptr<View>> views;
    size_t sweep_size{MIN_SWEEP_SIZE};
};

} // namespace VideoCommon
