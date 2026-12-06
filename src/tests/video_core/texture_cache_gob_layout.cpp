// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <latch>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/page_table.h"
#include "common/scope_exit.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/control/channel_state.h"
#include "video_core/gpu.h"
#include "video_core/renderer_null/null_rasterizer.h"
#include "video_core/texture_cache/descriptor_table.h"
#include "video_core/texture_cache/texture_cache.h"
#include "video_core/textures/decoders.h"

namespace {

TEST_CASE("Kept descriptor bytes detect in-place edits across page boundaries",
          "[video_core][texture_cache][descriptor_snapshot]") {
    constexpr size_t page_size = Core::Memory::LICHII_PAGESIZE;
    constexpr GPUVAddr base = page_size - 2;
    struct Memory {
        std::array<u8, page_size * 2> bytes{};

        const u8* GetPointer(GPUVAddr addr) const { return bytes.data() + addr; }
        void ReadBlockUnsafe(GPUVAddr addr, void* target, size_t size) const {
            std::memcpy(target, GetPointer(addr), size);
        }
    } memory;
    VideoCommon::DescriptorTable<u32> table;
    table.Refresh(base, 4);
    REQUIRE(table.Read(memory, 0).second);
    REQUIRE(table.Read(memory, 1).second);
    REQUIRE(table.Read(memory, 3).second);
    VideoCommon::DescriptorTable<u32>::Snapshot snapshot;
    const auto capture = [&] {
        std::array indices{3U, 0U, 1U, 0U};
        table.CaptureSnapshot(indices, snapshot);
    };
    capture();
    REQUIRE(table.MatchesSnapshot(memory, snapshot));

    memory.bytes[base + 2 * sizeof(u32)] = 1;
    CHECK(table.MatchesSnapshot(memory, snapshot));
    memory.bytes[page_size] = 1;
    CHECK_FALSE(table.MatchesSnapshot(memory, snapshot));
    REQUIRE(table.Read(memory, 0).second);
    CHECK_FALSE(table.MatchesSnapshot(memory, snapshot));
    capture();
    CHECK(table.MatchesSnapshot(memory, snapshot));
    table.Retry(1);
    capture();
    CHECK_FALSE(table.MatchesSnapshot(memory, snapshot));
}

struct TestAsyncBuffer {
    std::span<u8> mapped_span;
    size_t offset{};
};

struct TestImage;

struct TestRuntime {
    TestAsyncBuffer DownloadStagingBuffer(size_t size, bool deferred = false) {
        REQUIRE(deferred);
        ++downloads;
        if (separate_downloads) {
            // Several held at once (the collector's write-back batch): one buffer each, as many
            // as max_reserved allows, as a staging pool out of memory would.
            if (reserved_downloads >= max_reserved) {
                throw std::runtime_error("no memory for a staging buffer");
            }
            ++reserved_downloads;
            return {download_buffers.emplace_back(size)};
        }
        staging.resize(size);
        return {staging};
    }
    void FreeDeferredStagingBuffer(TestAsyncBuffer&) {
        if (separate_downloads) {
            REQUIRE(reserved_downloads > 0);
            --reserved_downloads;
        }
        staging.clear();
        freed_staging_tick = CurrentTick();
    }
    TestAsyncBuffer UploadStagingBuffer(size_t size, bool deferred = false) {
        // Only the uploads' own tests stage at once, and the ones that allow CPU uploads.
        REQUIRE((deferred || immediate_staging || allow_cpu_uploads));
        if (staging_throws) {
            // As staging that could not be had.
            throw std::bad_alloc{};
        }
        staging.resize(size);
        return {staging};
    }
    void AccelerateImageUpload(auto& image, const TestAsyncBuffer&,
                               std::span<const VideoCommon::SwizzleParameters>, u32, u32) {
        ++unswizzle_uploads;
        uploaded.push_back(image.gpu_addr);
    }
    void InsertUploadMemoryBarrier() {}
    // UploadLayers uploads only with this (the CompactLayers path).
    void AccelerateImageUploadLayers(TestImage&, const TestAsyncBuffer&,
                                     std::span<const VideoCommon::SwizzleParameters>,
                                     std::span<const u32>) {}
    // A pooled image whose first use defines none of it (LeaveWithoutContents).
    template <class I>
    void TransitionImageLayout(I&) {
        ++transitions;
    }
    template <class I>
    VideoCommon::RecycledFill DefineRecycledContents(I&, bool may_allocate) {
        ++defined_calls;
        defined_may_allocate = may_allocate;
        if (define_throws) {
            throw std::bad_alloc{};
        }
        return defines ? VideoCommon::RecycledFill::Zeroed : VideoCommon::RecycledFill::Left;
    }
    bool immediate_staging{};
    bool staging_throws{};
    u32 transitions{};
    u32 defined_calls{};
    bool defined_may_allocate{};
    bool defines = true;
    bool define_throws{};
    bool CanUploadMSAA() const {
        return true;
    }
    bool CanReportMemoryUsage() const { return true; }
    u64 GetDeviceMemoryUsage() const { return 0; }
    void TickFrame() {}
    u64 CurrentTick() const { return current_tick; }
    bool IsFree(u64 tick) const { return completed_tick >= tick; }
    void FlushDeferredClear() {}
    void Finish() {
        if (!allow_finish) {
            FAIL("A texture lookup must not wait for the GPU");
        }
        ++finishes;
    }

