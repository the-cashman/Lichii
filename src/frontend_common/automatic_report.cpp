// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstring>
#include <ctime>
#include <functional>
#include <span>
#include <utility>

#include <fmt/format.h>

#include "common/code_module.h"
#include "common/literals.h"
#include "common/memory_detect.h"
#include "common/scm_rev.h"
#include "common/settings.h"
#include "frontend_common/automatic_report.h"
#include "frontend_common/bug_report_upload.h"

#ifdef ARCHITECTURE_x86_64
#include "common/cpu_features.h"
#endif

namespace BugReports {

namespace {

using nlohmann::json;

constexpr size_t MaxFrames = 64;
constexpr std::string_view Other = "other";
/// The game's own code, which is in no module
constexpr std::string_view Guest = "guest";

/// The settings that change how games run. Never add one that holds text, a time or a seed.
constexpr auto SettingNames = std::to_array<std::string_view>({
    // Core and processor
    "use_multi_core", "memory_layout_mode", "use_speed_limit", "speed_limit", "sync_core_speed",
    "cpu_backend", "cpu_accuracy", "use_custom_cpu_ticks", "cpu_ticks", "yield_backoff",
#ifdef ARCHITECTURE_x86_64
    "static_cpu",
#endif
    "fast_cpu_time", "fast_gpu_time", "use_docked_mode",
    "cpuopt_page_tables", "cpuopt_block_linking", "cpuopt_return_stack_buffer",
    "cpuopt_fast_dispatcher", "cpuopt_context_elimination", "cpuopt_const_prop", "cpuopt_misc_ir",
    "cpuopt_reduce_misalign_checks", "cpuopt_fastmem", "cpuopt_fastmem_exclusives",
    "cpuopt_recompile_exclusives", "cpuopt_ignore_memory_aborts",
    "cpuopt_unsafe_host_mmu", "cpuopt_unsafe_unfuse_fma", "cpuopt_unsafe_reduce_fp_error",
    "cpuopt_unsafe_ignore_standard_fpcr", "cpuopt_unsafe_inaccurate_nan",
    "cpuopt_unsafe_fastmem_check", "cpuopt_unsafe_ignore_global_monitor",
    // Graphics
    "backend", "graphics_path", "resolution_setup", "use_vsync", "fps_limit", "nx2_frame_rate_limit",
    "scaling_filter", "anti_aliasing", "oot_anti_aliasing", "aspect_ratio", "fullscreen_mode",
    "hdr_mode", "hdr_swapchain", "game_dlss_network", "nvidia_dlss", "nvidia_dlss_quality",
    "nvidia_dlss_preset", "ocarina_fsr", "amd_fsr4", "post_shader_enabled",
    "frame_gen", "frame_gen_type", "frame_gen_multiplier", "frame_gen_target_rate",
    "frame_gen_flow_scale_auto", "frame_gen_flow_scale", "frame_gen_queue_target",
    "frame_gen_flyhigh_protect_hud", "frame_gen_flyhigh_precise_motion",
    "frame_gen_flyhigh_gpu_priority", "use_asynchronous_gpu_emulation",
    "gpu_accuracy", "dma_accuracy", "gpu_fence_behavior", "native_compute_write_mark",
    "vram_usage_mode", "nvdec_emulation", "max_anisotropy", "accelerate_astc", "frame_pacing_mode",
    "astc_recompression", "sync_memory_operations", "force_max_clock", "use_disk_shader_cache",
    "use_vulkan_driver_pipeline_cache", "native_async_draws", "native_pipeline_wait_ms",
    "skip_unbuilt_mesh_draws", "precache_shaders", "build_all_cached_shaders",
    "enable_compute_pipelines", "use_video_framerate", "mkw_30fps", "mkw_60fps",
    "mkw_60fps_fallback", "mkw_dynamic_fps", "hyrule_dynamic_fps", "hyrule_30fps",
    "fe_60fps", "fe_dynamic_fps",
    "use_reactive_flushing", "barrier_feedback_loops", "enable_buffer_history", "render_thread",
    "dyna_state", "sample_shading_fraction",
    "vertex_input_dynamic_state", "mesh_shaders", "skip_cpu_inner_invalidation",
    "async_presentation", "fix_bloom_effects", "emulate_bgr565", "use_asynchronous_shaders",
    "gpu_unswizzle_texture_size", "gpu_unswizzle_stream_size", "gpu_unswizzle_chunk_size",
    "gpu_unswizzle_enabled", "pin_gpu_threads",
    // Debugging
    "debug", "shader_feedback", "use_graphics_pipeline_library", "nsight_aftermath",
    "disable_shader_loop_safety_checks", "disable_buffer_reorder",
    "disable_macro_jit", "disable_macro_hle",
});

/// The modules a frame can name. Any other can be a program of the player's own.
constexpr auto WindowsModules = std::to_array<std::string_view>({
    "lichii.exe", "ntdll.dll", "kernel32.dll", "kernelbase.dll", "ucrtbase.dll", "msvcrt.dll",
    "msvcp140.dll", "msvcp140_1.dll", "vcruntime140.dll", "vcruntime140_1.dll", "user32.dll",
    "win32u.dll", "gdi32.dll", "gdi32full.dll", "combase.dll", "ole32.dll", "rpcrt4.dll",
    "ws2_32.dll", "mswsock.dll", "dxgi.dll", "d3d11.dll", "d3d12.dll", "d3d12core.dll",
    "dcomp.dll", "dwmapi.dll", "vulkan-1.dll", "nvoglv64.dll", "nvgpucomp64.dll", "nvwgf2umx.dll",
    "nvcuda64.dll", "nvcuvid.dll", "nvapi64.dll", "amdvlk64.dll", "amdxc64.dll", "amdxx64.dll",
    "atidxx64.dll", "atiadlxx.dll", "amfrt64.dll", "igvk64.dll", "igc64.dll", "igdgmm64.dll",
    "audioses.dll", "mmdevapi.dll", "xinput1_4.dll", "hid.dll", "dinput8.dll",
    "sl.interposer.dll", "sl.common.dll", "sl.dlss_g.dll", "nvngx_dlss.dll", "nvngx_dlssg.dll",
    "qt6core.dll", "qt6gui.dll", "qt6widgets.dll", "qt6svg.dll", "qwindows.dll",
});

/// Without their version, which follows ".so".
constexpr auto LinuxModules = std::to_array<std::string_view>({
    "libc", "libm", "libstdc++", "libgcc_s", "libpthread", "ld-linux-x86-64", "ld-linux-aarch64",
    "libvulkan", "libvulkan_radeon", "libvulkan_intel", "libvulkan_intel_hasvk",
    "libvulkan_nouveau", "libvulkan_lvp", "amdvlk64", "libnvidia-glcore", "libnvidia-eglcore",
    "libnvidia-gpucomp", "libnvidia-glvkspirv", "libnvidia-tls", "libnvcuvid", "libcuda",
    "libGLX_nvidia", "libLLVM", "libdrm", "libdrm_amdgpu", "libxcb", "libX11", "libX11-xcb",
    "libwayland-client", "libasound", "libpulse", "libpipewire-0.3", "libQt6Core", "libQt6Gui",
    "libQt6Widgets", "libQt6WaylandClient", "libQt6XcbQpa", "libcrypto", "libssl",
});

/// The names Lichii gives its threads.
constexpr auto ThreadNames = std::to_array<std::string_view>({
    "main", "AudioManager", "AudioRenderSystemManager", "BugReportUpload", "CPUCore_0",
    "CPUCore_1", "CPUCore_2", "CPUCore_3", "CPUThread", "DSP_AudioRenderer_Main",
    "DSP_OpusDecoder_Init", "DSP_OpusDecoder_Main", "DebugServer", "DualSenseBTHaptics",
    "EmuControlThread", "FreezeWatch", "GPU", "GPUBack", "GPUFencingThread", "GPURender", "GPUSnapshot",
    "HostTiming", "JoyconInput", "JoyconScanThread", "LogFlush", "NullSinkStream",
    "PlayTimeReport", "ShaderCacheWriter", "ShaderJobsCpu", "ShaderJobsDriver", "ShaderWarmBuild",
    "StallWatch", "TextureDecoder", "TimeWorker", "VSyncThread", "VkFragmentBuilder", "VkPipelineSerialization",
    "VulkanPresent", "VulkanPresentWait", "VulkanPresentWatch", "VulkanWorker", "ZeroTrim",
    "am:EventObserver", "nx2:ColdHint", "nx2:vdec",
});

using NamePair = std::pair<std::string_view, std::string_view>;
[[maybe_unused]] constexpr auto LinuxSystems = std::to_array<NamePair>({
    {"arch", "Arch Linux"}, {"bazzite", "Bazzite"}, {"cachyos", "CachyOS"}, {"debian", "Debian"},
    {"endeavouros", "EndeavourOS"}, {"fedora", "Fedora"}, {"gentoo", "Gentoo"},
    {"linuxmint", "Linux Mint"}, {"manjaro", "Manjaro"}, {"nixos", "NixOS"}, {"nobara", "Nobara"},
    {"opensuse-leap", "openSUSE Leap"}, {"opensuse-tumbleweed", "openSUSE Tumbleweed"},
    {"pop", "Pop OS"}, {"steamos", "SteamOS"}, {"ubuntu", "Ubuntu"}, {"void", "Void Linux"},
    {"zorin", "Zorin OS"},
});

constexpr auto Processors =
    std::to_array<std::string_view>({"AMD ", "Intel", "Apple M", "Snapdragon", "Ampere"});
constexpr auto GraphicsCards = std::to_array<std::string_view>(
    {"NVIDIA ", "GeForce ", "Quadro ", "Tegra ", "AMD ", "Radeon", "Intel", "Apple M", "Adreno",
     "Qualcomm", "Mali", "Turnip", "llvmpipe"});

template <typename List, typename Value>
bool Holds(const List& list, const Value& value) {
    return std::ranges::find(list, value) != std::ranges::end(list);
}

bool IsDigit(char c) {
    return c >= '0' && c <= '9';
}

char Lower(char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

bool IsHex(std::string_view text) {
    return !text.empty() && std::ranges::all_of(text, [](char c) {
        return IsDigit(c) || (c >= 'a' && c <= 'f');
    });
}

/// One to four numbers with points between them, or nothing.
std::string Version(std::string_view text) {
    size_t digits = 0;
    size_t numbers = 1;
    for (const char c : text) {
        if (IsDigit(c) && digits < 5) {
            ++digits;
        } else if (c == '.' && digits != 0 && numbers < 4) {
            digits = 0;
            ++numbers;
        } else {
            return {};
        }
    }
    return digits != 0 ? std::string{text} : std::string{};
}

/// A processor or graphics card that starts with a known maker, or "other". The name comes from
/// the hardware or its driver, and a virtual machine can give it any.
std::string Model(std::string_view text, std::span<const std::string_view> makers) {
    text = text.substr(0, text.find('\0'));
    text = text.substr(0, text.find(" @"));
    std::string out;
    for (const char c : text) {
        if (c != ' ' || (!out.empty() && out.back() != ' ')) {
            out += c;
        }
    }
    if (out.ends_with(' ')) {
        out.pop_back();
    }
    std::string_view name{out};
    if (const size_t generation = name.find("th Gen "); generation <= 2) {
        name.remove_prefix(generation + 7);
    }
    const bool known =
        out.size() <= 100 && std::ranges::any_of(makers, std::bind_front(
                                 [](std::string_view all, std::string_view maker) {
                                     return all.starts_with(maker);
                                 },
                                 name)) &&
        std::ranges::all_of(out, [](char c) {
            return IsDigit(c) || (Lower(c) >= 'a' && Lower(c) <= 'z') ||
                   Holds(std::string_view{" ()/.,+_-"}, c);
        });
    return known ? out : std::string{Other};
}

std::string Processor() {
#ifdef ARCHITECTURE_x86_64
    const auto& name = Common::g_cpu_caps.cpu_string;
    return Model({name, sizeof(name)}, Processors);
#else
    return std::string{Other};
#endif
}

/// The size a PC is sold with, since the exact one tells PCs apart.
u32 MemorySize() {
    using namespace Common::Literals;
    const u64 bytes = Common::GetMemInfo().TotalPhysicalMemory;
    for (const u32 size : {2, 4, 8, 12, 16, 24, 32, 48, 64, 96, 128}) {
        if (bytes <= size * 1_GiB + 512_MiB) {
            return size;
        }
    }
    return 256;
}

std::string System(const SessionFacts& facts) {
#ifdef _WIN32
    // The kernel version is 10.0.<build>.
    const std::string kernel = Version(facts.kernel_version);
    const size_t point = kernel.rfind('.');
    return fmt::format("Windows {}{}", facts.system_version == "11" ? "11" : "10",
                       point != std::string::npos ? " " + kernel.substr(point + 1) : "");
#else
#ifdef __APPLE__
    const std::string_view name = "macOS";
#else
    const auto known = std::ranges::find(LinuxSystems, facts.system, &NamePair::first);
    if (known == LinuxSystems.end()) {
        return "Linux";
    }
    const std::string_view name = known->second;
#endif
    const std::string version = Version(facts.system_version);
    return version.empty() ? std::string{name} : fmt::format("{} {}", name, version);
#endif
}

/// The settings that are not at their default, as switches and numbers.
json ChangedSettings() {
    json out = json::object();
    const auto& settings = Settings::values.linkage.by_key;
    for (const std::string_view name : SettingNames) {
        const auto found = settings.find(std::string{name});
        if (found == settings.end()) {
            continue;
        }
        const std::string value = found->second->ToString();
        if (value == found->second->DefaultToString()) {
            continue;
        }
        s64 number{};
        const char* const end = value.data() + value.size();
        const auto [stopped, error] = std::from_chars(value.data(), end, number);
        if (value == "true" || value == "false") {
            out[std::string{name}] = value == "true";
        } else if (error == std::errc{} && stopped == end) {
            out[std::string{name}] = number;
        }
    }
    return out;
}

struct MemoryField {
    const char* name;
    std::optional<u64> Common::MemoryNumbers::Numbers::*number;
    u64 unit;
    /// Units that are sent as one. The limit and what the graphics driver allows can stay the same
    /// on a PC, so an exact one would tell it from others.
    u64 step = 1;
};

constexpr u64 KiB = 1024;
constexpr u64 MiB = KiB * KiB;
/// The most the server takes
constexpr u64 MaxMemory = MiB * MiB * 16;
constexpr u32 MaxGraphicsCards = 64;

constexpr auto MemoryFields = std::to_array<MemoryField>({
    {"pc_limit_mib", &Common::MemoryNumbers::Numbers::pc_limit, MiB, 1024},
    {"pc_left_mib", &Common::MemoryNumbers::Numbers::pc_left, MiB},
    {"pc_lichii_mib", &Common::MemoryNumbers::Numbers::pc_lichii, MiB},
    {"graphics_used_mib", &Common::MemoryNumbers::Numbers::graphics_used, MiB},
    {"graphics_available_mib", &Common::MemoryNumbers::Numbers::graphics_available, MiB, 128},
    {"refused_pc_kib", &Common::MemoryNumbers::Numbers::refused_pc, KiB},
    {"refused_graphics_kib", &Common::MemoryNumbers::Numbers::refused_graphics, KiB},
});

void AddMemory(json& report, const Common::MemoryNumbers::Numbers& numbers) {
    json memory = json::object();
    for (const auto& [name, number, unit, step] : MemoryFields) {
        const auto& bytes = numbers.*number;
        if (bytes && *bytes <= MaxMemory) {
            const u64 part = unit * step;
            memory[name] = (*bytes + part / 2) / part * step;
        }
    }
    if (!memory.empty()) {
        report["memory"] = std::move(memory);
    }
}

/// A VkResult's name, or nothing for one that Vulkan's headers didn't know.
std::string_view VulkanError(std::string_view name) {
    const bool known = name.starts_with("VK_ERROR_") || name == "VK_INCOMPLETE" ||
                       name == "VK_NOT_READY" || name == "VK_TIMEOUT";
    const bool valid = known && name.size() <= 80 && std::ranges::all_of(name, [](char c) {
        return IsDigit(c) || (c >= 'A' && c <= 'Z') || c == '_';
    });
    return valid ? name : std::string_view{};
}

/// Today in UTC. A time would put the reports of one player in order.
std::string Today() {
    const std::chrono::year_month_day day{
        std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now())};
    return fmt::format("{:04}-{:02}-{:02}", static_cast<int>(day.year()),
                       static_cast<unsigned>(day.month()), static_cast<unsigned>(day.day()));
}

json EmptyFailure() {
    return {{"code", ""}, {"where", ""}, {"thread", ""}, {"frames", json::array()}};
}

json Report(const SessionFacts& facts) {
    const auto program = Common::MainCodeModule();
    json out = {
        {"schema", 1},
        {"kind", ""},
        {"day", Today()},
        {"build",
         {{"tag", PublishedBuildTag()},
          {"commit", std::string{Common::g_scm_rev}},
          {"channel", Channel()},
          {"id", program ? program->build_id : std::string{}}}},
        {"platform", {{"os", HostOs()}, {"os_version", System(facts)}, {"arch", HostArch()}}},
        {"game", nullptr},
        {"state", facts.in_game ? "loading" : "menu"},
        {"hardware",
         {{"cpu", Processor()},
          {"memory_gib", MemorySize()},
          {"gpu", facts.gpu.empty() ? std::string{} : Model(facts.gpu, GraphicsCards)},
          // The renderer puts the vendor's name in front of the version.
          {"gpu_driver", Version(std::string_view{facts.gpu_driver}.substr(
                             facts.gpu_driver.rfind(' ') + 1))},
          {"gpu_api", Version(facts.gpu_api)}}},
        {"failure", EmptyFailure()},
        {"settings", ChangedSettings()},
    };
    if (facts.in_game && facts.vtx_hle_active &&
        (out["settings"].contains("graphics_path") || *facts.vtx_hle_active ||
         Settings::ResolveNvnHle().hle)) {
        out["settings"]["vtx_hle_active"] = *facts.vtx_hle_active;
    }
    // Homebrew has other IDs.
    if (const u64 family = facts.program_id >> 48; family == 0x0100 || family == 0x0400) {
        out["game"] = {{"program_id", fmt::format("{:016X}", facts.program_id)},
                       {"version", Version(facts.game_version)}};
    }
    return out;
}

std::string Code(std::string_view text) {
    constexpr auto names = std::to_array<std::string_view>({"SIGSEGV", "SIGBUS", "SIGILL", "SIGFPE",
                                                            "SIGTRAP", "SIGABRT", "abort()",
                                                            "CRT invalid-parameter failure",
                                                            "queries_missing"});
    const bool exception = text.size() == 10 && text.starts_with("0x") && IsHex(text.substr(2));
    return exception || Holds(names, text) ? std::string{text} : std::string{};
}

/// A source file of Lichii, which all have such names.
std::string Source(std::string_view text) {
    const std::string_view name = text.substr(0, text.find('.'));
    const std::string_view type = text.substr(name.size());
    const bool valid =
        !name.empty() && name.size() <= 60 && (type == ".cpp" || type == ".h") &&
        std::ranges::all_of(
            name, [](char c) { return IsDigit(c) || (c >= 'a' && c <= 'z') || c == '_'; });
    return valid ? std::string{text} : std::string{};
}

std::string Thread(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    // Linux keeps 15 characters of a name.
    const auto known = std::ranges::find_if(ThreadNames, [&](std::string_view name) {
        return name == text || (text.size() == 15 && name.starts_with(text));
    });
    return std::string{known != ThreadNames.end() ? *known : Other};
}

std::string Module(std::string_view text) {
    if (text == Guest || text == "lichii") {
        return std::string{text};
    }
    if (const size_t type = text.find(".so"); type != std::string_view::npos) {
        std::string_view name = text.substr(0, type);
        // libLLVM.so.19.1 and libLLVM-19.so.1 are both in use.
        if (name.starts_with("libLLVM-")) {
            name = "libLLVM";
        }
        const auto known = std::ranges::find(LinuxModules, name);
        return known != LinuxModules.end() ? fmt::format("{}.so", *known) : std::string{Other};
    }
    const bool known = std::ranges::any_of(WindowsModules, [&](std::string_view module) {
        return std::ranges::equal(module, text, {}, {}, Lower);
    });
    return std::string{known ? text : Other};
}

json Frame(std::string_view text) {
    const size_t space = text.rfind(' ');
    const std::string module = Module(text.substr(0, space));
    const std::string_view offset =
        space == std::string_view::npos ? std::string_view{} : text.substr(space + 1);
    const bool usable = module != Other && module != Guest && offset.starts_with("0x") &&
                        offset.size() <= 18 && IsHex(offset.substr(2));
    return {{"module", module}, {"offset", usable ? std::string{offset} : "0x0"}};
}

} // namespace

bool CanReportAutomatically() {
    return !BuiltInServer().empty() && !PublishedBuildTag().empty();
}

bool WatchesForFreezes() {
    return Channel() != "stable";
}

std::string SessionContext(const SessionFacts& facts) {
    return json{{"title", facts.game_title}, {"report", Report(facts)}}.dump(
        -1, ' ', true, json::error_handler_t::replace);
}

std::optional<AutomaticReport> ReadCrashRecord(std::string_view record) {
    const auto next_line = [&] {
        const size_t end = record.find('\n');
        const std::string_view line = record.substr(0, end);
        record.remove_prefix(end == std::string_view::npos ? record.size() : end + 1);
        return line;
    };
    if (next_line() != "lichii-crash-record 1") {
        return std::nullopt;
    }
    AutomaticReport report;
    json failure = EmptyFailure();
    std::string kind;
    Common::MemoryNumbers::Numbers memory;
    bool presented = false;
    while (!record.empty()) {
        const std::string_view line = next_line();
        const std::string_view key = line.substr(0, line.find(' '));
        const std::string_view value = line.substr(std::min(line.size(), key.size() + 1));
        if (key == "context") {
            const json context = json::parse(value, nullptr, false);
            const auto body = context.find("report");
            const auto title = context.find("title");
            if (!context.is_object() || body == context.end() || !body->is_object() ||
                title == context.end() || !title->is_string()) {
                return std::nullopt;
            }
            report.body = *body;
            report.title = *title;
        } else if (key == "kind") {
            kind = value;
        } else if (key == "code") {
            failure["code"] = Code(value);
        } else if (key == "where") {
            failure["where"] = Source(value);
        } else if (key == "thread") {
            failure["thread"] = Thread(value);
        } else if (key == "presented") {
            presented = true;
        } else if (key == "memory") {
            const std::string_view name = value.substr(0, value.find(' '));
            const std::string_view size = value.substr(std::min(value.size(), name.size() + 1));
            const auto known = std::ranges::find(Common::MemoryNumbers::Names, name,
                                                 [](const auto& item) { return item.first; });
            if (known != Common::MemoryNumbers::Names.end() && size.starts_with("0x")) {
                u64 bytes{};
                const char* const end = size.data() + size.size();
                const auto [stopped, error] = std::from_chars(size.data() + 2, end, bytes, 16);
                if (error == std::errc{} && stopped == end) {
                    memory.*known->second = bytes;
                }
            }
        } else if (key == "frame" && failure["frames"].size() < MaxFrames) {
            failure["frames"].push_back(Frame(value));
        }
    }
    const bool crash = kind == "crash";
    if (!report.body.is_object() || (crash && failure["code"] == "") ||
        (!crash && kind != "device_lost" && kind != "out_of_memory")) {
        return std::nullopt;
    }
    if (crash && failure["frames"].empty()) {
        failure["frames"].push_back(Frame({}));
    }
    report.body["kind"] = kind;
    report.body["failure"] = std::move(failure);
    AddMemory(report.body, memory);
    if (presented && report.body["state"] == "loading") {
        report.body["state"] = "running";
    }
    return report;
}

AutomaticReport Sendable(AutomaticReport report, bool knows_numbers) {
    if (!knows_numbers) {
        report.body.erase("memory");
        report.body.erase("graphics_start");
    }
    return report;
}

AutomaticReport LaunchFailure(const SessionFacts& facts, std::string_view reason,
                              const LaunchNumbers& numbers) {
    AutomaticReport report{.title = facts.game_title, .body = Report(facts)};
    report.body["kind"] = "launch_failed";
    report.body["failure"]["code"] = std::string{reason};
    const bool graphics = reason == "video_core";
    if (numbers.memory &&
        (reason == "memory" ||
         (graphics && numbers.vulkan_error.starts_with("VK_ERROR_OUT_OF_") &&
          numbers.vulkan_error.ends_with("_MEMORY")))) {
        AddMemory(report.body, *numbers.memory);
    }
    json start = json::object();
    if (const auto error = VulkanError(numbers.vulkan_error); !error.empty()) {
        start["error"] = std::string{error};
    }
    if (numbers.graphics_cards && *numbers.graphics_cards <= MaxGraphicsCards) {
        start["cards"] = *numbers.graphics_cards;
    }
    if (graphics && !start.empty()) {
        report.body["graphics_start"] = std::move(start);
    }
    return report;
}

std::vector<std::filesystem::path> CrashRecords(const std::filesystem::path& directory) {
    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> found;
    std::error_code error;
    for (const auto& item : std::filesystem::directory_iterator{directory, error}) {
        if (item.path().filename().u8string().starts_with(u8"crash-") &&
            item.path().extension() == ".txt") {
            found.emplace_back(item.last_write_time(error), item.path());
        }
    }
    std::ranges::sort(found, std::ranges::greater{});
    std::vector<std::filesystem::path> paths;
    for (auto& [time, path] : found) {
        paths.push_back(std::move(path));
    }
    return paths;
}

bool SameFailure(const json& a, const json& b) {
    return std::ranges::all_of(
        std::to_array<const char*>({"kind", "build", "game", "failure"}),
        [&](const char* key) { return a.contains(key) && b.contains(key) && a[key] == b[key]; });
}

std::vector<std::string_view> ReportedSettings() {
    return {SettingNames.begin(), SettingNames.end()};
}

} // namespace BugReports