    bool HasBrokenTextureViewFormats() const {
        return false;
    }
    bool HasNativeBgr() const {
        return false;
    }
    // Reached by UpdateRenderTargets' paths; none of these tests copies or converts images.
    // TransitionImageLayout and CanUploadMSAA are the pool's, above.
    void CopyImage(auto&, auto&, auto) {
        FAIL("Unexpected image copy");
    }
    void CopyImageMSAA(auto&, auto&, auto) {
        FAIL("Unexpected multisampled image copy");
    }
    bool ShouldReinterpret(auto&, auto&) {
        return false;
    }
    void ReinterpretImage(auto&, auto&, auto) {
        FAIL("Unexpected image reinterpretation");
    }
    void ConvertImage(auto*, auto&, auto&) {
        FAIL("Unexpected image conversion");
    }
    std::vector<u8> staging;
    u64 current_tick{1};
    u64 completed_tick{};
    u64 freed_staging_tick{};
    u32 downloads{};
    u32 unswizzle_uploads{};
    /// Every image uploaded, by address. A CPU decode upload fails the test unless
    /// allow_cpu_uploads is set.
    std::vector<GPUVAddr> uploaded;
    bool allow_cpu_uploads{};
    /// The collector's tests: it may wait for the GPU (counted), and its downloads get their own
    /// buffers.
    bool allow_finish{};
    u32 finishes{};
    bool separate_downloads{};
    std::deque<std::vector<u8>> download_buffers;
    size_t reserved_downloads{};
    size_t max_reserved{std::numeric_limits<size_t>::max()};
};

// Makes TestImage::UploadMemory throw bad_alloc (the upload's out-of-memory catches).
bool g_upload_throws = false;

struct TestImage : VideoCommon::ImageBase {
    TestImage(TestRuntime& runtime_, const VideoCommon::ImageInfo& image_info, GPUVAddr gpu_address,
              DAddr cpu_address)
        : ImageBase{image_info, gpu_address, cpu_address}, runtime{&runtime_} {}
    explicit TestImage(const VideoCommon::NullImageParams& params) : ImageBase{params} {}
    TestImage(TestImage&&) = default;
    TestImage& operator=(TestImage&&) = default;
    void DownloadMemory(const TestAsyncBuffer& map,
                        std::span<const VideoCommon::BufferImageCopy>) {
        auto dest = map.mapped_span.subspan(map.offset);
        REQUIRE(dest.size() >= gpu_bytes.size());
        std::ranges::copy(gpu_bytes, dest.begin());
    }
    void UploadMemory(const TestAsyncBuffer& map,
                      std::span<const VideoCommon::BufferImageCopy> copies) {
        if (g_upload_throws) {
            // As an upload whose conversion or staging could not allocate.
            throw std::bad_alloc{};
        }
        if (runtime == nullptr || !runtime->allow_cpu_uploads) {
            FAIL("Unexpected CPU decode upload");
        }
        if (True(flags & VideoCommon::ImageFlagBits::SparseTiles)) {
            constexpr u32 bytes_per_texel = 4;
            gpu_bytes.resize(info.size.width * info.size.height * bytes_per_texel);
            for (const auto& copy : copies) {
                for (u32 y = 0; y < copy.image_extent.height; ++y) {
                    const auto src =
                        copy.buffer_offset + y * copy.buffer_row_length * bytes_per_texel;
                    const auto dst =
                        ((copy.image_offset.y + y) * info.size.width + copy.image_offset.x) *
                        bytes_per_texel;
                    std::ranges::copy(
                        map.mapped_span.subspan(src, copy.image_extent.width * bytes_per_texel),
                        gpu_bytes.begin() + dst);
                }
            }
        }
        runtime->uploaded.push_back(gpu_addr);
    }
    bool BindTiles(std::span<const VideoCommon::LevelRect>) {
        ++tile_bind_attempts;
        return !std::exchange(refuse_next_tile_bind, false);
    }
    bool BackTilesWhole() {
        if (!BindTiles({})) {
            return false;
        }
        shares_zero_tile = false;
        std::ranges::fill(gpu_bytes, 0);
        return true;
    }
    bool SparseTilesShareZeroBlock() const {
        return shares_zero_tile;
    }
    u32 SparseTileWidth() const {
        return 16;
    }
    u32 SparseTileHeight() const {
        return 8;
    }
    s32 SparseTailLevel() const {
        return info.resources.levels;
    }
    bool ScaleUp(bool = false) {
        return false;
    }
    bool ScaleDown(bool = false) {
        return false;
    }
    TestRuntime* runtime{};
    u64 allocation_tick{};
    std::vector<u8> gpu_bytes;
    std::shared_ptr<int> lifetime;
    u32 tile_bind_attempts{};
    bool refuse_next_tile_bind{};
    bool shares_zero_tile{};
};

struct TestImageView : VideoCommon::ImageViewBase {
    TestImageView(TestRuntime&, const VideoCommon::ImageViewInfo& info, VideoCommon::ImageId id,
                  TestImage& image, const Common::SlotVector<TestImage>&)
        : ImageViewBase{info, image.info, id, image.gpu_addr} {}
    TestImageView(TestRuntime&, const VideoCommon::ImageInfo& info,
                  const VideoCommon::ImageViewInfo& view_info, GPUVAddr addr)
        : ImageViewBase{info, view_info, addr} {}
    TestImageView(TestRuntime&, const VideoCommon::ImageInfo& info,
                  const VideoCommon::ImageViewInfo& view_info)
        : ImageViewBase{info, view_info, 0} {}
    TestImageView(TestRuntime&, const VideoCommon::NullImageViewParams& params)
        : ImageViewBase{params} {}
    TestImageView(TestImageView&&) = default;
    TestImageView& operator=(TestImageView&&) = default;
};

struct TestSampler {
    TestSampler(TestRuntime&, const Tegra::Texture::TSCEntry&) {}
};

struct TestImageAlloc {
    std::vector<VideoCommon::ImageId> images;
};

struct TestFramebuffer {
    TestFramebuffer() = default;
    TestFramebuffer(TestRuntime&, auto, auto, auto) {
        FAIL("Unexpected framebuffer");
    }
};
struct TestBufferType {};

struct Policy {
    using Runtime = TestRuntime;
    using Image = TestImage;
    using ImageAlloc = TestImageAlloc;
    using ImageView = TestImageView;
    using Sampler = TestSampler;
    using Framebuffer = TestFramebuffer;
    using AsyncBuffer = TestAsyncBuffer;
    using BufferType = TestBufferType;
    static constexpr bool ENABLE_VALIDATION = false;
    static constexpr bool FRAMEBUFFER_BLITS = false;
    static constexpr bool HAS_EMULATED_COPIES = false;
    static constexpr bool HAS_DEVICE_MEMORY_INFO = false;
    static constexpr bool IMPLEMENTS_ASYNC_DOWNLOADS = true;
    static constexpr bool HAS_MSAA_DOWNLOADS = false;
};

template <bool Enabled>
struct LayerUploadPolicy : Policy {
    struct Runtime : TestRuntime {
        void AccelerateImageUploadLayers();
    };
};

// TestRuntime has the layer path (lichii#1955's CompactLayers tests); this one hides it, like a
// runtime without it.
struct NoLayerUploadPolicy : Policy {
    struct Runtime : TestRuntime {
    private:
        using TestRuntime::AccelerateImageUploadLayers;
    };
};

using Cache = VideoCommon::TextureCache<Policy>;

VideoCommon::ImageInfo MakeInfo() {
    VideoCommon::ImageInfo info{};
    info.type = VideoCommon::ImageType::e2D;
    info.format = VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM;
    info.size = {64, 64, 1};
    info.resources = {1, 1};
    info.block = {0, 0, 0};
    info.num_samples = 1;
    return info;
}

} // namespace

namespace VideoCommon {

struct TextureCacheTestAccess {
    template <class C>
    static constexpr auto FirstRecycledCase() {
        return C::RecycledCase::StaleSkip;
    }
    template <class C>
    static void LeaveWithoutContents(C& cache, ImageId id, bool recycled, bool may_allocate) {
        cache.LeaveWithoutContents(cache.slot_images[id], recycled, C::RecycledCase::StaleSkip,
                                   may_allocate);
    }
    template <class C>
    static u64 RecycledDefined(const C& cache) {
        return cache.tc_recycled_defined[static_cast<size_t>(C::RecycledCase::StaleSkip)];
    }
    template <class C>
    static u64 RecycledLeft(const C& cache) {
        return cache.tc_recycled_left;
    }
    template <class C>
    static u64 RecycledDefinedIn(const C& cache, typename C::RecycledCase what) {
        return cache.tc_recycled_defined[static_cast<size_t>(what)];
    }
    template <class C>
    static void RefreshContents(C& cache, ImageId id) {
        cache.RefreshContents(cache.slot_images[id], id);
    }
    template <class C>
    static void MarkStale(C& cache, DAddr addr, u64 size) {
        cache.stale_pages.Mark(addr, size, [](DAddr, u64) {});
    }
    template <class C>
    static void BackOffUploads(C& cache) {
        cache.host_oom_retry_frame = cache.frame_tick + 100;
    }
    template <class P>
    static bool UploadsByLayer(const ImageBase& image) {
        return TextureCache<P>::UploadsByLayer(image);
    }
    template <class C, class F>
    static void ForEachSparseSegment(C& cache, ImageBase& image, F&& func) {
        cache.ForEachSparseSegment(image, std::forward<F>(func));
    }
    template <class C>
    static ImageId Insert(C& cache, const ImageInfo& info, GPUVAddr gpu_addr, DAddr cpu_addr) {
        const auto id = cache.slot_images.insert(cache.runtime, info, gpu_addr, cpu_addr);
        cache.RegisterImage(id);
        return id;
    }
    template <class C>
    static ImageId Find(C& cache, const ImageInfo& info, GPUVAddr gpu_addr) {
        bool retry = false;
        return cache.FindImage(info, gpu_addr, RelaxedOptions{}, &retry);
    }
    template <class C>
    static void WriteGpu(C& cache, ImageId id, std::vector<u8> bytes) {
        auto& image = cache.slot_images[id];
        image.gpu_bytes = std::move(bytes);
        image.flags &= ~ImageFlagBits::CpuModified;
        cache.MarkModification(image);
    }
    /// The images registered over [addr, addr + size).
    template <class C>
    static size_t ImagesIn(C& cache, DAddr addr, size_t size) {
        size_t count = 0;
        cache.ForEachImageInRegion(addr, size, [&count](ImageId, ImageBase&) {
            ++count;
            return false;
        });
        return count;
    }
    /// One collector run as if device memory had run out, past the eviction age of every image.
    template <class C>
    static void CollectOutOfMemory(C& cache) {
        cache.frame_tick += 1000;
        cache.RunGarbageCollector(true, false);
    }
    template <class C>
    static void PollWritebacks(C& cache) {
        cache.FinishAsyncOverlapDownloads(false);
    }
    template <class C>
    static const ImageInfo& Info(C& cache, ImageId id) {
        return cache.slot_images[id].info;
    }
    template <class C>
    static void CacheLutView(C& cache, ImageId id, const Tegra::Texture::TICEntry& tic) {
        auto& channel = *cache.channel_state;
        auto& image = cache.slot_images[id];
        const auto view = cache.FindOrEmplaceImageView(id, ImageViewInfo{tic, 0});
        image.xenoblade_gob_view = true;
        channel.image_views.emplace(tic, view);
        cache.image_view_descriptors[view].emplace_back(cache.current_channel_id, tic);
    }
    template <class C>
    static bool HasCachedView(C& cache, const Tegra::Texture::TICEntry& tic) {
        return cache.channel_state->image_views.contains(tic);
    }
    template <class C>
    static u64 DescriptorRevision(C& cache) {
        return cache.channel_state->graphics_image_table.changes;
    }
    template <class C>
    static void LinkOverlap(C& cache, ImageId left, ImageId right) {
        cache.slot_images[left].overlapping_images.push_back(right);
        cache.slot_images[right].overlapping_images.push_back(left);
    }
    template <class C>
    static void Delete(C& cache, ImageId id) {
        const auto alloc = cache.slot_image_allocs.insert();
        cache.image_allocs_table.emplace(cache.slot_images[id].gpu_addr, alloc);
        cache.slot_image_allocs[alloc].images.push_back(id);
        cache.UnregisterImage(id);
        cache.DeleteImage(id);
    }
    template <class C>
    static auto& Image(C& cache, ImageId id) {
        return cache.slot_images[id];
    }
    template <class C>
    static void PrepareRead(C& cache, ImageId id) {
        cache.PrepareImage(id, false, false);
    }
    template <class C>
    static void PrepareWrite(C& cache, ImageId id) {
        cache.PrepareImage(id, true, false);
    }
    template <class C>
    static void ScheduleDecode(C& cache, ImageId id, size_t bytes) {
        cache.slot_images[id].flags |= ImageFlagBits::IsDecoding;
        cache.slot_images[id].flags &= ~ImageFlagBits::CpuModified;
        auto decode = std::make_unique<AsyncDecodeContext>();
        decode->image_id = id;
        auto* context = decode.get();
        cache.async_decodes.push_back(std::move(decode));
        cache.ScheduleAsyncDecode(context, bytes, {}, cache.slot_images[id].info, {});
    }
    template <class C>
    static void QueueDecode(C& cache, ImageId id) {
        auto& image = cache.slot_images[id];
        image.flags &= ~ImageFlagBits::CpuModified;
        image.flags |= ImageFlagBits::Converted | ImageFlagBits::ZeroFilled;
        cache.QueueAsyncDecode(image, id);
    }
    template <class C>
    static void BlockDecoder(C& cache, std::latch& release) {
        cache.texture_decode_worker.QueueWork([&release] { release.wait(); });
    }
    template <class C>
    static void WaitForDecodes(C& cache) {
        cache.texture_decode_worker.WaitForRequests();
    }
    template <class C>
    static void ApplyDecodes(C& cache) {
        cache.TickAsyncDecode();
        CHECK(cache.async_decodes.empty());
    }
    template <class C>
    static ImageViewId View(C& cache, ImageId id, ImageViewType type = ImageViewType::e2D) {
        const auto& info = cache.slot_images[id].info;
        return cache.FindOrEmplaceImageView(id, ImageViewInfo{type, info.format});
    }
    template <class C>
    static auto& Regs(C& cache) {
        return cache.maxwell3d->regs;
    }
    /// Binds these targets as they are (no lookup from the registers), then runs a clear's
    /// UpdateRenderTargets.
    template <class C>
    static void ClearBound(C& cache, const std::array<ImageViewId, NUM_RT>& colors,
                           ImageViewId depth) {
        cache.render_targets.color_buffer_ids = colors;
        cache.render_targets.depth_buffer_id = depth;
        cache.maxwell3d->dirty.flags[Dirty::RenderTargets] = false;
        cache.UpdateRenderTargets(true, 1);
    }
    template <class C>
    static void QueueDownload(C& cache, ImageId id) {
        cache.uncommitted_downloads.push_back({.is_swizzle = true, .object_id = id});
    }
    template <class C>
    static void QueueUnswizzle(C& cache, ImageId id) {
        cache.QueueAsyncUnswizzle(cache.slot_images[id], id);
    }
    template <class C>
    static void ProcessOneUnswizzleSlice(C& cache) {
        cache.swizzle_chunk_size = 512;
        cache.swizzle_slices_per_batch = 1;
        cache.TickAsyncUnswizzle();
    }
    template <class C>
    static std::vector<ImageId> QueuedUnswizzles(const C& cache) {
        std::vector<ImageId> ids;
        for (const auto& task : cache.unswizzle_queue) {
            ids.push_back(task.image_id);
        }
        return ids;
    }
};

} // namespace VideoCommon

namespace {

using Access = VideoCommon::TextureCacheTestAccess;

struct Fixture {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device{physical};
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    TestRuntime runtime;
    std::unique_ptr<Cache> cache;
    std::unique_ptr<Kernel::KProcess> process;
    Core::Asid asid{};
    std::shared_ptr<Tegra::MemoryManager> memory;
    Tegra::Control::ChannelState state{0};
    u8* bytes{};

    Fixture() {
        system.Initialize();
        process = std::make_unique<Kernel::KProcess>(system.Kernel());
        auto& table = process->GetPageTable().GetImpl();
        table.Resize(24, 12);
        bytes = physical.GetPointerFromRaw<u8>(0x10000);
        std::memset(bytes, 0, 0x40000);
        for (u64 page = 0; page < 64; ++page) {
            table.entries.GetAndFault(0x10 + page)
                .Store(false, Common::PageType::Memory, 1,
                       reinterpret_cast<uintptr_t>(bytes) - 0x10000);
        }
        process->GetMemory().SetCurrentPageTable(*process);
        asid = device.RegisterProcess(&process->GetMemory());
        device.BindInterface(&rasterizer);
        device.Map(0x10000, 0x10000, 0x40000, asid);
        memory = std::make_shared<Tegra::MemoryManager>(system, device, 32, 1ULL << 31, 16);
        memory->BindRasterizer(&rasterizer);
        memory->EnableNativeTiling();
        memory->Map(0x100000, 0x10000, 0x10000, Tegra::PTEKind::PITCH, true);
        state.memory_manager = memory.get();
        state.payload.emplace(system, *memory, state);
        cache = std::make_unique<Cache>(runtime, device);
        cache->CreateChannel(state);
        cache->BindToChannel(0);
    }
    ~Fixture() {
        cache.reset();
        memory.reset();
        device.Unmap(0x10000, 0x40000);
        device.UnregisterProcess(asid);
        system.Kernel().UnregisterKernelObject(process.get());
    }
};

} // namespace

TEST_CASE("A refused sparse tile bind leaves the upload pending for read-only preparation",
          "[video_core][texture_cache][sparse_tile_retry]") {
    using VideoCommon::ImageFlagBits;
    constexpr GPUVAddr gpu_addr = 0x100000;
    constexpr DAddr cpu_addr = 0x10000;
    constexpr size_t gob_bytes = 512;
    Fixture f;
    auto& cache = *f.cache;
    auto info = MakeInfo();
    info.size = {32, 8, 1};
    f.runtime.allow_cpu_uploads = true;
    const auto id = Access::Insert(cache, info, gpu_addr, cpu_addr);
    auto& image = Access::Image(cache, id);
    image.flags |= ImageFlagBits::SparseTiles | ImageFlagBits::Unbacked;
    cache.MarkStorageWrite(Access::View(cache, id));
    REQUIRE(image.storage_written_levels == 1);
    bool write_second_tile = false;
    bool discover_all = false;
    SECTION("The next prepare retries without a guest write") {}
    SECTION("A disjoint guest write does not replace the pending range") {
        write_second_tile = true;
    }
    SECTION("Full discovery reruns instead of saving the first discovery's ranges") {
        discover_all = true;
        write_second_tile = true;
    }
    if (discover_all) {
        Tegra::Nx2SparseRegionCreated(gpu_addr, image.guest_size_bytes, gob_bytes);
    } else {
        image.flags &= ~ImageFlagBits::CpuModified;
    }
    SCOPE_EXIT {
        if (discover_all) {
            Tegra::Nx2SparseRegionDestroyed(gpu_addr);
        }
    };
    const auto write = [&](size_t tile, u8 value) {
        const size_t offset = tile * gob_bytes;
        f.bytes[offset] = value;
        if (discover_all) {
            Tegra::Nx2SparseBlockWritten(gpu_addr, tile);
        }
        cache.WriteMemory(cpu_addr + offset, 1);
    };
    write(0, 0x11);
    image.refuse_next_tile_bind = true;
    Access::PrepareRead(cache, id);
    REQUIRE(image.tile_bind_attempts == 1);
    CHECK(f.runtime.uploaded.empty());
    CHECK(True(image.flags & ImageFlagBits::CpuModified));
    CHECK(image.load_tick == 0);
    CHECK(image.storage_written_levels == 1);
    if (discover_all) {
        CHECK(image.dirty_ranges.empty());
    } else {
        CHECK(image.dirty_ranges == std::vector<std::pair<u64, u64>>{{0, 1}});
    }

    if (write_second_tile) {
        write(1, 0x22);
    }
    Access::PrepareRead(cache, id);
    CHECK(image.tile_bind_attempts == 2);
    CHECK_FALSE(True(image.flags & ImageFlagBits::CpuModified));
    CHECK(image.dirty_ranges.empty());
    CHECK(image.load_tick == 1);
    CHECK(image.storage_written_levels == 0);
    REQUIRE(f.runtime.uploaded == std::vector<GPUVAddr>{gpu_addr});
    CHECK(image.gpu_bytes.at(0) == 0x11);
    CHECK(image.gpu_bytes.at(16 * 4) == (write_second_tile ? 0x22 : 0));
}

TEST_CASE("A successful sparse reload while preparing a GPU write consumes the pending upload",
          "[video_core][texture_cache][sparse_tile_retry]") {
    using VideoCommon::ImageFlagBits;
    constexpr GPUVAddr gpu_addr = 0x100000;
    constexpr DAddr cpu_addr = 0x10000;
    constexpr size_t gob_bytes = 512;
    Fixture f;
    auto& cache = *f.cache;
    auto info = MakeInfo();
    info.size = {32, 8, 1};
    f.runtime.allow_cpu_uploads = true;
    const auto id = Access::Insert(cache, info, gpu_addr, cpu_addr);
    auto& image = Access::Image(cache, id);
    image.flags |= ImageFlagBits::SparseTiles | ImageFlagBits::Unbacked;
    image.flags &= ~ImageFlagBits::CpuModified;
    image.shares_zero_tile = true;
    cache.MarkStorageWrite(Access::View(cache, id));
    REQUIRE(image.storage_written_levels == 1);
    Tegra::Nx2SparseRegionCreated(gpu_addr, image.guest_size_bytes, gob_bytes);
    SCOPE_EXIT { Tegra::Nx2SparseRegionDestroyed(gpu_addr); };
    Tegra::Nx2SparseBlockWritten(gpu_addr, 0);
    f.bytes[0] = 0x11;
    cache.WriteMemory(cpu_addr, 1);

    image.refuse_next_tile_bind = true;
    Access::PrepareWrite(cache, id);
    REQUIRE_FALSE(image.shares_zero_tile);
    REQUIRE(image.tile_bind_attempts == 3);
    REQUIRE(f.runtime.uploaded == std::vector<GPUVAddr>{gpu_addr});
    REQUIRE(image.gpu_bytes.at(0) == 0x11);
    CHECK_FALSE(True(image.flags & ImageFlagBits::CpuModified));
    CHECK(True(image.flags & ImageFlagBits::GpuModified));
    CHECK(image.dirty_ranges.empty());
    CHECK(image.load_tick == 1);
    CHECK(image.storage_written_levels == 0);

    image.gpu_bytes.at(0) = 0x33;
    Access::PrepareRead(cache, id);
    CHECK(image.tile_bind_attempts == 3);
    CHECK(f.runtime.uploaded == std::vector<GPUVAddr>{gpu_addr});
    CHECK(image.gpu_bytes.at(0) == 0x33);
}

TEST_CASE("Async texture allocation failure retires without uploading",
          "[video_core][texture_cache][async_decode_oom]") {
    using VideoCommon::ImageFlagBits;
    std::latch release{1};
    Fixture f;
    auto& cache = *f.cache;
    auto info = MakeInfo();
    info.format = VideoCore::Surface::PixelFormat::ASTC_2D_4X4_UNORM;
    info.size = {4, 4, 1};
    f.bytes[0] = 0xFC;
    f.bytes[1] = 0xFD;
    f.runtime.allow_cpu_uploads = true;
    const auto id = Access::Insert(cache, info, 0x100000, 0x10000);
    auto target = id;

    {
        Access::BlockDecoder(cache, release);
        SCOPE_EXIT { release.count_down(); };
        Access::ScheduleDecode(cache, id, std::numeric_limits<size_t>::max());
        SECTION("A later decode for another image still uploads") {
            target = Access::Insert(cache, info, 0x104000, 0x14000);
        }
        SECTION("A newer decode for the same image supersedes the failure") {}
        SECTION("Deletion cancels the failed job before slot reuse") {
            Access::Delete(cache, id);
            REQUIRE(Access::Insert(cache, info, 0x108000, 0x18000) == id);
            target = Access::Insert(cache, info, 0x104000, 0x14000);
            Access::Image(cache, id).flags &= ~ImageFlagBits::CpuModified;
        }
        Access::QueueDecode(cache, target);
    }
    Access::WaitForDecodes(cache);
    Access::ApplyDecodes(cache);
    CHECK(f.runtime.uploaded == std::vector<GPUVAddr>{Access::Image(cache, target).gpu_addr});
    CHECK_FALSE(True(Access::Image(cache, target).flags & ImageFlagBits::IsDecoding));
    CHECK_FALSE(True(Access::Image(cache, target).flags & ImageFlagBits::CpuModified));
    CHECK_FALSE(True(Access::Image(cache, id).flags & ImageFlagBits::IsDecoding));
    const bool retry = target != id && Access::Image(cache, id).gpu_addr == 0x100000;
    CHECK(True(Access::Image(cache, id).flags & ImageFlagBits::CpuModified) == retry);
}

TEST_CASE("A plain texture array uploads only the layers that are dirty",
          "[video_core][texture_cache][layer_upload]") {
    using namespace VideoCommon;
    using Flags = ImageFlagBits;
    auto info = MakeInfo();
    info.format = VideoCore::Surface::PixelFormat::BC7_UNORM;
    info.size = {512, 512, 1};
    info.resources = {1, 128};
    info.layer_stride = CalculateLayerStride(info);
    ImageBase image{NullImageParams{}};
    image.info = info;
    // 512x512 BC7 is 256 KiB a layer, so 128 layers is 32 MiB: the smallest array that takes it.
    image.guest_size_bytes = CalculateGuestSizeInBytes(info);
    REQUIRE(image.guest_size_bytes == 32 * 1024 * 1024);
    const auto uploads_by_layer = Access::UploadsByLayer<LayerUploadPolicy<true>>;
    CHECK(uploads_by_layer(image));
    // A runtime without the layer path never takes it.
    CHECK_FALSE(Access::UploadsByLayer<NoLayerUploadPolicy>(image));

    image.guest_size_bytes = 32 * 1024 * 1024 - 1;
    CHECK_FALSE(uploads_by_layer(image));
    image.guest_size_bytes = CalculateGuestSizeInBytes(info);

    for (Flags excluded : {Flags::Converted, Flags::TrimmedLevels, Flags::NonContiguous,
                           Flags::Rescaled, Flags::Remapped, Flags::Sparse, Flags::Unbacked}) {
        image.flags = excluded;
        INFO(static_cast<u32>(excluded));
        CHECK_FALSE(uploads_by_layer(image));
    }
    image.flags = {};

    auto shape = info;
    shape.num_samples = 2;
    image.info = shape;
    CHECK_FALSE(uploads_by_layer(image));
    shape = info;
    shape.size.depth = 2;
    image.info = shape;
    CHECK_FALSE(uploads_by_layer(image));
    shape = info;
    shape.type = ImageType::e1D;
    image.info = shape;
    CHECK_FALSE(uploads_by_layer(image));
    shape = info;
    shape.resources.layers = 1;
    image.info = shape;
    CHECK_FALSE(uploads_by_layer(image));
    shape = info;
    shape.layer_stride += 256;
    image.info = shape;
    CHECK_FALSE(uploads_by_layer(image));
    image.info = info;

    // The accelerated path keeps its own 64 MiB floor.
    image.flags = Flags::AcceleratedUpload;
    image.guest_size_bytes = 64 * 1024 * 1024 - 1;
    CHECK_FALSE(uploads_by_layer(image));
    image.guest_size_bytes = 64 * 1024 * 1024;
    CHECK(uploads_by_layer(image));
}

TEST_CASE("Async image downloads and the delete tick both hold the image alive",
          "[video_core][texture_cache][image_lifetime]") {
    Fixture f;
    auto& cache = *f.cache;
    const auto id = Access::Insert(cache, MakeInfo(), 0x100000, 0x10000);
    auto& image = Access::Image(cache, id);
    image.lifetime = std::make_shared<int>();
    const std::weak_ptr<int> lifetime = image.lifetime;
    Access::WriteGpu(cache, id, std::vector<u8>(image.unswizzled_size_bytes, 0xA5));
    Access::QueueDownload(cache, id);

    SECTION("An older download can finish before later GPU work") {
        cache.CommitAsyncFlushes();
        f.runtime.current_tick = 2;
        Access::Delete(cache, id);
        REQUIRE(Access::Insert(cache, MakeInfo(), 0x102000, 0x12000) == id);

        f.runtime.completed_tick = 1;
        cache.PopAsyncFlushes();
        cache.TickFrame();
        CHECK(f.bytes[0] == 0xA5);
        CHECK_FALSE(lifetime.expired());

        f.runtime.completed_tick = 2;
        cache.TickFrame();
        CHECK(lifetime.expired());
    }
    SECTION("A newer download can still be uncommitted when the delete tick completes") {
        Access::Delete(cache, id);
        REQUIRE(Access::Insert(cache, MakeInfo(), 0x102000, 0x12000) == id);

        f.runtime.completed_tick = 1;
        f.runtime.current_tick = 2;
        cache.TickFrame();
        REQUIRE_FALSE(lifetime.expired());
        cache.CommitAsyncFlushes();
        f.runtime.completed_tick = 2;
        cache.PopAsyncFlushes();
        CHECK(f.bytes[0] == 0xA5);
        CHECK(lifetime.expired());
    }
}

TEST_CASE("Deleting an image cancels only its queued unswizzle",
          "[video_core][texture_cache][image_lifetime]") {
    Fixture f;
    auto& cache = *f.cache;
    auto info = MakeInfo();
    info.type = VideoCommon::ImageType::e3D;
    info.format = VideoCore::Surface::PixelFormat::BC1_RGBA_UNORM;
    info.size = {32, 32, 8};
    const auto id = Access::Insert(cache, info, 0x100000, 0x10000);
    const auto other = Access::Insert(cache, info, 0x104000, 0x14000);
    Access::QueueUnswizzle(cache, id);
    Access::QueueUnswizzle(cache, other);

    bool initialized = false;
    SECTION("Before processing starts") {}
    SECTION("With deferred staging already in use") {
        f.runtime.current_tick = 4;
        Access::ProcessOneUnswizzleSlice(cache);
        REQUIRE(f.runtime.unswizzle_uploads == 1);
        initialized = true;
    }
    f.runtime.current_tick = 5;
    Access::Delete(cache, id);

    REQUIRE(Access::Insert(cache, MakeInfo(), 0x108000, 0x18000) == id);
    CHECK(Access::QueuedUnswizzles(cache) == std::vector{other});
    CHECK(f.runtime.freed_staging_tick == (initialized ? 5u : 0u));
}

TEST_CASE("Sparse texture iteration skips segments that cannot be translated",
          "[video_core][texture_cache][sparse_segments]") {
    Fixture f;
    constexpr GPUVAddr gpu_addr = 0x200000;
    constexpr size_t page_size = 0x1000;
    constexpr DAddr invalid_addr = DAddr{1} << Tegra::MaxwellDeviceMemoryManager::AS_BITS;
    constexpr DAddr valid_addr = 0x20000;
    f.memory->Map(gpu_addr, invalid_addr, page_size, Tegra::PTEKind::PITCH, false);
    f.memory->Map(gpu_addr + page_size, valid_addr, page_size, Tegra::PTEKind::PITCH, false);

    VideoCommon::ImageBase image{MakeInfo(), gpu_addr, valid_addr};
    REQUIRE(f.memory->GetSubmappedRange(gpu_addr, image.guest_size_bytes).size() == 2);
    REQUIRE_FALSE(f.memory->GpuToCpuAddress(gpu_addr));

    size_t visited{};
    Access::ForEachSparseSegment(*f.cache, image, [&](GPUVAddr address, DAddr device, size_t size) {
        ++visited;
        CHECK(address == gpu_addr + page_size);
        CHECK(device == valid_addr);
        CHECK(size == page_size);
    });
    CHECK(visited == 1);
}

TEST_CASE("FindImage keeps GOB and native tiling images apart at one address",
          "[video_core][texture_cache][gob_layout]") {
    Fixture f;
    constexpr GPUVAddr gpu_addr = 0x100000;
    constexpr DAddr cpu_addr = 0x10000;

    auto gob = MakeInfo();
    gob.format = VideoCore::Surface::PixelFormat::BC7_UNORM;
    gob.maxwell_gob_layout = true;

    auto native = gob;
    native.maxwell_gob_layout = false;
    native.native_tiling = true;

    const auto gob_id = Access::Insert(*f.cache, gob, gpu_addr, cpu_addr);
    REQUIRE(gob_id != VideoCommon::ImageId{});
    CHECK(Access::Info(*f.cache, gob_id).maxwell_gob_layout);
    CHECK_FALSE(Access::Info(*f.cache, gob_id).native_tiling);

    // Same address and dimensions, but the other GOB order: a different image, not a subresource.
    CHECK(Access::Find(*f.cache, native, gpu_addr) == VideoCommon::ImageId{});
    // The matching layout still resolves to the cached image.
    CHECK(Access::Find(*f.cache, gob, gpu_addr) == gob_id);

    const auto native_id = Access::Insert(*f.cache, native, gpu_addr, cpu_addr);
    REQUIRE(native_id != VideoCommon::ImageId{});
    REQUIRE(native_id != gob_id);
    CHECK_FALSE(Access::Info(*f.cache, native_id).maxwell_gob_layout);
    CHECK(Access::Info(*f.cache, native_id).native_tiling);

    // With both cached, each descriptor resolves only to its own layout.
    CHECK(Access::Find(*f.cache, native, gpu_addr) == native_id);
    CHECK(Access::Find(*f.cache, gob, gpu_addr) == gob_id);
}

TEST_CASE("Partial texture transfers and writeback use the image GOB order",
          "[video_core][texture_cache][gob_layout]") {
    using namespace VideoCommon;
    using Tegra::Texture::SwizzleTexture;

    Fixture f;
    constexpr GPUVAddr gpu_addr = 0x100000;
    auto info = MakeInfo();
    Common::ScratchBuffer<u8> scratch;
    for (const bool compressed : {false, true}) {
        info.format = compressed ? PixelFormat::BC7_UNORM : PixelFormat::A8B8G8R8_UNORM;
        const u32 tiles = compressed ? 16 : 64;
        const u32 bytes_per_tile = compressed ? 16 : 4;
        const auto guest_size = CalculateGuestSizeInBytes(info);
        std::vector<u8> linear(CalculateUnswizzledSizeBytes(info));
        for (size_t i = 0; i < linear.size(); ++i) {
            linear[i] = static_cast<u8>(i ^ (i >> 8U));
        }
        const auto downloads = FullDownloadCopies(info);
        for (const bool native : {false, true}) {
            CAPTURE(compressed, native);
            info.native_tiling = native;
            std::vector<u8> expected(guest_size);
            SwizzleTexture(expected, linear, bytes_per_tile, tiles, tiles, 1, 0, 0, 0, native);
            f.memory->WriteBlockUnsafe(gpu_addr, expected.data(), expected.size());

            const std::array dirty{std::pair<u64, u64>{0, 512}};
            const auto rows = PlanUnswizzleImageRows(gpu_addr, info, dirty);
            REQUIRE(rows.layout_valid);
            REQUIRE(rows.runs.size() == 1);
            REQUIRE(rows.total_host_bytes == 512);
            std::vector<u8> row_output(rows.total_host_bytes);
            ExecuteUnswizzlePlan(*f.memory, rows, row_output);
            for (size_t y = 0; y < 8; ++y) {
                CHECK(std::equal(row_output.begin() + y * 64, row_output.begin() + (y + 1) * 64,
                                 linear.begin() + y * 256));
            }
            if (!compressed) {
                const std::array rects{LevelRect{.level = 0, .x = 0, .y = 0, .width = 16, .height = 8}};
                std::vector<u8> rect_output(UnswizzledRectsBytes(info, rects));
                REQUIRE(UnswizzleImageRects(*f.memory, gpu_addr, info, rects, rect_output).size() == 1);
                CHECK(rect_output == row_output);
            }

            std::vector<u8> actual(guest_size);
            f.memory->WriteBlockUnsafe(gpu_addr, actual.data(), actual.size());
            SwizzleImage(*f.memory, gpu_addr, info, downloads, linear, scratch);
            f.memory->ReadBlockUnsafe(gpu_addr, actual.data(), actual.size());
            CHECK(actual == expected);
            CHECK(actual[native ? 0x40 : 0x20] == linear[16]);
        }
    }
}

TEST_CASE("Hinted BC7 lookup waits for GPU-written native overlap bytes",
          "[video_core][texture_cache][gob_layout]") {
    using namespace VideoCommon;

    Fixture f;
    constexpr GPUVAddr gpu_addr = 0x100000;
    constexpr DAddr cpu_addr = 0x10000;
    auto native = MakeInfo();
    native.native_tiling = true;
    auto gob = native;
    gob.format = PixelFormat::BC7_UNORM;
    gob.native_tiling = false;
    gob.maxwell_gob_layout = true;
    const auto target = Access::Insert(*f.cache, native, gpu_addr, cpu_addr);
    const auto hinted = Access::Insert(*f.cache, gob, gpu_addr, cpu_addr);
    std::vector<u8> written(CalculateUnswizzledSizeBytes(native));
    written[16] = 0x5a;
    Access::WriteGpu(*f.cache, target, std::move(written));

    SECTION("An in-flight writeback preserves intervening guest writes") {
        REQUIRE(Access::Find(*f.cache, gob, gpu_addr) == NULL_IMAGE_ID);
        CHECK(f.runtime.downloads == 1);
        CHECK(f.bytes[0x40] == 0);
        CHECK(Access::Find(*f.cache, gob, gpu_addr) == NULL_IMAGE_ID);
        CHECK(f.runtime.downloads == 1);

        f.bytes[0x41] = 0x73;
        f.cache->WriteMemory(cpu_addr + 0x41, 1);
        f.runtime.completed_tick = 1;
        Access::PollWritebacks(*f.cache);
        CHECK(f.bytes[0x40] == 0x5a);
        CHECK(f.bytes[0x41] == 0x73);
        CHECK(f.bytes[0x20] == 0);
        CHECK(Access::Find(*f.cache, gob, gpu_addr) == hinted);
        CHECK(f.runtime.downloads == 1);
    }

    SECTION("Only a full guest overwrite releases the view before staging") {
        f.bytes[0x41] = 0x73;
        f.cache->WriteMemory(cpu_addr + 0x41, 1);
        CHECK(Access::Find(*f.cache, gob, gpu_addr) == NULL_IMAGE_ID);
        CHECK(f.runtime.downloads == 0);
        CHECK(f.bytes[0x40] == 0);
        CHECK(f.bytes[0x41] == 0x73);

        const auto guest_size = CalculateGuestSizeInBytes(native);
        const std::vector<u8> replacement(guest_size, 0x73);
        f.memory->WriteBlockUnsafe(gpu_addr, replacement.data(), replacement.size());
        f.cache->WriteMemory(cpu_addr, guest_size);

        CHECK(Access::Find(*f.cache, gob, gpu_addr) == hinted);
        CHECK(f.runtime.downloads == 0);
        CHECK(f.bytes[0x40] == 0x73);
    }
}

TEST_CASE("Cached Xenoblade LUT layout is invalidated by a conflicting write",
          "[video_core][texture_cache][gob_layout]") {
    using namespace VideoCommon;
    using namespace Tegra::Texture;

    Fixture f;
    const u64 saved_program_id = Settings::GetCurrentProgramID();
    SCOPE_EXIT { Settings::SetCurrentProgramID(saved_program_id); };
    const auto program_id =
        GENERATE(0x0400E95004038001ULL, 0x0400FF500E34A001ULL, 0x0400453019AA8001ULL,
                 0x0100453019AA8000ULL);
    CAPTURE(program_id);
    Settings::SetCurrentProgramID(program_id);
    constexpr GPUVAddr gpu_addr = 0x100000;
    constexpr DAddr cpu_addr = 0x10000;
    TICEntry tic{};
    tic.address_low = gpu_addr;
    tic.format.Assign(TextureFormat::A8B8G8R8);
    tic.r_type.Assign(ComponentType::UNORM);
    tic.g_type.Assign(ComponentType::UNORM);
    tic.b_type.Assign(ComponentType::UNORM);
    tic.a_type.Assign(ComponentType::UNORM);
    tic.texture_type.Assign(TextureType::Texture3D);
    tic.header_version.Assign(TICHeaderVersion::BlockLinear);
    tic.load_store_hint.Assign(1);
    tic.width_minus_one.Assign(15);
    tic.height_minus_1.Assign(15);
    tic.depth_minus_1.Assign(15);
    auto native = ImageInfo{tic};
    native.native_tiling = true;
    auto maxwell = native;
    maxwell.native_tiling = false;
    maxwell.maxwell_gob_layout = true;
    auto& cache = *f.cache;
    const auto target = Access::Insert(cache, native, gpu_addr, cpu_addr);
    const auto lookup = Access::Insert(cache, maxwell, gpu_addr, cpu_addr);
    Access::LinkOverlap(cache, target, lookup);
    cache.MarkModification(target);
    Access::CacheLutView(cache, target, tic);
    const auto revision = Access::DescriptorRevision(cache);
    REQUIRE(Access::HasCachedView(cache, tic));

    SECTION("A render to the same native target keeps the selected view") {
        cache.MarkModification(target);
        CHECK(Access::HasCachedView(cache, tic));
        CHECK(Access::DescriptorRevision(cache) == revision);
    }
    SECTION("A guest write forces unchanged descriptors to resolve the layout again") {
        cache.WriteMemory(cpu_addr, CalculateGuestSizeInBytes(native));
        CHECK_FALSE(Access::HasCachedView(cache, tic));
        CHECK(Access::DescriptorRevision(cache) > revision);
    }
    SECTION("A GPU write to the Maxwell overlap invalidates the native view") {
        cache.MarkModification(lookup);
        CHECK_FALSE(Access::HasCachedView(cache, tic));
        CHECK(Access::DescriptorRevision(cache) > revision);
    }
    SECTION("A GPU write to another non-native overlap also invalidates the native view") {
        maxwell.maxwell_gob_layout = false;
        const auto other = Access::Insert(cache, maxwell, gpu_addr, cpu_addr);
        Access::LinkOverlap(cache, target, other);
        cache.MarkModification(other);
        CHECK_FALSE(Access::HasCachedView(cache, tic));
        CHECK(Access::DescriptorRevision(cache) > revision);
    }
    SECTION("A GPU write to the native overlap invalidates the Maxwell view") {
        cache.MarkModification(lookup);
        REQUIRE_FALSE(Access::HasCachedView(cache, tic));
        Access::CacheLutView(cache, lookup, tic);
        const auto maxwell_revision = Access::DescriptorRevision(cache);

        cache.MarkModification(lookup);
        CHECK(Access::HasCachedView(cache, tic));
        CHECK(Access::DescriptorRevision(cache) == maxwell_revision);

        cache.MarkModification(target);
        CHECK_FALSE(Access::HasCachedView(cache, tic));
        CHECK(Access::DescriptorRevision(cache) > maxwell_revision);
    }
}

TEST_CASE("A pooled image whose first use defines none of it is given zeros, any other only its "
          "layout",
          "[video_core][texture_cache][image_pool]") {
    Fixture f;
    Cache& cache = *f.cache;
    TestRuntime& runtime = f.runtime;
    const auto id = Access::Insert(cache, MakeInfo(), 0x100000, 0x10000);

    // Not from the pool: only the layout, as before.
    Access::LeaveWithoutContents(cache, id, false, true);
    CHECK(runtime.transitions == 1);
    CHECK(runtime.defined_calls == 0);

    // From the pool: the runtime gives it zeros (and may allocate staging for them if asked).
    Access::LeaveWithoutContents(cache, id, true, true);
    CHECK(runtime.defined_calls == 1);
    CHECK(runtime.defined_may_allocate);
    CHECK(runtime.transitions == 1);
    CHECK(Access::RecycledDefined(cache) == 1);

    // Where the runtime cannot (a compressed image with no memory for zeros), it is counted as
    // left; the runtime gives it its layout itself.
    runtime.defines = false;
    Access::LeaveWithoutContents(cache, id, true, false);
    CHECK(runtime.defined_calls == 2);
    CHECK_FALSE(runtime.defined_may_allocate);
    CHECK(Access::RecycledLeft(cache) == 1);
    CHECK(Access::RecycledDefined(cache) == 1);
}

namespace {
using RecycledCase = decltype(Access::FirstRecycledCase<Cache>());

// A pooled image refreshed for the first time through one of the exits that define none of it:
// the runtime is asked for zeros exactly once, and the image is no longer marked as pooled.
void CheckPooledExit(Fixture& f, VideoCommon::ImageId id, RecycledCase what, bool may_allocate) {
    auto& image = Access::Image(*f.cache, id);
    CHECK_FALSE(image.recycled);
    CHECK(f.runtime.defined_calls == 1);
    CHECK(f.runtime.defined_may_allocate == may_allocate);
    CHECK(Access::RecycledDefinedIn(*f.cache, what) == 1);
}
} // namespace

TEST_CASE("A pooled image's first refresh gives it zeros where nothing is uploaded",
          "[video_core][texture_cache][image_pool]") {
    Fixture f;
    Cache& cache = *f.cache;
    const auto id = Access::Insert(cache, MakeInfo(), 0x100000, 0x10000);
    auto& image = Access::Image(cache, id);

    SECTION("The stale-page skip") {
        // Relies on no page of this range being marked as written by a buffer (process-wide
        // state): Nx2MayBeGpuWritten would then upload instead of skipping.
        Tegra::g_nx2_ampere.store(true);
        SCOPE_EXIT {
            Tegra::g_nx2_ampere.store(false);
        };
        Access::MarkStale(cache, image.cpu_addr, image.guest_size_bytes);
        image.recycled = true;
        Access::RefreshContents(cache, id);
        CheckPooledExit(f, id, RecycledCase::StaleSkip, true);
    }
    SECTION("The host-memory backoff for a large image") {
        Access::BackOffUploads(cache);
        image.guest_size_bytes = 64ULL << 20;
        image.recycled = true;
        Access::RefreshContents(cache, id);
        CheckPooledExit(f, id, RecycledCase::MemoryBackoff, false);
    }
    SECTION("A layered upload that cannot allocate") {
        // Its staging fails, before any guest memory is read.
        f.runtime.immediate_staging = true;
        f.runtime.staging_throws = true;
        image.flags |= VideoCommon::ImageFlagBits::CompactLayers;
        image.recycled = true;
        Access::RefreshContents(cache, id);
        CheckPooledExit(f, id, RecycledCase::LayersNoMemory, false);
    }
    SECTION("An upload that cannot allocate") {
        f.runtime.immediate_staging = true;
        g_upload_throws = true;
        SCOPE_EXIT {
            g_upload_throws = false;
        };
        image.recycled = true;
        Access::RefreshContents(cache, id);
        CheckPooledExit(f, id, RecycledCase::UploadNoMemory, false);
    }
    SECTION("A refresh that is not its first leaves it to the upload") {
        image.recycled = false;
        Access::BackOffUploads(cache);
        image.guest_size_bytes = 64ULL << 20;
        Access::RefreshContents(cache, id);
        CHECK(f.runtime.defined_calls == 0);
        CHECK(f.runtime.transitions == 1);
    }
}

TEST_CASE("A pooled image whose zeros failed to record keeps its mark if the throw is caught",
          "[video_core][texture_cache][image_pool]") {
    Fixture f;
    Cache& cache = *f.cache;
    const auto id = Access::Insert(cache, MakeInfo(), 0x100000, 0x10000);
    auto& image = Access::Image(cache, id);
    f.runtime.define_throws = true;

    SECTION("The host-memory backoff") {
        Access::BackOffUploads(cache);
        image.guest_size_bytes = 64ULL << 20;
        image.recycled = true;
        CHECK_THROWS_AS(Access::RefreshContents(cache, id), std::bad_alloc);
    }
    SECTION("The recovery from an upload that cannot allocate") {
        f.runtime.immediate_staging = true;
        g_upload_throws = true;
        SCOPE_EXIT {
            g_upload_throws = false;
        };
        image.recycled = true;
        CHECK_THROWS_AS(Access::RefreshContents(cache, id), std::bad_alloc);
    }
    CHECK(image.recycled);
    CHECK(f.runtime.defined_calls == 1);
    CHECK(f.runtime.transitions == 0);
    // Both paths leave the image modified, so were the exception caught, the next refresh that
    // leaves it without contents would ask for zeros again and consume the mark.
    REQUIRE(True(image.flags & VideoCommon::ImageFlagBits::CpuModified));
    f.runtime.define_throws = false;
    Access::BackOffUploads(cache);
    image.guest_size_bytes = 64ULL << 20;
    Access::RefreshContents(cache, id);
    CHECK(f.runtime.defined_calls == 2);
    CHECK_FALSE(image.recycled);
}

TEST_CASE("A clear drops only the uploads of the bound targets it writes whole",
          "[video_core][texture_cache]") {
    Fixture f;
    auto& cache = *f.cache;
    f.runtime.allow_cpu_uploads = true;
    using VideoCore::Surface::PixelFormat;
    constexpr GPUVAddr color0_addr = 0x100000;
    constexpr GPUVAddr color1_addr = 0x104000;
    constexpr GPUVAddr depth_addr = 0x108000;
    auto color_info = MakeInfo();
    auto depth_info = MakeInfo();
    depth_info.format = PixelFormat::D32_FLOAT;
    const auto color0 = Access::Insert(cache, color_info, color0_addr, 0x10000);
    const auto color1 = Access::Insert(cache, color_info, color1_addr, 0x14000);
    const auto depth = Access::Insert(cache, depth_info, depth_addr, 0x18000);
    std::array<VideoCommon::ImageViewId, VideoCommon::NUM_RT> colors{};
    colors[0] = Access::View(cache, color0);
    colors[1] = Access::View(cache, color1);
    const auto depth_view = Access::View(cache, depth);

    auto& regs = Access::Regs(cache);
    regs.rt_control.count.Assign(2);
    regs.rt_control.target0.Assign(0);
    regs.rt_control.target1.Assign(1);
    regs.rt[0].address_low = static_cast<u32>(color0_addr);
    regs.rt[1].address_low = static_cast<u32>(color1_addr);
    regs.zeta_enable = 1;
    regs.zeta.address_low = static_cast<u32>(depth_addr);
    regs.surface_clip.width.Assign(64);
    regs.surface_clip.height.Assign(64);
    regs.clear_control.use_scissor.Assign(0);

    // Every target holds guest data the game wrote; which uploads does a clear keep?
    const auto clear = [&](auto&& set_clear) {
        for (const auto id : {color0, color1, depth}) {
            Access::Image(cache, id).flags |= VideoCommon::ImageFlagBits::CpuModified;
        }
        regs.clear_surface.raw = 0;
        set_clear();
        f.runtime.uploaded.clear();
        Access::ClearBound(cache, colors, depth_view);
        auto uploaded = f.runtime.uploaded;
        std::ranges::sort(uploaded);
        return uploaded;
    };
    const auto all_channels = [&](u32 target) {
        regs.clear_surface.R.Assign(1);
        regs.clear_surface.G.Assign(1);
        regs.clear_surface.B.Assign(1);
        regs.clear_surface.A.Assign(1);
        regs.clear_surface.RT.Assign(target);
    };
    // A clear of colour target 0 writes it alone: the others keep their guest data.
    CHECK(clear([&] { all_channels(0); }) == std::vector<GPUVAddr>{color1_addr, depth_addr});
    CHECK(clear([&] { all_channels(1); }) == std::vector<GPUVAddr>{color0_addr, depth_addr});
    // With a channel masked, nothing is written whole.
    CHECK(clear([&] {
              all_channels(0);
              regs.clear_surface.A.Assign(0);
          }) == std::vector<GPUVAddr>{color0_addr, color1_addr, depth_addr});
    // A depth clear writes the depth target alone.
    CHECK(clear([&] { regs.clear_surface.Z.Assign(1); }) ==
          std::vector<GPUVAddr>{color0_addr, color1_addr});
    // From another layer, it writes nothing of a single-layer target.
    CHECK(clear([&] {
              all_channels(0);
              regs.clear_surface.layer.Assign(1);
          }) == std::vector<GPUVAddr>{color0_addr, color1_addr, depth_addr});
}

TEST_CASE("A clear refreshes a target bound at a slot it does not name and a 3D target",
          "[video_core][texture_cache]") {
    Fixture f;
    auto& cache = *f.cache;
    f.runtime.allow_cpu_uploads = true;
    constexpr GPUVAddr color_addr = 0x100000;
    constexpr GPUVAddr volume_addr = 0x10c000;
    const auto color = Access::Insert(cache, MakeInfo(), color_addr, 0x10000);
    auto volume_info = MakeInfo();
    volume_info.type = VideoCommon::ImageType::e3D;
    volume_info.size = {16, 16, 2};
    const auto volume = Access::Insert(cache, volume_info, volume_addr, 0x1c000);

    auto& regs = Access::Regs(cache);
    regs.surface_clip.width.Assign(64);
    regs.surface_clip.height.Assign(64);
    regs.clear_control.use_scissor.Assign(0);
    regs.rt_control.target0.Assign(0);
    regs.rt_control.target1.Assign(1);
    const auto clear = [&](const std::array<VideoCommon::ImageViewId, VideoCommon::NUM_RT>& colors,
                           u32 named) {
        for (const auto id : {color, volume}) {
            Access::Image(cache, id).flags |= VideoCommon::ImageFlagBits::CpuModified;
        }
        regs.clear_surface.raw = 0;
        regs.clear_surface.R.Assign(1);
        regs.clear_surface.G.Assign(1);
        regs.clear_surface.B.Assign(1);
        regs.clear_surface.A.Assign(1);
        regs.clear_surface.RT.Assign(named);
        f.runtime.uploaded.clear();
        Access::ClearBound(cache, colors, {});
        return f.runtime.uploaded;
    };

    // One target bound at slots 0 and 1, the clear naming slot 1: slot 0 is not the one the
    // clear writes, so the target is refreshed there first (wasted here, but by the rule), and
    // only then invalidated at slot 1.
    std::array<VideoCommon::ImageViewId, VideoCommon::NUM_RT> twice{};
    twice[0] = Access::View(cache, color);
    twice[1] = twice[0];
    regs.rt_control.count.Assign(2);
    regs.rt[0].address_low = static_cast<u32>(color_addr);
    regs.rt[1].address_low = static_cast<u32>(color_addr);
    CHECK(clear(twice, 1) == std::vector<GPUVAddr>{color_addr});

    // A 3D target: the clear writes only the slices bound, so its guest data is kept.
    std::array<VideoCommon::ImageViewId, VideoCommon::NUM_RT> volume_bound{};
    volume_bound[0] = Access::View(cache, volume, VideoCommon::ImageViewType::e3D);
    regs.rt_control.count.Assign(1);
    regs.rt[0].address_low = static_cast<u32>(volume_addr);
    regs.rt[1].address_low = 0;
    CHECK(clear(volume_bound, 0) == std::vector<GPUVAddr>{volume_addr});
}

TEST_CASE("The Xenoblade GOB selector covers XC2, DE and X",
          "[video_core][texture_cache][gob_layout]") {
    CHECK(VideoCommon::UsesXenobladeLutLayout(0x0400E95004038001ULL));
    CHECK(VideoCommon::UsesXenobladeLutLayout(0x0400FF500E34A001ULL));
    CHECK(VideoCommon::UsesXenobladeLutLayout(0x0400453019AA8001ULL));
    CHECK(VideoCommon::UsesXenobladeLutLayout(0x0100453019AA8000ULL));
    CHECK_FALSE(VideoCommon::UsesXenobladeLutLayout(0x0400C3F00006E000ULL));
}

TEST_CASE("The collector writes its victims back after one GPU wait",
          "[video_core][texture_cache][collector_writeback]") {
    Fixture f;
    auto& cache = *f.cache;
    f.runtime.allow_finish = true;
    f.runtime.separate_downloads = true;
    const auto info = MakeInfo();
    // Three GPU-written 64x64 RGBA8 images, 16 KiB of guest memory each, side by side.
    constexpr size_t GuestSize = 0x4000;
    constexpr std::array<u8, 3> fills{0xA1, 0xB2, 0xC3};
    std::array<VideoCommon::ImageId, 3> ids{};
    for (size_t i = 0; i < ids.size(); ++i) {
        ids[i] = Access::Insert(cache, info, 0x100000 + i * GuestSize, 0x10000 + i * GuestSize);
        const auto size = Access::Image(cache, ids[i]).unswizzled_size_bytes;
        Access::WriteGpu(cache, ids[i], std::vector<u8>(size, fills[i]));
    }
    const auto guest_filled = [&](size_t i, u8 value) {
        const u8* guest = f.bytes + i * GuestSize;
        return std::all_of(guest, guest + GuestSize, [value](u8 byte) { return byte == value; });
    };

    SECTION("Every victim lands") {
        Access::CollectOutOfMemory(cache);
        // One wait for the batch (it was one per image).
        CHECK(f.runtime.downloads == 3);
        CHECK(f.runtime.finishes == 1);
        for (size_t i = 0; i < ids.size(); ++i) {
            CAPTURE(i);
            CHECK(guest_filled(i, fills[i]));
            CHECK(Access::ImagesIn(cache, 0x10000 + i * GuestSize, GuestSize) == 0);
        }
    }
    SECTION("A victim under a collected guest write stays cached") {
        // A guest write into the second image's memory, collected but not applied yet.
        cache.SetPendingCpuWrites([](const std::function<void(DAddr, size_t)>& callback) {
            callback(0x10000 + GuestSize + 0x100, 0x10);
        });
        Access::CollectOutOfMemory(cache);
        CHECK(f.runtime.finishes == 1);
        CHECK(guest_filled(0, fills[0]));
        CHECK(guest_filled(1, 0));
        CHECK(guest_filled(2, fills[2]));
        CHECK(Access::ImagesIn(cache, 0x10000, GuestSize) == 0);
        CHECK(Access::ImagesIn(cache, 0x10000 + GuestSize, GuestSize) == 1);
        CHECK(Access::ImagesIn(cache, 0x10000 + 2 * GuestSize, GuestSize) == 0);
    }
    SECTION("Out of staging memory, the batch is written back to make room") {
        f.runtime.max_reserved = 1;
        Access::CollectOutOfMemory(cache);
        // The second and third requests failed while the batch held a buffer: each wrote the
        // batch back and was tried again alone.
        CHECK(f.runtime.downloads == 5);
        CHECK(f.runtime.finishes == 3);
        CHECK(f.runtime.reserved_downloads == 0);
        for (size_t i = 0; i < ids.size(); ++i) {
            CAPTURE(i);
            CHECK(guest_filled(i, fills[i]));
            CHECK(Access::ImagesIn(cache, 0x10000 + i * GuestSize, GuestSize) == 0);
        }
    }
    SECTION("A staging failure with an empty batch leaves nothing reserved") {
        f.runtime.max_reserved = 0;
        CHECK_THROWS(Access::CollectOutOfMemory(cache));
        CHECK(f.runtime.reserved_downloads == 0);
        CHECK(f.runtime.finishes == 0);
        for (size_t i = 0; i < ids.size(); ++i) {
            CHECK(Access::ImagesIn(cache, 0x10000 + i * GuestSize, GuestSize) == 1);
        }
    }
}
