// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <mutex>
#include <optional>
#include <filesystem>
#include <string_view>
#include <string>
#include <unordered_map>
#include <vector>
#include "common/debug.h"
#include "common/farpoint_probe.h"
#include "common/path_util.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "shader_recompiler/resource.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_hle.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Common {
// Kept in texture_cache.cpp (layered images with levels written by draws or dispatches).
extern std::mutex g_probe_written_mutex;
extern std::set<VAddr> g_probe_written;
} // namespace Common

namespace Vulkan {

// Diagnostic (Farpoint: the green world). A sky-light cube (RGBA16F, 128 a side, 8 levels) was
// caught with the green channel of its smaller levels at 10000 wherever the sky capture is
// empty, while red and blue are near 0 (UE4 clears its scratch cubes to 0, 10000, 0, 0). To
// see how such a cube gets its levels, GPU work that writes into a layered image with levels,
// or into a small square RGBA16F target, is listed in the log with what that work reads. A
// target address and shader pair is listed the first time it is seen and again after 120 s,
// at most 12000 lines (layered images with levels: every write, see TakeLayered).
// SHADPS4_PROBE_WATCH=0 turns it off.
namespace ProbeWatch {
using Clock = std::chrono::steady_clock;
struct Sampled {
    VideoCore::ImageId image_id;
    VAddr image_address;
    VAddr address;
    vk::Format format;
    u32 width;
    u32 base_level;
    u32 levels;
    u32 base_layer;
    u32 layers;
    u32 image_levels;
    u32 image_layers;
    bool storage;
    bool watched;
    bool layered;
};
static std::vector<Sampled> g_sampled; // GPU thread only, for the draw or dispatch being bound
static std::unordered_map<u64, Clock::time_point> g_seen;
static u32 g_lines = 0;
static const Clock::time_point g_start = Clock::now();

static bool Enabled() {
    static const bool on = [] {
        const char* value = std::getenv("SHADPS4_PROBE_WATCH");
        return value == nullptr || value[0] != '0';
    }();
    return on;
}

static bool Watched(const VideoCore::Image& image, u32 width, u32 height) {
    return (image.info.resources.layers >= 6 && image.info.resources.levels > 1) ||
           (image.info.pixel_format == vk::Format::eR16G16B16A16Sfloat && width == height &&
            width <= 512);
}

static bool Take(u64 key) {
    if (g_lines >= 12000) {
        return false;
    }
    const auto now = Clock::now();
    auto [it, inserted] = g_seen.try_emplace(key, now);
    if (!inserted) {
        if (now - it->second < std::chrono::seconds{120}) {
            return false;
        }
        it->second = now;
    }
    ++g_lines;
    return true;
}

// Layered images with levels (cubes with smaller copies): every write is listed, not just the
// first per target and shader, so that a whole sky capture can be followed face by face; at
// most 8000 such lines. Their addresses are kept for the texture capture.
static u32 g_layered_lines = 0;

static bool IsLayeredWithLevels(const VideoCore::Image& image) {
    return image.info.resources.layers >= 6 && image.info.resources.levels > 1;
}

static bool TakeLayered(VAddr image_address) {
    {
        std::scoped_lock lock{Common::g_probe_written_mutex};
        Common::g_probe_written.insert(image_address);
    }
    if (g_layered_lines >= 8000) {
        return false;
    }
    ++g_layered_lines;
    return true;
}

// A sky capture ends with a dispatch that writes the last level of a cube while reading other
// cubes (Farpoint: filtered levels copied from the two scratch cubes into the final one). The
// cubes it read and wrote are then written out at once to user/captures/sky-<ms>, with the
// share of their level-1 texels at the scratch clear value, for at most 40 captures.
struct SkyDump {
    VideoCore::ImageId target;
    VAddr target_address;
    std::vector<std::pair<VideoCore::ImageId, VAddr>> sources;
};
static std::unordered_map<VAddr, std::vector<std::pair<VideoCore::ImageId, VAddr>>> g_sources;
static std::optional<SkyDump> g_pending_dump;
static u32 g_sky_dumps = 0;

// Off unless SHADPS4_SKY_DUMPS=1: with the automatic dumps on (build 61), the HZB occlusion test
// judged visible rocks hidden (pop-in), reproduced twice and gone with build 60; the cause is
// not understood. Ctrl+Shift+X still writes the written cubes out (the *_written files).
static bool SkyDumpsEnabled() {
    static const bool on = [] {
        const char* value = std::getenv("SHADPS4_SKY_DUMPS");
        return value != nullptr && value[0] == '1';
    }();
    return on;
}

static double Seconds() {
    return std::chrono::duration<double>(Clock::now() - g_start).count();
}

static std::string Describe(bool storage) {
    std::string out;
    for (const auto& s : g_sampled) {
        if (s.storage != storage) {
            continue;
        }
        out += fmt::format(" [{:#x}", s.address);
        if (s.image_address != s.address) {
            out += fmt::format(" in {:#x}", s.image_address);
        }
        out += fmt::format(" {} {}w level {}+{} layer {}+{} of {}/{}]", vk::to_string(s.format),
                           s.width, s.base_level, s.levels, s.base_layer, s.layers,
                           s.image_levels, s.image_layers);
    }
    return out.empty() ? std::string{" none"} : out;
}
} // namespace ProbeWatch

static Shader::PushData MakeUserData(const AmdGpu::Regs& regs) {
    // TODO(roamic): Add support for multiple viewports and geometry shaders when ViewportIndex
    // is encountered and implemented in the recompiler.
    Shader::PushData push_data{};
    push_data.xoffset = regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f;
    push_data.xscale = regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f;
    push_data.yoffset = regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f;
    push_data.yscale = regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f;
    return push_data;
}

Rasterizer::Rasterizer(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                       AmdGpu::Liverpool* liverpool_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, page_manager{this},
      buffer_cache{instance, scheduler, runtime, liverpool_, texture_cache, page_manager},
      texture_cache{instance, scheduler, runtime, liverpool_, buffer_cache, page_manager},
      liverpool{liverpool_}, memory{Core::Memory::Instance()},
      pipeline_cache{instance, scheduler, liverpool, buffer_cache.GetSparsePageShift()},
      host_markers_enabled{EmulatorSettings.IsVkHostMarkersEnabled()},
      guest_markers_enabled{EmulatorSettings.IsVkGuestMarkersEnabled()} {
    if (!EmulatorSettings.IsNullGPU()) {
        liverpool->BindRasterizer(this);
    }
    memory->SetRasterizer(this);

    scheduler.SetSubmitCallback([this](Vulkan::SubmitInfo& info) {
        runtime.FlushBarriers();
        buffer_cache.SubmitPendingArenaBinds(info);
        if (farpoint_dlss) {
            farpoint_dlss->OnSubmit(info);
        }
    });
    farpoint_dlss = std::make_unique<FarpointDlss::Pass>(instance, scheduler, runtime);
}

Rasterizer::~Rasterizer() = default;

bool Rasterizer::FilterDraw() {
    const auto& regs = liverpool->regs;
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::EliminateFastClear) {
        // Clears the render target if FCE is launched before any draws
        EliminateFastClear();
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::FmaskDecompress) {
        // TODO: check for a valid MRT1 to promote the draw to the resolve pass.
        LOG_TRACE(Render_Vulkan, "FMask decompression pass skipped");
        ScopedMarkerInsert("FmaskDecompress");
        EliminateFastClear();
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Resolve) {
        LOG_TRACE(Render_Vulkan, "Resolve pass");
        Resolve();
        return false;
    }
    if (regs.primitive_type == AmdGpu::PrimitiveType::None) {
        LOG_TRACE(Render_Vulkan, "Primitive type 'None' skipped");
        ScopedMarkerInsert("PrimitiveTypeNone");
        return false;
    }

    const bool cb_disabled =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    const auto depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const auto stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    if (cb_disabled && (depth_copy || stencil_copy)) {
        // Games may disable color buffer and enable force depth/stencil dirty and valid to
        // do a copy from one depth-stencil surface to another, without a pixel shader.
        // We need to detect this case and perform the copy, otherwise it will have no effect.
        LOG_TRACE(Render_Vulkan, "Performing depth-stencil override copy");
        DepthStencilCopy(depth_copy, stencil_copy);
        return false;
    }

    return true;
}

void Rasterizer::PrepareRenderState(const GraphicsPipeline* pipeline) {
    // Prefetch render targets to handle overlaps with bound textures (e.g. mipgen)
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = liverpool->regs;
    if (regs.color_control.degamma_enable) {
        LOG_WARNING(Render_Vulkan, "Color buffers require gamma correction");
    }

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    for (s32 cb = 0; cb < std::bit_width(key.mrt_mask); ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        if (skip_cb_binding || !col_buf || !target_mask || (key.mrt_mask & (1 << cb)) == 0) {
            image_id = {};
            continue;
        }
        const auto& hint = liverpool->last_cb_extent[cb];
        std::construct_at(&desc, col_buf, hint);
        image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    }

    if ((regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
        (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid())) {
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& hint = liverpool->last_db_extent;
        auto& [image_id, desc] = db_desc;
        std::construct_at(&desc, regs.depth_buffer, regs.depth_view, regs.depth_control,
                          htile_address, hint);
        image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    } else {
        db_desc.image_id = {};
    }
}

} // namespace Vulkan

namespace Common {
// Switches Farpoint's keys can flip while it runs (see vr_tracker.cpp).
std::atomic<int> g_partial_stencil_clears{-1}; // -1: not read yet; 1 on; 0 off (Ctrl+Shift+P)
std::atomic<bool> g_relax_depth_equal{false};   // Ctrl+Shift+E
std::atomic<u32> g_frame_capture_requests{0};   // Ctrl+Shift+C
// Draws left out, to find which part of a frame a fault comes from. Bit 0: draws into three
// colour targets at once with blending (Farpoint: surface decals, Ctrl+Shift+D). Bit 1: blended
// draws into the scene's colour only (Farpoint: see-through surfaces, Ctrl+Shift+T).
std::atomic<u32> g_skip_draws{0};
std::atomic<u32> g_view_dump_requests{0}; // Ctrl+Shift+W (see DlssProbe)
} // namespace Common

namespace Vulkan {

// DLSS groundwork (Farpoint, diagnostic). Farpoint has no temporal anti-aliasing: each eye ends
// with FXAA, after the tone mapper. DLSS would take FXAA's place, and needs per eye: the colour
// FXAA reads, the scene depth, and the camera of this frame and the last (motion vectors are
// to be made from depth and the two cameras: the title writes none). This finds UE4's View
// uniform buffer by its contents (ViewRectMin at 0x760, ViewSizeAndInvSize at 0x770: an eye's
// rectangle in the two-eye target) and logs once a second, per eye, what the frames had:
// whether the buffer was there, the projection, the jitter fields, and whether the previous
// frame's matrices it carries (PrevViewProj 0x3F0, PrevTranslatedWorldToClip 0x4F0,
// ClipToPrevClip 0x6E0) agree with what the last frame's buffer said; and what FXAA reads and
// writes and which depth target the frame wrote. Ctrl+Shift+W (and once, 600 frames in) writes
// each eye's buffer to user\log\view-ub-<eye>-<n>.bin. SHADPS4_DLSS_PROBE=0: off.
namespace DlssProbe {
using Clock = std::chrono::steady_clock;
constexpr u64 FxaaPs = 0xe1028ad4c71cdd15ull;
constexpr u64 TonemapPs[] = {0x7b148ac6ac511901ull, 0x9dc4c239158febc1ull};
// (The View buffer as bound is 0xE00 bytes long: the layout's fields past that, such as
// InstancedView's, are not in it. Patch 68's trace: tone mapper PS8 and the shadow projection
// bind it with the eye's size at 0x770.)
constexpr u32 ViewBytes = 0xE00;
constexpr u32 ViewFloats = ViewBytes / 4;

struct Eye {
    std::array<float, ViewFloats> current{};
    std::array<float, ViewFloats> previous{};
    bool have_current{};
    bool have_previous{};
    VAddr address{};
    u32 buffers_this_frame{};
    // This second.
    u32 frames{};
    u32 without_view{};
    float inverse_worst{};
    u32 most_buffers{};
    u32 checked{};
    u32 matched{};
    float worst_world{};
    float worst_translated{};
    double clip_sum{};
    float clip_worst{};
    u32 total_frames{};
    u32 dumps{};
    u32 dump_seen{};
};
static Eye g_eyes[2]; // GPU thread only
static int g_tonemap_eye = -1;
static bool g_in_fxaa = false;
struct Read {
    VAddr address;
    u32 width;
    u32 height;
    u32 data_format;
    u32 number_format;
    u32 tiling;
};
static std::vector<Read> g_fxaa_reads;
static VAddr g_fxaa_target{};
static u32 g_fxaa_pitch{};
static u32 g_fxaa_height{};
static s32 g_fxaa_scissor[2][4]{};
static VAddr g_depth{};
static u32 g_depth_pitch{};
static u32 g_depth_height{};
static u32 g_depth_format{};
static VAddr g_frame_depth{};
static u32 g_frame_depth_pitch{};
static u32 g_frame_depth_height{};
static u32 g_frame_depth_format{};
static Clock::time_point g_period = Clock::now();

static bool Enabled() {
    static const bool on = [] {
        const char* value = std::getenv("SHADPS4_DLSS_PROBE");
        return value == nullptr || value[0] != '0';
    }();
    return on;
}

static float Float(const u8* bytes, u32 offset) {
    float value;
    std::memcpy(&value, bytes + offset, sizeof(value));
    return value;
}

/// Every buffer a shader is given: is it the View uniform buffer of an eye?
static void OnBuffer(VAddr address, u64 size) {
    if (size < ViewBytes || !Enabled()) {
        return;
    }
    const u8* bytes = std::bit_cast<const u8*>(address);
    const float width = Float(bytes, 0x770);
    const float height = Float(bytes, 0x774);
    if (!(width >= 256.0f && width <= 8192.0f && height >= 256.0f && height <= 8192.0f) ||
        std::abs(Float(bytes, 0x778) * width - 1.0f) > 1e-3f ||
        std::abs(Float(bytes, 0x77C) * height - 1.0f) > 1e-3f || Float(bytes, 0x764) != 0.0f) {
        return;
    }
    // An eye of the two-eye target: half its width (BufferSizeAndInvSize at 0x780) and all of
    // its height. (Other views, of smaller pictures inside the same target, are not.)
    if (std::abs(Float(bytes, 0x780) - 2.0f * width) > 1.0f ||
        std::abs(Float(bytes, 0x784) - height) > 1.0f) {
        return;
    }
    // The right eye starts at the left eye's width, or a pixel before it: UE4 scales each eye's
    // rectangle with its start rounded down and its end rounded up, so at most screen
    // percentages the two overlap by a column.
    const float left = Float(bytes, 0x760);
    const int eye = left == 0.0f ? 0 : (left > 0.0f && std::abs(left - width) <= 1.5f) ? 1 : -1;
    if (eye < 0) {
        static u32 rejected = 0;
        if (rejected++ < 8) {
            LOG_INFO(Render_Vulkan,
                     "DLSS probe: a View buffer of {}x{} at x {} (buffer {}x{}) is neither eye",
                     width, height, left, Float(bytes, 0x780), Float(bytes, 0x784));
        }
        return;
    }
    Eye& e = g_eyes[eye];
    // (The buffer is bound by most of the frame's draws. UE4 fills a uniform buffer before its
    // first use and does not change it: one copy a frame and address.)
    if (e.have_current && address == e.address) {
        return;
    }
    ++e.buffers_this_frame;
    e.address = address;
    std::memcpy(e.current.data(), bytes, ViewBytes);
    e.have_current = true;
}

static float Deviation(const float* a, const float* b) {
    float worst = 0.0f;
    float scale = 1e-6f;
    for (int i = 0; i < 16; ++i) {
        worst = std::max(worst, std::abs(a[i] - b[i]));
        scale = std::max(scale, std::abs(b[i]));
    }
    return worst / scale;
}

static void Dump(int eye, const Eye& e) {
    const auto path = Common::FS::GetUserPath(Common::FS::PathType::LogDir) /
                      fmt::format("view-ub-{}-{}.bin", eye == 0 ? "left" : "right", e.dumps);
    std::ofstream file{path, std::ios::binary};
    file.write(reinterpret_cast<const char*>(e.current.data()), ViewBytes);
    LOG_INFO(Render_Vulkan, "DLSS probe: the {} eye's View buffer written to {}",
             eye == 0 ? "left" : "right", path.string());
}

static void Report() {
    for (int eye = 0; eye < 2; ++eye) {
        Eye& e = g_eyes[eye];
        const float* v = e.previous.data();
        const float* p = v + 0x180 / 4; // ViewToClip
        const float* taa = v + 0x890 / 4;
        u32 stereo_raw;
        std::memcpy(&stereo_raw, v + 0xA20 / 4, sizeof(stereo_raw));
        LOG_INFO(Render_Vulkan,
                 "DLSS probe, {} eye: {} frames ({} without a View buffer, up to {} buffers a "
                 "frame), rect {}x{} at {}; ViewToClip [{:.4f} {:.4f} {:.4f} {:.4f} | {:.4f} "
                 "{:.4f} {:.4f} {:.4f} | {:.4f} {:.4f} {:.5f} {:.4f} | {:.4f} {:.4f} {:.5f} "
                 "{:.4f}]; TemporalAAParams {:.4f} {:.4f} {:.4f} {:.4f}; StereoPassIndex {:#x}; "
                 "last frame's matrices: {} of {} agree (worst {:.1e} world, {:.1e} "
                 "translated); ClipToPrevClip off identity: mean {:.1e}, worst {:.1e}; "
                 "ViewToClip x ClipToView off identity: worst {:.1e}",
                 eye == 0 ? "left" : "right", e.frames, e.without_view, e.most_buffers,
                 v[0x770 / 4], v[0x774 / 4], v[0x760 / 4], p[0], p[1], p[2], p[3], p[4], p[5],
                 p[6], p[7], p[8], p[9], p[10], p[11], p[12], p[13], p[14], p[15], taa[0],
                 taa[1], taa[2], taa[3], stereo_raw, e.matched, e.checked, e.worst_world,
                 e.worst_translated,
                 e.frames > e.without_view ? e.clip_sum / (e.frames - e.without_view) : 0.0,
                 e.clip_worst, e.inverse_worst);
        e.frames = e.without_view = e.most_buffers = e.checked = e.matched = 0;
        e.worst_world = e.worst_translated = e.clip_worst = e.inverse_worst = 0.0f;
        e.clip_sum = 0.0;
    }
    std::string reads;
    for (const Read& read : g_fxaa_reads) {
        reads += fmt::format(" {:#x} {}x{} format {}/{} tiling {};", read.address, read.width,
                             read.height, read.data_format, read.number_format, read.tiling);
    }
    LOG_INFO(Render_Vulkan,
             "DLSS probe: FXAA writes {:#x} ({}x{}, scissors {},{}-{},{} and {},{}-{},{}) and "
             "reads{}; the frame's widest depth target written: {:#x} ({}x{}, format {})",
             g_fxaa_target, g_fxaa_pitch, g_fxaa_height, g_fxaa_scissor[0][0],
             g_fxaa_scissor[0][1], g_fxaa_scissor[0][2], g_fxaa_scissor[0][3],
             g_fxaa_scissor[1][0], g_fxaa_scissor[1][1], g_fxaa_scissor[1][2],
             g_fxaa_scissor[1][3], reads.empty() ? std::string{" nothing"} : reads, g_depth,
             g_depth_pitch, g_depth_height, g_depth_format);
}

/// An eye's frame ends with its tone mapper (see EndTonemap).
static void EndEyeFrame(int eye) {
    Eye& e = g_eyes[eye];
    ++e.frames;
    ++e.total_frames;
    e.most_buffers = std::max(e.most_buffers, e.buffers_this_frame);
    e.buffers_this_frame = 0;
    if (!e.have_current) {
        ++e.without_view;
        return;
    }
    const float* now = e.current.data();
    if (e.have_previous) {
        const float* before = e.previous.data();
        const float world = Deviation(now + 0x3F0 / 4, before + 0x040 / 4);
        const float translated = Deviation(now + 0x4F0 / 4, before + 0x000 / 4);
        ++e.checked;
        if (world < 1e-4f || translated < 1e-4f) {
            ++e.matched;
        }
        e.worst_world = std::max(e.worst_world, world);
        e.worst_translated = std::max(e.worst_translated, translated);
    }
    static constexpr float Identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    // ViewToClip (0x180) times ClipToView (0x1C0): identity if the two are what they say.
    {
        const float* a = now + 0x180 / 4;
        const float* b = now + 0x1C0 / 4;
        float worst = 0.0f;
        for (int row = 0; row < 4; ++row) {
            for (int column = 0; column < 4; ++column) {
                float sum = 0.0f;
                for (int k = 0; k < 4; ++k) {
                    sum += a[row * 4 + k] * b[k * 4 + column];
                }
                worst = std::max(worst, std::abs(sum - Identity[row * 4 + column]));
            }
        }
        e.inverse_worst = std::max(e.inverse_worst, worst);
    }
    float off = 0.0f;
    for (int i = 0; i < 16; ++i) {
        off = std::max(off, std::abs(now[0x6E0 / 4 + i] - Identity[i]));
    }
    e.clip_sum += off;
    e.clip_worst = std::max(e.clip_worst, off);
    const u32 requests = Common::g_view_dump_requests.load(std::memory_order_relaxed);
    if (e.total_frames == 600 || (requests != e.dump_seen && e.dumps < 64)) {
        Dump(eye, e);
        ++e.dumps;
        e.dump_seen = requests;
    }
    e.previous = e.current;
    e.have_previous = true;
    e.have_current = false;
}

/// Every draw: FXAA, the tone mapper before it (which eye), and the depth targets written.
static bool g_tonemap_draw = false;

static bool g_fxaa_draw = false;

static void OnDraw(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline) {
    g_in_fxaa = false;
    g_tonemap_draw = false;
    g_fxaa_draw = false;
    if (!Enabled()) {
        return;
    }
    const auto stages = pipeline->GetStages();
    const Shader::Info* fs = stages[u32(Shader::SwStage::Fragment)];
    const u64 hash = fs != nullptr ? fs->pgm_hash : 0;
    if (regs.depth_buffer.DepthValid() && regs.depth_control.depth_write_enable &&
        regs.depth_buffer.Pitch() >= g_frame_depth_pitch) {
        g_frame_depth = regs.depth_buffer.DepthAddress();
        g_frame_depth_pitch = regs.depth_buffer.Pitch();
        g_frame_depth_height = regs.depth_buffer.Height();
        g_frame_depth_format = static_cast<u32>(regs.depth_buffer.z_info.format);
    }
    if (hash == TonemapPs[0] || hash == TonemapPs[1]) {
        const float left = regs.viewports[0].xoffset - std::abs(regs.viewports[0].xscale);
        const u32 pitch = regs.color_buffers[0].Address() != 0 ? regs.color_buffers[0].Pitch() : 0;
        g_tonemap_eye = left > pitch * 0.25f ? 1 : 0;
        g_tonemap_draw = true;
        return;
    }
    if (hash != FxaaPs) {
        return;
    }
    g_in_fxaa = true;
    g_fxaa_draw = true;
    const int eye = g_tonemap_eye == 1 ? 1 : 0;
    const auto& target = regs.color_buffers[0];
    g_fxaa_target = target.Address();
    g_fxaa_pitch = target.Address() != 0 ? target.Pitch() : 0;
    g_fxaa_height = target.Address() != 0 ? target.Height() : 0;
    const auto& scissor = regs.generic_scissor;
    g_fxaa_scissor[eye][0] = s16(scissor.top_left_x);
    g_fxaa_scissor[eye][1] = s16(scissor.top_left_y);
    g_fxaa_scissor[eye][2] = scissor.bottom_right_x;
    g_fxaa_scissor[eye][3] = scissor.bottom_right_y;
    g_fxaa_reads.clear();
}

/// After the draw's resources are bound (and with them the textures FXAA reads).
static void OnResourcesBound() {
    g_in_fxaa = false;
}

/// The eye whose FXAA draw this is (the one after that eye's tone mapper), or -1.
static int FxaaEye() {
    return g_fxaa_draw && g_tonemap_eye >= 0 ? g_tonemap_eye : -1;
}

/// The eye whose tone mapper this draw is, or -1. (Its View buffer has been bound by now.)
static int TonemapEye() {
    return g_tonemap_draw ? g_tonemap_eye : -1;
}

/// Whether an eye's camera history is unusable: none yet, or the previous-frame matrices of
/// this frame do not match the last frame's (a cut, a jump).
static bool HistoryBroken(int eye) {
    const Eye& e = g_eyes[eye];
    if (!e.have_current || !e.have_previous) {
        return true;
    }
    const float* now = e.current.data();
    const float* before = e.previous.data();
    return Deviation(now + 0x3F0 / 4, before + 0x040 / 4) > 1e-3f &&
           Deviation(now + 0x4F0 / 4, before + 0x000 / 4) > 1e-3f;
}

/// An eye's frame ends with its tone mapper (after DLAA, if on).
static void EndTonemap(int eye) {
    g_tonemap_draw = false;
    EndEyeFrame(eye);
    if (eye == 1) {
        g_depth = g_frame_depth;
        g_depth_pitch = g_frame_depth_pitch;
        g_depth_height = g_frame_depth_height;
        g_depth_format = g_frame_depth_format;
        g_frame_depth_pitch = 0;
        const auto now = Clock::now();
        if (now - g_period >= std::chrono::seconds{1}) {
            g_period = now;
            Report();
        }
    }
}

/// A texture the FXAA draw reads.
static void OnTexture(const AmdGpu::Image& tsharp) {
    if (!g_in_fxaa || g_fxaa_reads.size() >= 4) {
        return;
    }
    g_fxaa_reads.push_back({tsharp.Address(), static_cast<u32>(tsharp.width) + 1,
                            static_cast<u32>(tsharp.height) + 1,
                            static_cast<u32>(tsharp.data_format),
                            static_cast<u32>(tsharp.num_format),
                            static_cast<u32>(tsharp.tiling_index)});
}

// Binding trace (patch 68). For the draws that are known to read the View buffer in an eye's
// viewport, every buffer the shaders are given is listed once a second for each shader and eye,
// with where in it the eye's viewport size (width, height as two floats) is found: that is
// ViewSizeAndInvSize, 0x770 into the View buffer, and tells where the buffer is and from which
// offset. The FXAA draw and the tone mapper are listed as well. Off unless SHADPS4_DLSS_TRACE=1
// (its answer is in: see ViewBytes).
constexpr u64 TracedPs[] = {
    0xf2b416ea8eae812bull, // FShadowProjectionForwardPS3false
    0x7186f8a64cf56b00ull, // FDownsampleSceneDepthPS2
    0x7d7de9496e9b3bdaull, // FHZBTestPS
    0x7b148ac6ac511901ull, // tone mapper PS14
    0x9dc4c239158febc1ull, // tone mapper PS8
    0xe1028ad4c71cdd15ull, // FXAA
};
static bool g_trace_draw = false;
static float g_trace_width = 0.0f;
static float g_trace_height = 0.0f;
static std::unordered_map<u64, Clock::time_point> g_trace_seen;
static u32 g_trace_lines = 0;

static bool TraceEnabled() {
    static const bool on = [] {
        const char* value = std::getenv("SHADPS4_DLSS_TRACE");
        return value != nullptr && value[0] == '1';
    }();
    return on;
}

/// Where in `bytes` the pair (width, height) is, as offsets (at most eight).
static std::string FindSize(const u8* bytes, u64 size) {
    std::string found;
    u32 count = 0;
    const u64 end = std::min<u64>(size, 0x10000);
    for (u64 offset = 0; offset + 8 <= end && count < 8; offset += 4) {
        if (Float(bytes, static_cast<u32>(offset)) == g_trace_width &&
            Float(bytes, static_cast<u32>(offset) + 4) == g_trace_height) {
            found += fmt::format(" {:#x}", offset);
            ++count;
        }
    }
    return found.empty() ? std::string{" none"} : found;
}

/// Whether `size` bytes at `address` are mapped and readable by the CPU. (Unmapped ones are
/// logged as such by the memory manager.)
static bool Readable(Core::MemoryManager* memory, VAddr address, u64 size) {
    void* start = nullptr;
    void* end = nullptr;
    u32 protection = 0;
    if (memory->QueryProtection(address, &start, &end, &protection) != 0) {
        return false;
    }
    constexpr u32 CpuRead = 1;
    return (protection & CpuRead) != 0 && std::bit_cast<VAddr>(end) >= address + size;
}

static void TraceStage(const Shader::Info* stage, Core::MemoryManager* memory) {
    if (stage == nullptr) {
        return;
    }
    // The user data (registers the shader starts with): any pair that points to mapped memory
    // holding the viewport size is listed with where.
    std::string pointers;
    for (size_t i = 0; i + 1 < stage->user_data.size(); ++i) {
        const VAddr pointer = static_cast<VAddr>(stage->user_data[i]) |
                              static_cast<VAddr>(stage->user_data[i + 1]) << 32;
        if (pointer < 0x100000000ull || pointer >= 0x10000000000ull || (pointer & 3) != 0 ||
            !memory->IsValidGpuMapping(pointer, 0x1000) || !Readable(memory, pointer, 0x1000)) {
            continue;
        }
        const std::string found = FindSize(std::bit_cast<const u8*>(pointer), 0x1000);
        if (found != " none") {
            pointers += fmt::format(" [s{}:s{} = {:#x}: at{}]", i, i + 1, pointer, found);
        }
    }
    ++g_trace_lines;
    LOG_INFO(Render_Vulkan,
             "DLSS trace:   stage {:#x}: {} buffers, {} images, reads memory through pointers: "
             "{}, user data {} dwords, flattened {} dwords; pointers to the viewport size:{}",
             stage->pgm_hash, stage->buffers.size(), stage->images.size(), stage->uses_dma,
             stage->user_data.size(), stage->flattened_ud_buf.size(),
             pointers.empty() ? std::string{" none"} : pointers);
}

/// Before the draw's resources are bound: is it one to trace?
static void TraceDraw(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline,
                      Core::MemoryManager* memory) {
    g_trace_draw = false;
    if (!TraceEnabled() || g_trace_lines >= 20000) {
        return;
    }
    const auto stages = pipeline->GetStages();
    const Shader::Info* vs = stages[u32(Shader::SwStage::Vertex)];
    const Shader::Info* fs = stages[u32(Shader::SwStage::Fragment)];
    const u64 hash = fs != nullptr ? fs->pgm_hash : 0;
    if (std::find(std::begin(TracedPs), std::end(TracedPs), hash) == std::end(TracedPs)) {
        return;
    }
    const float half = std::abs(regs.viewports[0].xscale);
    const float left = regs.viewports[0].xoffset - half;
    const int eye = left > 1.0f ? 1 : 0;
    const u64 key = hash ^ (static_cast<u64>(eye) << 63);
    const auto now = Clock::now();
    auto [it, inserted] = g_trace_seen.try_emplace(key, now);
    if (!inserted) {
        if (now - it->second < std::chrono::seconds{1}) {
            return;
        }
        it->second = now;
    }
    g_trace_draw = true;
    g_trace_width = std::round(half * 2.0f);
    g_trace_height = std::round(std::abs(regs.viewports[0].yscale) * 2.0f);
    // (FXAA's viewport spans both eyes: the eye's size is looked for.)
    if (hash == FxaaPs) {
        g_trace_width = std::round(g_trace_width / 2.0f);
    }
    ++g_trace_lines;
    LOG_INFO(Render_Vulkan,
             "DLSS trace: draw vs {:#x} fs {:#x}, viewport {:.0f},{:.0f} {:.0f}x{:.0f} (eye {}), "
             "target {:#x}, depth {:#x}",
             vs != nullptr ? vs->pgm_hash : 0, hash, left,
             regs.viewports[0].yoffset - std::abs(regs.viewports[0].yscale), half * 2.0f,
             std::abs(regs.viewports[0].yscale) * 2.0f, eye == 0 ? "left" : "right",
             regs.color_buffers[0].Address(),
             regs.depth_buffer.DepthValid() ? regs.depth_buffer.DepthAddress() : 0);
    TraceStage(vs, memory);
    TraceStage(fs, memory);
}

/// A buffer of a traced draw. `address` 0: one the emulator makes (`kind` says which).
static void TraceBuffer(const Shader::Info& stage, u32 index, const char* kind, VAddr address,
                        u64 size, bool written, const u8* bytes) {
    if (!g_trace_draw) {
        return;
    }
    ++g_trace_lines;
    LOG_INFO(Render_Vulkan,
             "DLSS trace:   stage {:#x} buffer {} ({}): {:#x}, {:#x} bytes{}; viewport size "
             "at{}",
             stage.pgm_hash, index, kind, address, size, written ? ", written" : "",
             bytes != nullptr ? FindSize(bytes, size) : std::string{" (not read)"});
}

static void TraceEnd() {
    g_trace_draw = false;
}
} // namespace DlssProbe

// A stencil clear that covers part of the target only (Farpoint: an effect missing from one
// eye). The title draws both eyes into one wide target and clears the stencil buffer for one
// eye at a time: a clearing draw (DB_RENDER_CONTROL.STENCIL_CLEAR_ENABLE) limited to that eye's
// viewport and scissor. Hardware clears where that draw's pixels land. Clearing the whole
// attachment instead, as a render pass load operation does, also wipes what the other eye has
// in the stencil buffer at that moment. Such a clear is made as a clear of the rectangle,
// inside the render pass. SHADPS4_PARTIAL_STENCIL_CLEAR=0 goes back to clearing everything.
struct PartialStencilClear {
    bool pending{};
    vk::Rect2D rect{};
    u32 value{};
};
static PartialStencilClear g_partial_stencil_clear; // GPU thread only
static u64 g_stencil_clears_whole = 0;
static u64 g_stencil_clears_partial = 0;
static vk::Rect2D g_last_partial_clear{};

static bool PartialStencilClearsEnabled() {
    int mode = Common::g_partial_stencil_clears.load(std::memory_order_relaxed);
    if (mode < 0) {
        const char* value = std::getenv("SHADPS4_PARTIAL_STENCIL_CLEAR");
        mode = value == nullptr || value[0] != '0' ? 1 : 0;
        Common::g_partial_stencil_clears.store(mode, std::memory_order_relaxed);
        LOG_INFO(Render_Vulkan, "Stencil clears limited to the clearing draw's rectangle: {}",
                 mode != 0);
    }
    return mode != 0;
}

/// Where a draw's pixels can land: its scissors and its first viewport, within the target.
static vk::Rect2D DrawRect(const AmdGpu::Regs& regs, u32 width, u32 height) {
    const bool offset = !regs.window_scissor.window_offset_disable;
    const s32 dx = offset ? regs.window_offset.window_x_offset : 0;
    const s32 dy = offset ? regs.window_offset.window_y_offset : 0;
    s32 x0 = std::max({s32(regs.screen_scissor.top_left_x),
                       s32(s16(regs.window_scissor.top_left_x)) + dx,
                       s32(s16(regs.generic_scissor.top_left_x)) + dx, 0});
    s32 y0 = std::max({s32(regs.screen_scissor.top_left_y),
                       s32(s16(regs.window_scissor.top_left_y)) + dy,
                       s32(s16(regs.generic_scissor.top_left_y)) + dy, 0});
    s32 x1 = std::min({s32(regs.screen_scissor.bottom_right_x),
                       s32(regs.window_scissor.bottom_right_x) + dx,
                       s32(regs.generic_scissor.bottom_right_x) + dx, s32(width)});
    s32 y1 = std::min({s32(regs.screen_scissor.bottom_right_y),
                       s32(regs.window_scissor.bottom_right_y) + dy,
                       s32(regs.generic_scissor.bottom_right_y) + dy, s32(height)});
    if (regs.mode_control.vport_scissor_enable) {
        x0 = std::max(x0, s32(s16(regs.viewport_scissors[0].top_left_x)));
        y0 = std::max(y0, s32(s16(regs.viewport_scissors[0].top_left_y)));
        x1 = std::min(x1, s32(regs.viewport_scissors[0].bottom_right_x));
        y1 = std::min(y1, s32(regs.viewport_scissors[0].bottom_right_y));
    }
    const auto& vp = regs.viewports[0];
    const auto& control = regs.viewport_control;
    if (!regs.IsClipDisabled() && control.xscale_enable && control.xoffset_enable &&
        control.yscale_enable && control.yoffset_enable && vp.xscale != 0.0f) {
        const float half_x = std::abs(vp.xscale);
        const float half_y = std::abs(vp.yscale);
        x0 = std::max(x0, static_cast<s32>(std::floor(vp.xoffset - half_x)));
        y0 = std::max(y0, static_cast<s32>(std::floor(vp.yoffset - half_y)));
        x1 = std::min(x1, static_cast<s32>(std::ceil(vp.xoffset + half_x)));
        y1 = std::min(y1, static_cast<s32>(std::ceil(vp.yoffset + half_y)));
    }
    x1 = std::max(x1, x0);
    y1 = std::max(y1, y0);
    return {{x0, y0}, {static_cast<u32>(x1 - x0), static_cast<u32>(y1 - y0)}};
}

static void ApplyPartialStencilClear(vk::CommandBuffer cmdbuf) {
    if (!g_partial_stencil_clear.pending) {
        return;
    }
    g_partial_stencil_clear.pending = false;
    const auto& rect = g_partial_stencil_clear.rect;
    if (rect.extent.width == 0 || rect.extent.height == 0) {
        return;
    }
    const vk::ClearAttachment attachment = {
        .aspectMask = vk::ImageAspectFlagBits::eStencil,
        .clearValue = vk::ClearValue{.depthStencil = vk::ClearDepthStencilValue{
                                         .depth = 0.0f, .stencil = g_partial_stencil_clear.value}},
    };
    const vk::ClearRect clear_rect = {.rect = rect, .baseArrayLayer = 0, .layerCount = 1};
    cmdbuf.clearAttachments(attachment, clear_rect);
}

// Diagnostic: a list of every draw the title makes for about three frames, written to a file
// in the log folder when asked for (Farpoint: Ctrl+Shift+C). One line a draw: the shaders, the
// targets, where it lands, and the depth, stencil, blend and cull state it is drawn with, so
// that two moments can be compared.
static void FrameCapture(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline, u32 vertices,
                         bool indexed) {
    using Clock = std::chrono::steady_clock;
    static bool active = false; // GPU thread only
    static u32 done = 0;
    static Clock::time_point start{};
    static std::vector<std::string> lines;
    if (!active) {
        if (Common::g_frame_capture_requests.load(std::memory_order_relaxed) == done) {
            return;
        }
        active = true;
        start = Clock::now();
        lines.clear();
        lines.reserve(20000);
    }
    const auto now = Clock::now();
    const auto stages = pipeline->GetStages();
    const Shader::Info* vs = stages[u32(Shader::SwStage::Vertex)];
    const Shader::Info* fs = stages[u32(Shader::SwStage::Fragment)];
    const auto& target = regs.color_buffers[0];
    const auto& depth = regs.depth_control;
    const auto& ops = regs.stencil_control;
    const auto& ref = regs.stencil_ref_front;
    const vk::Rect2D rect =
        DrawRect(regs, target.Address() != 0 ? target.Pitch() : 16384,
                 target.Address() != 0 ? target.Height() : 16384);
    lines.push_back(fmt::format(
        "{:7} vs {:016x} fs {:016x} n {:6} {} | rt {:#x} {}x{} mask {:#x} | z {:#x} s {:#x} | "
        "at {},{} {}x{} | depth {} write {} func {} bounds {} bias {} clear {} | stencil {} func {} "
        "ref {:#x} opval {:#x} mask {:#x} wmask {:#x} fail {} zpass {} zfail {} back {} clear {} | "
        "blend {} src {} dst {} | cull f{} b{} | mode {}",
        std::chrono::duration_cast<std::chrono::microseconds>(now - start).count(),
        vs ? vs->pgm_hash : 0, fs ? fs->pgm_hash : 0, vertices, indexed ? "idx" : "seq",
        target.Address(), target.Address() != 0 ? target.Pitch() : 0,
        target.Address() != 0 ? target.Height() : 0, regs.color_target_mask.raw,
        regs.depth_buffer.DepthAddress(), regs.depth_buffer.StencilAddress(), rect.offset.x,
        rect.offset.y, rect.extent.width, rect.extent.height, u32(depth.depth_enable),
        u32(depth.depth_write_enable), u32(depth.depth_func), u32(depth.depth_bounds_enable),
        u32(regs.polygon_control.NeedsBias()), u32(regs.depth_render_control.depth_clear_enable),
        u32(depth.stencil_enable), u32(depth.stencil_ref_func), u32(ref.stencil_test_val),
        u32(ref.stencil_op_val), u32(ref.stencil_mask), u32(ref.stencil_write_mask),
        u32(ops.stencil_fail_front), u32(ops.stencil_zpass_front), u32(ops.stencil_zfail_front),
        u32(depth.backface_enable), u32(regs.depth_render_control.stencil_clear_enable),
        u32(regs.blend_control[0].enable), u32(regs.blend_control[0].color_src_factor),
        u32(regs.blend_control[0].color_dst_factor), u32(regs.polygon_control.cull_front),
        u32(regs.polygon_control.cull_back), u32(regs.color_control.mode)));
    if (now - start < std::chrono::milliseconds{45} && lines.size() < 60000) {
        return;
    }
    active = false;
    ++done;
    const auto path = Common::FS::GetUserPath(Common::FS::PathType::LogDir) /
                      fmt::format("farpoint-capture-{}.txt", done);
    std::ofstream file{path, std::ios::trunc};
    file << "# " << lines.size() << " draws in 45 ms. Compare functions: 0 never 1 less 2 equal "
            "3 less-equal 4 greater 5 not-equal 6 greater-equal 7 always. Times in microseconds.\n";
    for (const std::string& line : lines) {
        file << line << '\n';
    }
    LOG_INFO(Render_Vulkan, "Frame capture {} written: {} draws", done, lines.size());
    lines.clear();
}

// Diagnostic (Farpoint: an effect seen in one eye only). The title draws both eyes into one
// wide target, each eye through its own viewport. Draws with a pixel shader to wide colour
// targets are counted per shader pair and eye, with the scissor each eye's draws were given.
// Every ten seconds the pairs whose two eyes differ are listed (draw or vertex counts, or draws
// whose scissor leaves nothing), then the blended pairs (lights, particles) with their last
// viewport and scissor per eye. SHADPS4_EYE_CENSUS=0 turns it off.
static void EyeCensus(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline, u32 vertices) {
    static const bool enabled = [] {
        const char* value = std::getenv("SHADPS4_EYE_CENSUS");
        return value == nullptr || value[0] != '0';
    }();
    if (!enabled) {
        return;
    }
    struct Eye {
        u32 draws{};
        u64 vertices{};
        u32 empty{};      ///< draws whose scissor has no area
        s32 view[2]{};    ///< viewport left edge and width
        s32 scissor[4]{}; ///< generic scissor, as the title set it
        s32 window[4]{};  ///< window scissor
        s32 offset[2]{};  ///< window offset
    };
    struct Entry {
        u64 vertex{};
        u64 fragment{};
        u64 target{};
        u32 pitch{};
        u32 height{};
        Eye eye[2];
        u32 wide{};
        bool blend{};
        u32 blend_factors{};
        bool depth_test{};
        bool depth_write{};
        bool depth_bounds{};
        bool stencil{};
        bool offset_enabled{};
        bool viewport_scissor{};
    };
    static std::unordered_map<u64, Entry> entries; // GPU thread only
    static auto period_start = std::chrono::steady_clock::now();
    static u32 periods = 0;

    const auto& target = regs.color_buffers[0];
    const u32 pitch = target.Address() != 0 ? target.Pitch() : 0;
    const auto stages = pipeline->GetStages();
    const Shader::Info* vs = stages[u32(Shader::SwStage::Vertex)];
    const Shader::Info* fs = stages[u32(Shader::SwStage::Fragment)];
    if (pitch >= 1800 && fs != nullptr) {
        const u64 vertex = vs ? vs->pgm_hash : 0;
        const u64 fragment = fs->pgm_hash;
        const u64 key = vertex * 0x9E3779B97F4A7C15ull ^ (fragment + 0x7F4A7C15ull) ^
                        (target.Address() << 1) ^ (regs.blend_control[0].enable ? 1 : 0);
        Entry& entry = entries[key];
        if (entry.eye[0].draws + entry.eye[1].draws + entry.wide == 0) {
            entry.vertex = vertex;
            entry.fragment = fragment;
            entry.target = target.Address();
            entry.pitch = pitch;
            entry.height = target.Height();
            entry.blend = regs.blend_control[0].enable;
            entry.blend_factors = u32(regs.blend_control[0].color_src_factor) << 8 |
                                  u32(regs.blend_control[0].color_dst_factor);
            entry.depth_test = regs.depth_control.depth_enable;
            entry.depth_write = regs.depth_control.depth_write_enable;
            entry.depth_bounds = regs.depth_control.depth_bounds_enable;
            entry.stencil = regs.depth_control.stencil_enable;
            entry.offset_enabled = !regs.window_scissor.window_offset_disable;
            entry.viewport_scissor = regs.mode_control.vport_scissor_enable;
        }
        // The viewport: centre and half width, in pixels of the target.
        const float centre = regs.viewports[0].xoffset;
        const float half = std::abs(regs.viewports[0].xscale);
        if (half > pitch * 0.3f) {
            ++entry.wide;
        } else {
            Eye& eye = entry.eye[centre < pitch * 0.5f ? 0 : 1];
            ++eye.draws;
            eye.vertices += vertices;
            eye.view[0] = static_cast<s32>(centre - half);
            eye.view[1] = static_cast<s32>(half * 2.0f);
            const auto& generic = regs.generic_scissor;
            const auto& window = regs.window_scissor;
            eye.scissor[0] = s16(generic.top_left_x);
            eye.scissor[1] = s16(generic.top_left_y);
            eye.scissor[2] = generic.bottom_right_x;
            eye.scissor[3] = generic.bottom_right_y;
            eye.window[0] = s16(window.top_left_x);
            eye.window[1] = s16(window.top_left_y);
            eye.window[2] = window.bottom_right_x;
            eye.window[3] = window.bottom_right_y;
            eye.offset[0] = regs.window_offset.window_x_offset;
            eye.offset[1] = regs.window_offset.window_y_offset;
            // The rectangle as the rasteriser combines it.
            const s32 dx = entry.offset_enabled ? eye.offset[0] : 0;
            const s32 dy = entry.offset_enabled ? eye.offset[1] : 0;
            const s32 x0 = std::max({s32(regs.screen_scissor.top_left_x), eye.window[0] + dx,
                                     eye.scissor[0] + dx, 0});
            const s32 y0 = std::max({s32(regs.screen_scissor.top_left_y), eye.window[1] + dy,
                                     eye.scissor[1] + dy, 0});
            const s32 x1 = std::min({s32(regs.screen_scissor.bottom_right_x), eye.window[2] + dx,
                                     eye.scissor[2] + dx});
            const s32 y1 = std::min({s32(regs.screen_scissor.bottom_right_y), eye.window[3] + dy,
                                     eye.scissor[3] + dy});
            if (x1 <= x0 || y1 <= y0) {
                ++eye.empty;
            }
        }
    }

    const auto now = std::chrono::steady_clock::now();
    if (now - period_start < std::chrono::seconds(10)) {
        return;
    }
    period_start = now;
    std::vector<const Entry*> uneven, blended;
    u32 even = 0;
    for (const auto& [key, entry] : entries) {
        const Eye& l = entry.eye[0];
        const Eye& r = entry.eye[1];
        if (l.draws + r.draws == 0) {
            continue;
        }
        if (l.draws != r.draws || l.vertices != r.vertices || l.empty != r.empty) {
            uneven.push_back(&entry);
        } else {
            ++even;
            if (entry.blend) {
                blended.push_back(&entry);
            }
        }
    }
    const auto by_draws = [](const Entry* a, const Entry* b) {
        return a->eye[0].draws + a->eye[1].draws > b->eye[0].draws + b->eye[1].draws;
    };
    std::sort(uneven.begin(), uneven.end(), by_draws);
    std::sort(blended.begin(), blended.end(), by_draws);
    LOG_INFO(Render_Vulkan,
             "Eye census {}: {} shader pairs the same in both eyes ({} of them blended), {} "
             "that differ",
             ++periods, even, blended.size(), uneven.size());
    LOG_INFO(Render_Vulkan,
             "Stencil clears in the last 10 s: {} of the whole target, {} of part of it (last "
             "part: {},{} {}x{})",
             g_stencil_clears_whole, g_stencil_clears_partial, g_last_partial_clear.offset.x,
             g_last_partial_clear.offset.y, g_last_partial_clear.extent.width,
             g_last_partial_clear.extent.height);
    g_stencil_clears_whole = 0;
    g_stencil_clears_partial = 0;
    const auto print = [](const char* kind, const Entry& e) {
        const Eye& l = e.eye[0];
        const Eye& r = e.eye[1];
        LOG_INFO(Render_Vulkan,
                 "Eye census {}: vs {:#018x} fs {:#018x} target {:#x} ({}x{}); left {} draws {} "
                 "vertices {} empty, right {} draws {} vertices {} empty, across both {}; blend "
                 "{} ({:#x}), depth test {} write {} bounds {}, stencil {}, offset on {}, "
                 "viewport scissor {}; left view {}+{} scissor {},{}-{},{} window {},{}-{},{} "
                 "offset {},{}; right view {}+{} scissor {},{}-{},{} window {},{}-{},{} offset "
                 "{},{}",
                 kind, e.vertex, e.fragment, e.target, e.pitch, e.height, l.draws, l.vertices,
                 l.empty, r.draws, r.vertices, r.empty, e.wide, e.blend, e.blend_factors,
                 e.depth_test, e.depth_write, e.depth_bounds, e.stencil, e.offset_enabled,
                 e.viewport_scissor, l.view[0], l.view[1], l.scissor[0], l.scissor[1],
                 l.scissor[2], l.scissor[3], l.window[0], l.window[1], l.window[2], l.window[3],
                 l.offset[0], l.offset[1], r.view[0], r.view[1], r.scissor[0], r.scissor[1],
                 r.scissor[2], r.scissor[3], r.window[0], r.window[1], r.window[2], r.window[3],
                 r.offset[0], r.offset[1]);
    };
    for (size_t i = 0; i < uneven.size() && i < 30; ++i) {
        print("differs", *uneven[i]);
    }
    for (size_t i = 0; i < blended.size() && i < 30; ++i) {
        print("blended", *blended[i]);
    }
    entries.clear();
}

static std::pair<u32, u32> GetDrawOffsets(const AmdGpu::Regs& regs, const Shader::Info& info,
                                          const Shader::Gcn::FetchShaderData& fetch_shader) {
    u32 vertex_offset = regs.index_offset;
    u32 instance_offset = 0;
    if (!fetch_shader.Empty()) {
        if (vertex_offset == 0 && fetch_shader.vertex_offset_sgpr != -1) {
            vertex_offset = info.user_data[fetch_shader.vertex_offset_sgpr];
        }
        if (fetch_shader.instance_offset_sgpr != -1) {
            instance_offset = info.user_data[fetch_shader.instance_offset_sgpr];
        }
    }
    return {vertex_offset, instance_offset};
}

void Rasterizer::EliminateFastClear() {
    auto& col_buf = liverpool->regs.color_buffers[0];
    if (!col_buf || !col_buf.info.fast_clear) {
        return;
    }
    VideoCore::TextureCache::ImageDesc desc(col_buf, liverpool->last_cb_extent[0]);
    const auto image_id = texture_cache.FindImage(desc);
    const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
    if (!texture_cache.IsMetaCleared(col_buf.CmaskAddress(), col_buf.view.slice_start)) {
        return;
    }
    for (u32 slice = col_buf.view.slice_start; slice <= col_buf.view.slice_max; ++slice) {
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);
    }
    auto& image = texture_cache.GetImage(image_id);
    const auto clear_value = LiverpoolToVK::ColorBufferClearValue(col_buf);

    ScopeMarkerBegin(fmt::format("EliminateFastClear:MRT={:#x}:M={:#x}", col_buf.Address(),
                                 col_buf.CmaskAddress()));
    runtime.ClearImage(&image, desc.view_info.range, clear_value);
    ScopeMarkerEnd();
}

void Rasterizer::Draw(bool is_indexed, u32 index_offset) {
    RENDERER_TRACE;
    Common::FarpointProbe::AddGpuCommand(0);

    scheduler.PopPendingOperations();

    if (!FilterDraw()) {
        return;
    }

    const auto& regs = liverpool->regs;
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline();
    if (!pipeline) {
        return;
    }
    static const bool async_skip = [] {
        const char* v = std::getenv("SHADPS4_ASYNC_PIPELINES_SKIP");
        return !v || std::strcmp(v, "0") != 0;
    }();
    // Skip non-fullscreen draws while their graphics pipeline is still compiling in the
    // background to prevent VR frame-time spikes; fullscreen passes (<= 6 indices, e.g.
    // tone map, FXAA, bloom, UI) still wait so the screen never flashes.
    if (async_skip && regs.num_indices > 6 && !pipeline->TryHandle()) {
        return;
    }
    EyeCensus(regs, pipeline, regs.num_indices * regs.num_instances.NumInstances());
    DlssProbe::OnDraw(regs, pipeline);
    farpoint_scene_id = {};
    farpoint_ldr_id = {};
    farpoint_ldr_view = nullptr;
    DlssProbe::TraceDraw(regs, pipeline, memory);
    FrameCapture(regs, pipeline, regs.num_indices * regs.num_instances.NumInstances(),
                 is_indexed);
    if (const u32 skip = Common::g_skip_draws.load(std::memory_order_relaxed);
        skip != 0 && regs.blend_control[0].enable) {
        const u32 mask = regs.color_target_mask.raw;
        if (((skip & 1) && mask == 0xfff) || ((skip & 2) && mask == 0x7)) {
            return;
        }
    }

    PrepareRenderState(pipeline);
    if (db_desc.image_id && regs.depth_control.depth_enable &&
        regs.depth_control.depth_write_enable && regs.depth_buffer.DepthValid()) {
        const u64 area = u64(regs.depth_buffer.Pitch()) * regs.depth_buffer.Height();
        if (area >= farpoint_depth_area) {
            farpoint_depth_desc = db_desc.desc;
            farpoint_depth_area = area;
            farpoint_depth_valid = true;
        }
    }
    if (!BindResources(pipeline)) {
        return;
    }
    DlssProbe::OnResourcesBound();
    DlssProbe::TraceEnd();
    if (const int eye = DlssProbe::TonemapEye(); eye >= 0) {
        ApplyFarpointDlss(eye);
        DlssProbe::EndTonemap(eye);
        if (eye == 1) {
            // The next frame's scene depth is looked for anew.
            farpoint_depth_valid = false;
            farpoint_depth_area = 0;
        }
    }
    if (const int eye = DlssProbe::FxaaEye(); eye >= 0) {
        ApplyFarpointUpscale(eye, regs.color_buffers[0].Address());
    }
    const auto state = BeginRendering(pipeline);

    BindVertexBuffers(pipeline);
    if (is_indexed) {
        BindIndexBuffer(index_offset);
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    pipeline->BindResources(set_writes, push_data);
    UpdateDynamicState(pipeline, is_indexed);
    scheduler.BeginRendering(state);
    ApplyPartialStencilClear(scheduler.CommandBuffer());

    const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto& fetch_shader = pipeline->GetFetchShader();
    const auto [vertex_offset, instance_offset] = GetDrawOffsets(regs, vs_info, fetch_shader);

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline->Handle());

    if (is_indexed) {
        cmdbuf.drawIndexed(regs.num_indices, regs.num_instances.NumInstances(), 0,
                           s32(vertex_offset), instance_offset);
    } else {
        cmdbuf.draw(regs.num_indices, regs.num_instances.NumInstances(), vertex_offset,
                    instance_offset);
    }
    DebugState.IncDrawCall();

    ResetBindings(false);
}

void Rasterizer::ApplyFarpointDlss(int eye) {
    if (FarpointDlss::Mode() == 0) {
        farpoint_dlss->Off();
        return;
    }
    const DlssProbe::Eye& view = DlssProbe::g_eyes[eye];
    const auto& regs = liverpool->regs;
    // Every 10 s: how many eye frames were done, how many left as they were and why last.
    static u32 misses = 0;
    static u32 done = 0;
    static u32 left_alone = 0;
    static const char* last_reason = "";
    static auto period = std::chrono::steady_clock::now();
    const auto summary = [&] {
        const auto now = std::chrono::steady_clock::now();
        if (now - period >= std::chrono::seconds{10}) {
            period = now;
            LOG_INFO(Render_Vulkan,
                     "Farpoint DLAA, mode {}: in the last 10 s {} eye frames done, {} left as "
                     "they were{}{}",
                     FarpointDlss::Mode(), done, left_alone, left_alone != 0 ? " (last: " : "",
                     left_alone != 0 ? fmt::format("{})", last_reason) : std::string{});
            done = 0;
            left_alone = 0;
        }
    };
    const auto miss = [&](const char* why) {
        ++left_alone;
        last_reason = why;
        if (misses++ < 16) {
            LOG_WARNING(Render_Vulkan, "Farpoint DLAA: {} eye left as it is: {}",
                        eye == 0 ? "left" : "right", why);
        }
        summary();
    };
    if (!view.have_current) {
        return miss("no View buffer this frame");
    }
    if (!farpoint_scene_id) {
        return miss("the tone mapper reads no HDR scene colour");
    }
    const float* v = view.current.data();
    const u32 eye_width = static_cast<u32>(v[0x770 / 4]);
    const u32 eye_height = static_cast<u32>(v[0x774 / 4]);
    const u32 eye_origin = static_cast<u32>(v[0x760 / 4]); // ViewRectMin.x
    if (!farpoint_depth_valid) {
        return miss("no depth target was written this frame");
    }
    if (farpoint_depth_desc.info.size.width < eye_width * 2 - 1 ||
        farpoint_depth_desc.info.size.height < eye_height) {
        return miss("the largest depth target written this frame is not the two-eye scene "
                    "depth");
    }
    VideoCore::TextureCache::ImageDesc desc = farpoint_depth_desc;
    const auto depth_id = texture_cache.FindImage(desc);
    if (!depth_id) {
        return miss("the scene depth is not in the texture cache");
    }
    auto& depth = texture_cache.GetImage(depth_id);
    if (!depth.info.props.is_depth || depth.info.size.width < eye_width * 2 - 1 ||
        depth.info.size.height < eye_height) {
        return miss("the scene depth found is not a two-eye depth image");
    }
    VideoCore::ImageViewInfo view_info{};
    view_info.format = vk::Format::eR32Sfloat; // the depth aspect (see ImageView)
    const vk::ImageView depth_view = *depth.FindView(view_info).image_view;
    // (Looked up last: FindImage may have changed what an image id refers to.)
    auto& scene = texture_cache.GetImage(farpoint_scene_id);

    FarpointDlss::Pass::Camera camera{};
    std::copy(v + 0x6E0 / 4, v + 0x6E0 / 4 + 16, camera.clip_to_prev.begin());
    // TemporalAAParams: (sample index, sample count, jitter x, jitter y), jitter in pixels.
    camera.jitter_x = v[0x890 / 4 + 2];
    camera.jitter_y = v[0x890 / 4 + 3];
    camera.reset = DlssProbe::HistoryBroken(eye);
    camera.view = v;
    camera.origin = eye_origin;
    if (farpoint_dlss->Apply(eye, eye_width, eye_height, scene, depth, depth_view, camera)) {
        ++done;
        summary();
    } else {
        miss("the pass did not run (see the lines above)");
    }
}

void Rasterizer::ApplyFarpointUpscale(int eye, VAddr frame_address) {
    if (FarpointDlss::UpscaleRatio() <= 0.0f || !farpoint_ldr_id || !farpoint_ldr_view) {
        return;
    }
    static u32 done = 0;
    static u32 left_alone = 0;
    static auto period = std::chrono::steady_clock::now();
    auto& picture = texture_cache.GetImage(farpoint_ldr_id);
    if (farpoint_dlss->FinishUpscale(eye, picture, farpoint_ldr_view, frame_address)) {
        ++done;
    } else {
        ++left_alone;
    }
    if (const auto now = std::chrono::steady_clock::now();
        now - period >= std::chrono::seconds{10}) {
        period = now;
        const auto lookups = farpoint_dlss->TakeLookupCounts();
        LOG_INFO(Render_Vulkan,
                 "Farpoint DLSS upscaling: in the last 10 s {} eye pictures made, {} not{}; "
                 "headset frames given the newest pair {}, the one before {}, older {}, none {}",
                 done, left_alone, FarpointDlss::SpatialControl() ? " (control: scaled up)" : "",
                 lookups[0], lookups[1], lookups[2], lookups[3]);
        done = 0;
        left_alone = 0;
    }
}

std::optional<FarpointDlss::Pass::Presented> Rasterizer::FarpointUpscaled(
    VAddr frame_address) const {
    return farpoint_dlss ? farpoint_dlss->FindPresented(frame_address) : std::nullopt;
}

void Rasterizer::DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 stride,
                              u32 max_count, VAddr count_address, u16 vertex_sgpr_offset,
                              u16 instance_sgpr_offset) {
    RENDERER_TRACE;
    Common::FarpointProbe::AddGpuCommand(0);

    scheduler.PopPendingOperations();

    if (!FilterDraw()) {
        return;
    }

    const DrawIndirectParams params = {
        .vertex_sgpr_offset = vertex_sgpr_offset,
        .instance_sgpr_offset = instance_sgpr_offset,
    };
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline(params);
    if (!pipeline) {
        return;
    }
    static const bool async_skip_indirect = [] {
        const char* v = std::getenv("SHADPS4_ASYNC_PIPELINES_SKIP");
        return !v || std::strcmp(v, "0") != 0;
    }();
    if (async_skip_indirect && !pipeline->TryHandle()) {
        return;
    }
    EyeCensus(liverpool->regs, pipeline, 0);
    FrameCapture(liverpool->regs, pipeline, 0, false);

    PrepareRenderState(pipeline);
    if (!BindResources(pipeline)) {
        return;
    }
    const auto state = BeginRendering(pipeline);

    BindVertexBuffers(pipeline);
    if (is_indexed) {
        BindIndexBuffer(0, true);
    }

    const auto size = stride * max_count;
    const auto [buffer, base] = buffer_cache.ObtainBuffer(arg_address + offset, size, false);
    needs_barrier |= runtime.IsBufferAccessed(buffer, base, size);
    bound_buffers.emplace_back(buffer, base, size, vk::AccessFlagBits2::eIndirectCommandRead);

    const VideoCore::Buffer* count_buffer;
    u64 count_offset;
    if (count_address != 0) {
        std::tie(count_buffer, count_offset) = buffer_cache.ObtainBuffer(count_address, 4, false);
        needs_barrier |= runtime.IsBufferAccessed(count_buffer, count_offset, 4);
        bound_buffers.emplace_back(count_buffer, count_offset, 4,
                                   vk::AccessFlagBits2::eIndirectCommandRead);
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    pipeline->BindResources(set_writes, push_data);
    UpdateDynamicState(pipeline, is_indexed);
    scheduler.BeginRendering(state);
    ApplyPartialStencilClear(scheduler.CommandBuffer());

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline->Handle());

    if (is_indexed) {
        ASSERT(sizeof(VkDrawIndexedIndirectCommand) == stride);

        if (count_address != 0) {
            cmdbuf.drawIndexedIndirectCount(buffer->Handle(), base, count_buffer->Handle(),
                                            count_offset, max_count, stride);
        } else {
            cmdbuf.drawIndexedIndirect(buffer->Handle(), base, max_count, stride);
        }
        DebugState.IncDrawCall();
    } else {
        ASSERT(sizeof(VkDrawIndirectCommand) == stride);

        if (count_address != 0) {
            cmdbuf.drawIndirectCount(buffer->Handle(), base, count_buffer->Handle(), count_offset,
                                     max_count, stride);
        } else {
            cmdbuf.drawIndirect(buffer->Handle(), base, max_count, stride);
        }
        DebugState.IncDrawCall();
    }

    ResetBindings(false);
}

// See ProbeWatch::SkyDump.
void Rasterizer::DumpSkyCapture() {
    if (!ProbeWatch::SkyDumpsEnabled() || !ProbeWatch::g_pending_dump) {
        return;
    }
    const ProbeWatch::SkyDump dump = std::move(*ProbeWatch::g_pending_dump);
    ProbeWatch::g_pending_dump.reset();
    if (ProbeWatch::g_sky_dumps >= 40) {
        return;
    }
    ++ProbeWatch::g_sky_dumps;
    const auto directory =
        std::filesystem::path("user/captures") /
        fmt::format("sky-{}", u64(ProbeWatch::Seconds() * 1000.0));
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec) {
        return;
    }
    std::string summary;
    const auto write_out = [&](VideoCore::ImageId id, VAddr address, std::string_view role) {
        const auto& image = texture_cache.GetImage(id);
        const auto& info = image.info;
        if (info.guest_address != address || info.num_samples != 1 || info.props.is_depth) {
            return;
        }
        const auto stem = directory / fmt::format("{:x}_{}_{}", address,
                                                  static_cast<u32>(info.pixel_format), role);
        {
            auto meta_path = stem;
            meta_path += ".txt";
            std::ofstream meta(meta_path);
            meta << fmt::format("format={} width={} height={} levels={} layers={} flags={:#x}\n",
                                vk::to_string(info.pixel_format), info.size.width,
                                info.size.height, info.resources.levels, info.resources.layers,
                                static_cast<u32>(image.flags));
        }
        const float green = texture_cache.DumpGpuImage(id, stem);
        summary += fmt::format(" {} {:#x}: {:.1f}%", role, address, green * 100.0f);
    };
    write_out(dump.target, dump.target_address, "final");
    for (const auto& [id, address] : dump.sources) {
        write_out(id, address, "scratch");
    }
    LOG_INFO(Render_Vulkan,
             "ProbeWatch: {:.2f} s sky capture written out to {}; level-1 texels at the scratch "
             "clear value:{}",
             ProbeWatch::Seconds(), directory.string(), summary);
}

void Rasterizer::DispatchDirect() {
    RENDERER_TRACE;
    Common::FarpointProbe::AddGpuCommand(1);

    scheduler.PopPendingOperations();

    const auto& cs_program = liverpool->GetCsRegs();
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        return;
    }

    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    if (ExecuteShaderHLE(cs, liverpool->regs, cs_program, *this)) {
        return;
    }

    if (!BindResources(pipeline)) {
        return;
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    pipeline->BindResources(set_writes, push_data);

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->Handle());
    cmdbuf.dispatch(cs_program.dim_x, cs_program.dim_y, cs_program.dim_z);
    DebugState.IncDispatch();

    ResetBindings(true);
    DumpSkyCapture();
}

void Rasterizer::DispatchIndirect(VAddr address, u32 offset, u32 size) {
    RENDERER_TRACE;
    Common::FarpointProbe::AddGpuCommand(1);

    scheduler.PopPendingOperations();

    const auto& cs_program = liverpool->GetCsRegs();
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        return;
    }

    if (!BindResources(pipeline)) {
        return;
    }

    const auto [buffer, base] = buffer_cache.ObtainBuffer(address + offset, size, false);
    needs_barrier |= runtime.IsBufferAccessed(buffer, base, size);
    bound_buffers.emplace_back(buffer, base, size, vk::AccessFlagBits2::eIndirectCommandRead);

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    pipeline->BindResources(set_writes, push_data);

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->Handle());
    cmdbuf.dispatchIndirect(buffer->Handle(), base);
    DebugState.IncDispatch();

    ResetBindings(true);
}

u64 Rasterizer::Flush() {
    const u64 current_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return current_tick;
}

void Rasterizer::Finish() {
    scheduler.Finish();
}

void Rasterizer::OnSubmit() {
    buffer_cache.TickFrame();
    texture_cache.ProcessDownloadImages();
    texture_cache.RunGarbageCollector();
    runtime.TickFrame();
}

void Rasterizer::OnFence() {
    texture_cache.ProcessDownloadImages();
}

bool Rasterizer::BindResources(const Pipeline* pipeline) {
    if (IsComputeImageCopy(pipeline) || IsComputeMetaClear(pipeline) ||
        IsComputeImageClear(pipeline)) {
        return false;
    }

    set_write_index = 0;
    set_writes.clear();
    buffer_infos.clear();
    image_infos.clear();
    ProbeWatch::g_sampled.clear();

    bool uses_dma = false;

    // Bind resource buffers and textures.
    Shader::Backend::Bindings binding{};
    push_data = MakeUserData(liverpool->regs);
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            continue;
        }
        set_writes.resize(set_writes.size() + stage->buffers.size() + stage->images.size() +
                          stage->samplers.size());
        BindBuffers(*stage, binding, push_data);
        BindTextures(*stage, binding);
        uses_dma |= stage->uses_dma;
    }

    if (uses_dma) {
        buffer_cache.SynchronizeDmaBuffers();
    }

    return true;
}

void Rasterizer::BindVertexBuffers(const GraphicsPipeline* pipeline) {
    const auto& regs = liverpool->regs;
    VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
    VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> guest_buffers;
    pipeline->GetVertexInputs(attributes, bindings, divisors, guest_buffers,
                              regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);

    if (instance.IsVertexInputDynamicState()) {
        // Update current vertex inputs.
        const auto cmdbuf = scheduler.CommandBuffer();
        cmdbuf.setVertexInputEXT(bindings, attributes);
    }

    if (bindings.empty()) {
        // If there are no bindings, there is nothing further to do.
        return;
    }

    struct BufferRange {
        VAddr base_address;
        VAddr end_address;
        const VideoCore::Buffer* buffer;
        u64 offset;

        [[nodiscard]] size_t GetSize() const {
            return end_address - base_address;
        }
    };

    // Build list of ranges covering the requested buffers
    VertexInputs<BufferRange> ranges{};
    for (const auto& buffer : guest_buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            ranges.emplace_back(buffer.base_address, buffer.base_address + buffer.GetSize());
        }
    }

    // Merge connecting ranges together
    VertexInputs<BufferRange> ranges_merged{};
    if (!ranges.empty()) {
        std::ranges::sort(ranges, [](const BufferRange& lhv, const BufferRange& rhv) {
            return lhv.base_address < rhv.base_address;
        });
        ranges_merged.emplace_back(ranges[0]);
        for (auto range : ranges) {
            auto& prev_range = ranges_merged.back();
            if (prev_range.end_address < range.base_address) {
                ranges_merged.emplace_back(range);
            } else {
                prev_range.end_address = std::max(prev_range.end_address, range.end_address);
            }
        }
    }

    // Map buffers for merged ranges
    for (auto& range : ranges_merged) {
        const u64 size = memory->ClampRangeSize(range.base_address, range.GetSize());
        std::tie(range.buffer, range.offset) =
            buffer_cache.ObtainBuffer(range.base_address, size, false);
        needs_barrier |= runtime.IsBufferAccessed(range.buffer, range.offset, size);
        bound_buffers.emplace_back(range.buffer, range.offset, size,
                                   vk::AccessFlagBits2::eVertexAttributeRead);
    }

    // Bind vertex buffers
    VertexInputs<vk::Buffer> host_buffers;
    VertexInputs<vk::DeviceSize> host_offsets;
    VertexInputs<vk::DeviceSize> host_sizes;
    VertexInputs<vk::DeviceSize> host_strides;
    for (const auto& buffer : guest_buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            const auto host_buffer_info =
                std::ranges::find_if(ranges_merged, [&](const BufferRange& range) {
                    return buffer.base_address >= range.base_address &&
                           buffer.base_address < range.end_address;
                });
            ASSERT(host_buffer_info != ranges_merged.cend());
            host_buffers.emplace_back(host_buffer_info->buffer->Handle());
            host_offsets.push_back(host_buffer_info->offset + buffer.base_address -
                                   host_buffer_info->base_address);
        } else {
            host_buffers.emplace_back(VK_NULL_HANDLE);
            host_offsets.push_back(0);
        }
        host_sizes.push_back(buffer.GetSize());
        host_strides.push_back(buffer.GetStride());
    }

    const auto cmdbuf = scheduler.CommandBuffer();
    const auto num_buffers = guest_buffers.size();
    if (instance.IsVertexInputDynamicState()) {
        cmdbuf.bindVertexBuffers(0, num_buffers, host_buffers.data(), host_offsets.data());
    } else {
        cmdbuf.bindVertexBuffers2(0, num_buffers, host_buffers.data(), host_offsets.data(),
                                  host_sizes.data(), host_strides.data());
    }
}

void Rasterizer::BindIndexBuffer(u32 index_offset, bool is_indirect) {
    const auto& regs = liverpool->regs;

    // Figure out index type and size.
    const bool is_index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
    const vk::IndexType index_type = is_index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
    const VAddr index_address =
        regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size;

    // Bind index buffer.
    const u32 num_indices =
        is_indirect ? regs.max_index_size : std::min(regs.num_indices, regs.max_index_size);
    const u64 requested_size = u64(num_indices) * index_size;
    const u64 mapped_size = memory->ClampRangeSize(index_address, requested_size);
    u32 index_buffer_size = static_cast<u32>(Common::AlignDown(mapped_size, index_size));
    vk::Buffer index_buffer{};
    u64 buffer_offset{};
    if (index_buffer_size != 0) {
        const auto [buffer, offset] =
            buffer_cache.ObtainBuffer(index_address, index_buffer_size, false);
        needs_barrier |= runtime.IsBufferAccessed(buffer, offset, index_buffer_size);
        bound_buffers.emplace_back(buffer, offset, index_buffer_size,
                                   vk::AccessFlagBits2::eIndexRead);
        index_buffer = buffer->Handle();
        buffer_offset = offset;
    } else if (!instance.IsMaintenance6Supported()) {
        const auto* null_buffer = buffer_cache.GetNullIndexBuffer();
        index_buffer_size = static_cast<u32>(null_buffer->SizeBytes());
        needs_barrier |= runtime.IsBufferAccessed(null_buffer, 0, index_buffer_size);
        bound_buffers.emplace_back(null_buffer, 0, index_buffer_size,
                                   vk::AccessFlagBits2::eIndexRead);
        index_buffer = null_buffer->Handle();
    }

    const auto cmdbuf = scheduler.CommandBuffer();
    if (instance.IsMaintenance5Supported()) {
        cmdbuf.bindIndexBuffer2KHR(index_buffer, buffer_offset, index_buffer_size, index_type);
    } else {
        cmdbuf.bindIndexBuffer(index_buffer, buffer_offset, index_type);
    }
}

void Rasterizer::ResetBindings(bool is_compute) {
    for (auto& image_id : bound_images) {
        texture_cache.GetImage(image_id).binding = {};
    }
    for (const auto [buffer, offset, size, src_access] : bound_buffers) {
        const auto dst_stage = is_compute ? vk::PipelineStageFlagBits2::eComputeShader
                                          : vk::PipelineStageFlagBits2::eAllGraphics;
        runtime.AccessBuffer(buffer, offset, size, dst_stage, src_access);
    }
    bound_images.clear();
    bound_buffers.clear();
    needs_barrier = false;
    static const u32 submit_batch_size = [] {
        const char* value = std::getenv("SHADPS4_SUBMIT_BATCH_SIZE");
        const long parsed = value ? std::strtol(value, nullptr, 10) : 0;
        const u32 size = parsed > 0 ? static_cast<u32>(std::clamp(parsed, 32l, 4096l)) : 0;
        LOG_INFO(Render_Vulkan, "Rendering submission batch size: {} (0 disables)", size);
        return size;
    }();
    if (submit_batch_size != 0) {
        const u64 tick = scheduler.CurrentTick();
        if (tick != draw_batch_tick) {
            draw_batch_tick = tick;
            draw_batch_commands = 0;
        }
        if (++draw_batch_commands >= submit_batch_size) {
            scheduler.Flush();
        }
    }
}

bool Rasterizer::IsComputeMetaClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Most of the time when a metadata is updated with a shader it gets cleared. It means
    // we can skip the whole dispatch and update the tracked state instead. Also, it is not
    // intended to be consumed and in such rare cases (e.g. HTile introspection, CRAA) we
    // will need its full emulation anyways.
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);

    // Assume if a shader reads metadata, it is a copy shader.
    for (const auto& desc : info.buffers) {
        const VAddr address = desc.GetSharp(info).base_address;
        if (!desc.IsSpecial() && !desc.is_written && texture_cache.IsMeta(address)) {
            return false;
        }
    }

    // Metadata surfaces are tiled and thus need address calculation to be written properly.
    // If a shader wants to encode HTILE, for example, from a depth image it will have to compute
    // proper tile address from dispatch invocation id. This address calculation contains an xor
    // operation so use it as a heuristic for metadata writes that are probably not clears.
    if (!info.has_bitwise_xor) {
        // Assume if a shader writes metadata without address calculation, it is a clear shader.
        for (const auto& desc : info.buffers) {
            const VAddr address = desc.GetSharp(info).base_address;
            if (!desc.IsSpecial() && desc.is_written && texture_cache.ClearMeta(address)) {
                // Assume all slices were updates
                LOG_TRACE(Render_Vulkan, "Metadata update skipped");
                return true;
            }
        }
    }
    return false;
}

bool Rasterizer::IsComputeImageCopy(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = liverpool->GetCsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() < 2 || info.buffers.size() > 3 ||
        !info.images.empty()) {
        return false;
    }

    // Those 2 buffers must both be formatted. One must be source and another destination.
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (!desc0.is_formatted || !desc1.is_formatted || desc0.is_written == desc1.is_written) {
        return false;
    }
    if (info.buffers.size() == 3 && info.buffers[2].buffer_type != Shader::BufferType::Flatbuf) {
        return false;
    }

    // Buffers must have the same size and each thread of the dispatch must copy 1 dword of data
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    if (buf0.GetSize() != buf1.GetSize() || cs_pgm.dim_x != (buf0.GetSize() / 256)) {
        return false;
    }

    // Find images the buffer alias
    const auto image0_id = texture_cache.FindImageFromRange(buf0.base_address, buf0.GetSize());
    if (!image0_id) {
        return false;
    }
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image copy must be valid
    VideoCore::Image& image0 = texture_cache.GetImage(image0_id);
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image0.info.guest_size != image1.info.guest_size ||
        image0.info.pitch != image1.info.pitch || image0.info.guest_size != buf0.GetSize() ||
        image0.info.num_bits != image1.info.num_bits) {
        return false;
    }

    // Perform image copy
    VideoCore::Image& src_image = desc0.is_written ? image1 : image0;
    VideoCore::Image& dst_image = desc0.is_written ? image0 : image1;
    if (ProbeWatch::Enabled() &&
        (ProbeWatch::Watched(src_image, src_image.info.size.width, src_image.info.size.height) ||
         ProbeWatch::Watched(dst_image, dst_image.info.size.width, dst_image.info.size.height)) &&
        ProbeWatch::Take((dst_image.info.guest_address * 31) ^ info.pgm_hash ^ 1)) {
        LOG_INFO(Render_Vulkan,
                 "ProbeWatch: {:.2f} s compute copy {:016x} done as an image copy: {:#x} {} "
                 "{}x{} levels {} layers {} -> {:#x} {} {}x{} levels {} layers {}",
                 ProbeWatch::Seconds(), info.pgm_hash, src_image.info.guest_address,
                 vk::to_string(src_image.info.pixel_format), src_image.info.size.width,
                 src_image.info.size.height, src_image.info.resources.levels,
                 src_image.info.resources.layers, dst_image.info.guest_address,
                 vk::to_string(dst_image.info.pixel_format), dst_image.info.size.width,
                 dst_image.info.size.height, dst_image.info.resources.levels,
                 dst_image.info.resources.layers);
    }
    runtime.CopyColorAndDepth(&src_image, &dst_image);
    return true;
}

bool Rasterizer::IsComputeImageClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = liverpool->GetCsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() < 2 || info.buffers.size() > 3 ||
        !info.images.empty()) {
        return false;
    }

    // From those 2 buffers, first must hold the clear vector and second the image being cleared
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (desc0.is_formatted || !desc1.is_formatted || desc0.is_written || !desc1.is_written) {
        return false;
    }
    if (info.buffers.size() == 3 && info.buffers[2].buffer_type != Shader::BufferType::Flatbuf) {
        return false;
    }

    // First buffer must have size of vec4 and second the size of a single layer
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    const u32 buf1_bpp = AmdGpu::NumBitsPerBlock(buf1.GetDataFmt());
    if (buf0.GetSize() != 16 || (cs_pgm.dim_x * 128ULL * (buf1_bpp / 8)) != buf1.GetSize()) {
        return false;
    }

    // Find image the buffer alias
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image clear must be valid
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image1.info.guest_size != buf1.GetSize() || image1.info.num_bits != buf1_bpp ||
        image1.info.props.is_depth) {
        return false;
    }

    // Perform image clear
    const float* values = reinterpret_cast<float*>(buf0.base_address);
    if (ProbeWatch::Enabled() &&
        ProbeWatch::Watched(image1, image1.info.size.width, image1.info.size.height) &&
        ProbeWatch::Take((image1.info.guest_address * 31) ^ info.pgm_hash ^ 2)) {
        LOG_INFO(Render_Vulkan,
                 "ProbeWatch: {:.2f} s compute clear {:016x} done as an image clear: {:#x} {} "
                 "{}x{} levels {} layers {}, values {} {} {} {} (words {:#x} {:#x} {:#x} {:#x})",
                 ProbeWatch::Seconds(), info.pgm_hash, image1.info.guest_address,
                 vk::to_string(image1.info.pixel_format), image1.info.size.width,
                 image1.info.size.height, image1.info.resources.levels,
                 image1.info.resources.layers, values[0], values[1], values[2], values[3],
                 std::bit_cast<u32>(values[0]), std::bit_cast<u32>(values[1]),
                 std::bit_cast<u32>(values[2]), std::bit_cast<u32>(values[3]));
    }
    const vk::ClearValue clear = {
        .color = {.float32 = std::array<float, 4>{values[0], values[1], values[2], values[3]}},
    };
    const VideoCore::SubresourceRange range = {
        .base =
            {
                .level = 0,
                .layer = 0,
            },
        .extent = image1.info.resources,
    };
    runtime.ClearImage(&image1, range, clear);
    return true;
}

void Rasterizer::BindBuffers(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                             Shader::PushData& push_data) {
    const u64 alignment = instance.StorageMinAlignment();
    u32 trace_index = 0;
    for (const auto& desc : stage.buffers) {
        const u32 buffer_index = trace_index++;
        const auto src_access =
            vk::AccessFlagBits2::eShaderRead |
            (desc.is_written ? vk::AccessFlagBits2::eShaderWrite : vk::AccessFlagBits2::eNone);
        if (desc.IsSpecial()) {
            if (desc.buffer_type == Shader::BufferType::GdsBuffer) {
                const auto* gds_buf = buffer_cache.GetGdsBuffer();
                buffer_infos.emplace_back(gds_buf->Handle(), 0, gds_buf->SizeBytes());
                needs_barrier |=
                    runtime.IsBufferAccessed(gds_buf, 0, gds_buf->SizeBytes(), desc.is_written);
                bound_buffers.emplace_back(gds_buf, 0, gds_buf->SizeBytes(), src_access);
            } else if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                auto& vk_buffer = buffer_cache.GetStreamBuffer();
                const u32 ubo_size = stage.flattened_ud_buf.size() * sizeof(u32);
                DlssProbe::TraceBuffer(
                    stage, buffer_index, "flattened user data", 0, ubo_size, false,
                    reinterpret_cast<const u8*>(stage.flattened_ud_buf.data()));
                const u64 offset =
                    vk_buffer.Copy(stage.flattened_ud_buf.data(), ubo_size, alignment);
                buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
            } else if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
                // Permutations compiled without enabled planes never read the buffer, so the
                // declared binding is satisfied with a null descriptor instead of a copy.
                if (liverpool->regs.clipper_control.user_clip_plane_enable == 0) {
                    buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
                } else {
                    auto& vk_buffer = buffer_cache.GetStreamBuffer();
                    std::array<float, AmdGpu::NUM_CLIP_PLANES * 4> planes{};
                    for (u32 i = 0; i < AmdGpu::NUM_CLIP_PLANES; ++i) {
                        const auto& plane = liverpool->regs.clip_user_data[i];
                        planes[i * 4 + 0] = std::bit_cast<float>(plane.data_x);
                        planes[i * 4 + 1] = std::bit_cast<float>(plane.data_y);
                        planes[i * 4 + 2] = std::bit_cast<float>(plane.data_z);
                        planes[i * 4 + 3] = std::bit_cast<float>(plane.data_w);
                    }
                    const u32 ubo_size = static_cast<u32>(sizeof(planes));
                    const u64 offset = vk_buffer.Copy(planes.data(), ubo_size, alignment);
                    buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
                }
            } else if (desc.buffer_type == Shader::BufferType::BdaPagetable) {
                DlssProbe::TraceBuffer(stage, buffer_index, "pointer page table", 0, 0, false,
                                       nullptr);
                const auto* bda_buffer = buffer_cache.GetBdaPageTableBuffer();
                buffer_infos.emplace_back(bda_buffer->Handle(), 0, bda_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::FaultBuffer) {
                const auto* fault_buffer = buffer_cache.GetFaultBuffer();
                buffer_infos.emplace_back(fault_buffer->Handle(), 0, fault_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::SharedMemory) {
                auto& lds_buffer = buffer_cache.GetStreamBuffer();
                const auto& cs_program = liverpool->GetCsRegs();
                const auto lds_size = cs_program.SharedMemSize() * cs_program.NumWorkgroups();
                const auto [data, offset] = lds_buffer.Map(lds_size, alignment);
                std::memset(data, 0, lds_size);
                lds_buffer.Commit();
                buffer_infos.emplace_back(lds_buffer.Handle(), offset, lds_size);
            } else {
                UNREACHABLE_MSG("Unexpected buffer type {}", u32(desc.buffer_type));
            }
        } else {
            const auto vsharp = desc.GetSharp(stage);
            if (vsharp.base_address == 0 || vsharp.GetSize() == 0) {
                DlssProbe::TraceBuffer(stage, buffer_index, "null", vsharp.base_address,
                                       vsharp.GetSize(), desc.is_written, nullptr);
                buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
            } else {
                const u64 size = memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize());
                DlssProbe::TraceBuffer(
                    stage, buffer_index, desc.is_formatted ? "formatted" : "guest",
                    vsharp.base_address, size, desc.is_written,
                    size == vsharp.GetSize() ? std::bit_cast<const u8*>(vsharp.base_address)
                                             : nullptr);
                if (size != vsharp.GetSize()) {
                    LOG_ERROR(Render, "Clamped size from {} to {} for stage {:#x}",
                              vsharp.GetSize(), size, stage.pgm_hash);
                }
                const auto [buffer, offset] = buffer_cache.ObtainBuffer(
                    vsharp.base_address, size, desc.is_written, desc.is_formatted);
                const u64 offset_aligned = Common::AlignDown(offset, alignment);
                const u64 adjust = offset - offset_aligned;
                if (adjust % 4 != 0) {
                    LOG_WARNING(Render_Vulkan, "Buffer binding in shader {:#x} isn't dword aligned",
                                stage.pgm_hash);
                }
                push_data.AddOffset(binding.buffer, adjust);
                if (!desc.is_written) {
                    DlssProbe::OnBuffer(vsharp.base_address, size);
                }
                buffer_infos.emplace_back(buffer->Handle(), offset_aligned, size + adjust);
                bound_buffers.emplace_back(buffer, offset, size, src_access);
                if (desc.is_written) {
                    // Raw storage-buffer writes can also make an aliased cached image stale.
                    texture_cache.InvalidateMemoryFromGPU(vsharp.base_address, size);
                }
                needs_barrier |= runtime.IsBufferAccessed(buffer, offset, size, desc.is_written);
            }
        }

        auto& set_write = set_writes[set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eStorageBuffer;
        set_write.pBufferInfo = &buffer_infos.back();
        ++binding.buffer;
    }
}

void Rasterizer::BindTextures(const Shader::Info& stage, Shader::Backend::Bindings& binding) {
    const u32 first_image_idx = image_infos.size();
    // To emulate storing to explicit mip levels, build a descriptor array with each mip level.
    boost::container::small_vector<u32, 8> image_descriptor_array_sizes;

    u32 num_images{};
    for (const auto& image_desc : stage.images) {
        const auto tsharp = image_desc.GetSharp(stage);
        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid) {
            image_bindings[num_images++].image_id = {};
            image_descriptor_array_sizes.push_back(1);
            continue;
        }

        if (!memory->IsValidGpuMapping(tsharp.Address(), 0) ||
            !magic_enum::enum_contains(data_fmt) || !magic_enum::enum_contains(num_fmt)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid T# address={:#x}, pitch={}, width={}, "
                        "data_format={}, num_format={}",
                        tsharp.Address(), tsharp.pitch, tsharp.width, static_cast<u32>(data_fmt),
                        static_cast<u32>(num_fmt));
            image_bindings[num_images++].image_id = {};
            image_descriptor_array_sizes.push_back(1);
            continue;
        }

        DlssProbe::OnTexture(tsharp);
        const Shader::MipStorageFallbackMode mip_fallback_mode = image_desc.mip_fallback_mode;
        const u32 num_bindings = image_desc.NumBindings(stage);

        for (auto i = 0; i < num_bindings; i++) {
            auto& [image_id, desc] = image_bindings[num_images++];
            std::construct_at(&desc, tsharp, image_desc);

            if (mip_fallback_mode == Shader::MipStorageFallbackMode::ConstantIndex) {
                ASSERT(num_bindings == 1);
                desc.view_info.range.base.level += image_desc.constant_mip_index;
                desc.view_info.range.extent.levels = 1;
            } else if (mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex) {
                desc.view_info.range.base.level += i;
                desc.view_info.range.extent.levels = 1;
            }

            image_id = texture_cache.FindImage(desc);
            auto* image = &texture_cache.GetImage(image_id);
            if (auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
                // If this image has an associated depth image, it's a stencil attachment.
                // Redirect the access to the actual depth-stencil buffer.
                image_id = depth_image_id;
                image = &texture_cache.GetImage(image_id);
            }
            if (image->binding.is_bound) {
                // The image is already bound. In case if it is about to be used as storage we
                // need to force general layout on it.
                image->binding.force_general |= image_desc.is_written;
            }
            image->binding.is_bound = 1u;
        }

        image_descriptor_array_sizes.push_back(num_bindings);
    }

    // Second pass to re-bind images that were updated after binding
    for (u32 i = 0; i < num_images; ++i) {
        auto& [image_id, desc] = image_bindings[i];
        bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        if (!image_id) {
            image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        } else {
            if (auto& old_image = texture_cache.GetImage(image_id);
                old_image.binding.needs_rebind) {
                old_image.binding = {};
                image_id = texture_cache.FindImage(desc);
            }

            bound_images.emplace_back(image_id);

            auto& image = texture_cache.GetImage(image_id);
            auto& image_view = texture_cache.FindTexture(image_id, desc);
            // Farpoint: the HDR scene colour the tone mapper reads (both eyes side by side).
            if (DlssProbe::TonemapEye() >= 0 && !is_storage &&
                image.info.pixel_format == vk::Format::eR16G16B16A16Sfloat &&
                image.info.size.width >= 1024 && image.info.resources.levels == 1 &&
                image.info.resources.layers == 1) {
                farpoint_scene_id = image_id;
            }
            // Farpoint: the tone-mapped picture FXAA reads (both eyes side by side).
            if (DlssProbe::FxaaEye() >= 0 && !is_storage && !farpoint_ldr_id &&
                image.info.resources.levels == 1 && image.info.resources.layers == 1) {
                farpoint_ldr_id = image_id;
                farpoint_ldr_view = *image_view.image_view;
                static bool said = false;
                if (!said) {
                    said = true;
                    const auto& mapping = image_view.info.mapping;
                    LOG_INFO(Render_Vulkan,
                             "Farpoint DLSS: FXAA reads {:#x} ({}x{} {}) through a {} view, "
                             "channels r={} g={} b={} a={}",
                             image.info.guest_address, image.info.size.width,
                             image.info.size.height, vk::to_string(image.info.pixel_format),
                             vk::to_string(image_view.info.format), static_cast<u32>(mapping.r),
                             static_cast<u32>(mapping.g), static_cast<u32>(mapping.b),
                             static_cast<u32>(mapping.a));
                }
            }
            const auto binding = image.binding;

            // The image is either bound as storage in a separate descriptor or bound as render
            // target in feedback loop. Depth images are excluded because they can't be bound as
            // storage and feedback loop doesn't make sense for them
            if ((binding.force_general || binding.is_target) && !image.info.props.is_depth) {
                if (instance.IsAttachmentFeedbackLoopLayoutSupported() && image.binding.is_target) {
                    needs_barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT,
                        vk::PipelineStageFlagBits2::eAllGraphics, vk::AccessFlagBits2::eShaderRead);
                } else {
                    needs_barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                        desc.view_info.range);
                }
            } else {
                if (is_storage) {
                    needs_barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                        desc.view_info.range);
                } else {
                    const auto new_layout = image.info.props.is_depth
                                                ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                                : vk::ImageLayout::eShaderReadOnlyOptimal;
                    needs_barrier |= runtime.Transit(
                        &image, new_layout, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead, desc.view_info.range);
                }
            }
            image.usage.storage |= is_storage;
            image.usage.texture |= !is_storage;
            if (ProbeWatch::Enabled()) {
                const auto& range = desc.view_info.range;
                ProbeWatch::g_sampled.push_back({
                    .image_id = image_id,
                    .image_address = image.info.guest_address,
                    .address = desc.info.guest_address,
                    .format = image.info.pixel_format,
                    .width = image.info.size.width,
                    .base_level = range.base.level,
                    .levels = range.extent.levels,
                    .base_layer = range.base.layer,
                    .layers = range.extent.layers,
                    .image_levels = image.info.resources.levels,
                    .image_layers = image.info.resources.layers,
                    .storage = is_storage,
                    .watched = is_storage && ProbeWatch::Watched(image, desc.info.size.width,
                                                                 desc.info.size.height),
                    .layered = ProbeWatch::IsLayeredWithLevels(image),
                });
            }

            image_infos.emplace_back(VK_NULL_HANDLE, *image_view.image_view,
                                     image.backing->state.layout);
        }
    }

    if (ProbeWatch::Enabled() && stage.sw_stage == Shader::SwStage::Compute) {
        for (const auto& written : ProbeWatch::g_sampled) {
            if (!ProbeWatch::SkyDumpsEnabled() || !written.storage || !written.layered) {
                continue;
            }
            auto& sources = ProbeWatch::g_sources[written.image_address];
            if (written.base_level == 0) {
                sources.clear();
            }
            for (const auto& read : ProbeWatch::g_sampled) {
                if (read.storage || !read.layered ||
                    std::ranges::any_of(sources, [&](const auto& known) {
                        return known.second == read.image_address;
                    })) {
                    continue;
                }
                sources.emplace_back(read.image_id, read.image_address);
            }
            // The last face of the last level of the source cubes: the target's own level count
            // grows with each level written (the texture cache remakes it), so it cannot tell.
            u32 source_levels = 0;
            for (const auto& source : sources) {
                const auto& source_image = texture_cache.GetImage(source.first);
                source_levels = std::max<u32>(source_levels, source_image.info.resources.levels);
            }
            const u32 faces = std::min<u32>(written.image_layers, 6);
            if (!sources.empty() && written.base_level + 1 == source_levels &&
                written.base_layer + written.layers == faces) {
                ProbeWatch::g_pending_dump = ProbeWatch::SkyDump{
                    written.image_id, written.image_address, std::move(sources)};
                ProbeWatch::g_sources.erase(written.image_address);
            }
            break;
        }
        for (const auto& written : ProbeWatch::g_sampled) {
            if (!written.watched) {
                continue;
            }
            if (written.layered ? !ProbeWatch::TakeLayered(written.image_address)
                                : !ProbeWatch::Take((written.address * 31) ^ stage.pgm_hash ^
                                                    written.base_level)) {
                continue;
            }
            LOG_INFO(Render_Vulkan,
                     "ProbeWatch: {:.2f} s compute {:016x} writes{} | reads{}",
                     ProbeWatch::Seconds(), stage.pgm_hash, ProbeWatch::Describe(true),
                     ProbeWatch::Describe(false));
            break;
        }
    }

    u32 image_info_idx = first_image_idx;
    u32 image_binding_idx = 0;
    for (u32 array_size : image_descriptor_array_sizes) {
        const auto& [_, desc] = image_bindings[image_binding_idx];
        const bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        auto& set_write = set_writes[set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = array_size;
        set_write.descriptorType =
            is_storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage;
        set_write.pImageInfo = &image_infos[image_info_idx];

        image_info_idx += array_size;
        image_binding_idx += array_size;
        binding.unified += array_size;
    }

    for (const auto& sampler : stage.samplers) {
        auto ssharp = sampler.GetSharp(stage);
        if (!ssharp.Valid() || (ssharp.border_color_type.Value() == AmdGpu::BorderColor::Custom &&
                                liverpool->regs.ta_bc_base.Address() == 0)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid S# max_aniso={}, filter_mode={}, mip_filter={}, "
                        "border_color_type={}, border_color_base={:#x}",
                        static_cast<u32>(ssharp.max_aniso.Value()),
                        static_cast<u32>(ssharp.filter_mode.Value()),
                        static_cast<u32>(ssharp.mip_filter.Value()),
                        static_cast<u32>(ssharp.border_color_type.Value()),
                        liverpool->regs.ta_bc_base.Address());
            ssharp = AmdGpu::Sampler{};
        }
        const auto vk_sampler =
            texture_cache.GetSampler(ssharp, liverpool->regs.ta_bc_base, sampler.is_depth);
        image_infos.emplace_back(vk_sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        auto& set_write = set_writes[set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eSampler;
        set_write.pImageInfo = &image_infos.back();
    }
}

RenderState Rasterizer::BeginRendering(const GraphicsPipeline* pipeline) {
    attachment_feedback_loop = false;
    g_partial_stencil_clear.pending = false;
    const auto& regs = liverpool->regs;
    const auto& key = pipeline->GetGraphicsKey();
    RenderState state;
    state.width = instance.GetMaxFramebufferWidth();
    state.height = instance.GetMaxFramebufferHeight();
    state.num_layers = std::numeric_limits<u16>::max();
    state.num_color_attachments = std::bit_width(key.mrt_mask);
    for (auto cb = 0u; cb < state.num_color_attachments; ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        if (!image_id) {
            state.color_attachments[cb] = {};
            continue;
        }
        auto* image = &texture_cache.GetImage(image_id);
        if (image->binding.needs_rebind) {
            image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
            image = &texture_cache.GetImage(image_id);
        }
        texture_cache.UpdateImage(image_id);
        runtime.SetBackingSamples(image, key.color_samples[cb]);
        const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
        const auto slice = image_view.info.range.base.layer;
        const auto mip = image_view.info.range.base.level;

        const auto& col_buf = regs.color_buffers[cb];
        const bool is_clear = texture_cache.IsMetaCleared(col_buf.CmaskAddress(), slice);
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);
        if (ProbeWatch::Enabled() &&
            ProbeWatch::Watched(*image, desc.info.size.width, desc.info.size.height)) {
            const auto* fs = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
            const u64 fs_hash = fs ? fs->pgm_hash : 0;
            if (ProbeWatch::IsLayeredWithLevels(*image)
                    ? ProbeWatch::TakeLayered(image->info.guest_address)
                    : ProbeWatch::Take((col_buf.Address() * 31) ^ fs_hash)) {
                LOG_INFO(Render_Vulkan,
                         "ProbeWatch: {:.2f} s draw fs {:016x} into {:#x} {}x{} {} -> image "
                         "{:#x} {}x{} levels {} layers {}, level {} layer {}+{}{}{} | reads{}",
                         ProbeWatch::Seconds(), fs_hash, col_buf.Address(),
                         desc.info.size.width, desc.info.size.height,
                         vk::to_string(desc.info.pixel_format), image->info.guest_address,
                         image->info.size.width, image->info.size.height,
                         image->info.resources.levels, image->info.resources.layers, mip, slice,
                         image_view.info.range.extent.layers,
                         is_clear ? ", cleared first" : "",
                         regs.blend_control[cb].enable ? ", blended" : "",
                         ProbeWatch::Describe(false));
            }
        }

        if (image->binding.is_bound) {
            ASSERT_MSG(!image->binding.force_general,
                       "Having image both as storage and render target is unsupported");
            runtime.FlushBarriers();
            needs_barrier |=
                runtime.Transit(image,
                                instance.IsAttachmentFeedbackLoopLayoutSupported()
                                    ? vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT
                                    : vk::ImageLayout::eGeneral,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentWrite |
                                    vk::AccessFlagBits2::eColorAttachmentRead);
            attachment_feedback_loop = true;
        } else {
            needs_barrier |= runtime.Transit(image, vk::ImageLayout::eColorAttachmentOptimal,
                                             vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                             vk::AccessFlagBits2::eColorAttachmentWrite |
                                                 vk::AccessFlagBits2::eColorAttachmentRead,
                                             desc.view_info.range);
        }

        state.width = std::min<u32>(state.width, std::max(image->info.size.width >> mip, 1u));
        state.height = std::min<u32>(state.height, std::max(image->info.size.height >> mip, 1u));
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        const auto clear_value =
            is_clear ? LiverpoolToVK::ColorBufferClearValue(col_buf) : vk::ClearValue{};
        auto& attachment = state.color_attachments[cb];
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image->backing->state.layout;
        attachment.clear_value = clear_value.color.uint32;
        attachment.is_clear = is_clear;

        image->usage.render_target = 1u;
    }
    for (u32 cb = state.num_color_attachments; cb < state.color_attachments.size(); ++cb) {
        state.color_attachments[cb] = {};
    }

    if (auto image_id = db_desc.image_id; image_id) {
        auto& desc = db_desc.desc;
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& image_view = texture_cache.FindDepthTarget(image_id, desc);
        auto& image = texture_cache.GetImage(image_id);

        const auto slice = image_view.info.range.base.layer;
        const bool is_depth_clear =
            (regs.depth_render_control.depth_clear_enable && regs.depth_control.depth_enable &&
             regs.depth_control.depth_write_enable) ||
            texture_cache.IsMetaCleared(htile_address, slice);
        bool is_stencil_clear = regs.depth_render_control.stencil_clear_enable;
        texture_cache.TouchMeta(htile_address, slice, false);
        ASSERT(desc.view_info.range.extent.levels == 1 && !image.binding.needs_rebind);

        const bool has_stencil = image.info.props.has_stencil;
        // A stencil clear that does not cover the whole target is made as a clear of its
        // rectangle once rendering has begun (see PartialStencilClear).
        bool partial_stencil_clear = false;
        g_partial_stencil_clear.pending = false;
        if (is_stencil_clear && has_stencil && regs.depth_buffer.StencilValid() &&
            !desc.view_info.is_storage) {
            const vk::Rect2D rect =
                DrawRect(regs, image.info.size.width, image.info.size.height);
            if (rect.extent.width < image.info.size.width ||
                rect.extent.height < image.info.size.height) {
                ++g_stencil_clears_partial;
                g_last_partial_clear = rect;
                if (PartialStencilClearsEnabled()) {
                    partial_stencil_clear = true;
                    is_stencil_clear = false;
                    g_partial_stencil_clear = {true, rect, regs.stencil_clear};
                }
            } else {
                ++g_stencil_clears_whole;
            }
        }
        // Stencil writes can be enabled while depth writes are off.
        const bool stencil_write =
            has_stencil && (regs.depth_control.stencil_enable || partial_stencil_clear) &&
            !desc.view_info.is_storage;
        const auto new_layout = desc.view_info.is_storage
                                    ? has_stencil ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                                  : vk::ImageLayout::eDepthAttachmentOptimal
                                : stencil_write
                                    ? vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal
                                : has_stencil ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                              : vk::ImageLayout::eDepthReadOnlyOptimal;
        needs_barrier |= runtime.Transit(&image, new_layout,
                                         vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                             vk::PipelineStageFlagBits2::eLateFragmentTests,
                                         vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                                             vk::AccessFlagBits2::eDepthStencilAttachmentRead,
                                         desc.view_info.range);

        state.width = std::min<u32>(state.width, image.info.size.width);
        state.height = std::min<u32>(state.height, image.info.size.height);
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        auto& attachment = state.depth_stencil_attachment;
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image.backing->state.layout;
        attachment.clear_value = {};
        attachment.is_clear = 0;

        if (regs.depth_buffer.DepthValid()) {
            attachment.clear_value[0] = is_depth_clear ? std::bit_cast<u32>(regs.depth_clear) : 0u;
            attachment.has_depth = true;
            attachment.depth_clear = is_depth_clear;
        }
        if (regs.depth_buffer.StencilValid()) {
            attachment.clear_value[1] = is_stencil_clear ? regs.stencil_clear : 0u;
            attachment.has_stencil = true;
            attachment.stencil_clear = is_stencil_clear;
        }

        image.usage.depth_target = true;
    } else {
        state.depth_stencil_attachment = {};
    }

    if (state.num_layers == std::numeric_limits<u16>::max()) {
        state.num_layers = 1;
    }

    return state;
}

void Rasterizer::Resolve() {
    const auto& mrt0_hint = liverpool->last_cb_extent[0];
    const auto& mrt1_hint = liverpool->last_cb_extent[1];
    VideoCore::TextureCache::ImageDesc mrt0_desc{liverpool->regs.color_buffers[0], mrt0_hint};
    VideoCore::TextureCache::ImageDesc mrt1_desc{liverpool->regs.color_buffers[1], mrt1_hint};
    auto& mrt0_image = texture_cache.GetImage(texture_cache.FindImage(mrt0_desc, true));
    auto& mrt1_image = texture_cache.GetImage(texture_cache.FindImage(mrt1_desc, true));

    ScopeMarkerBegin(fmt::format("Resolve:MRT0={:#x}:MRT1={:#x}",
                                 liverpool->regs.color_buffers[0].Address(),
                                 liverpool->regs.color_buffers[1].Address()));
    runtime.ResolveImage(&mrt0_image, &mrt1_image, mrt0_desc.view_info.range,
                         mrt1_desc.view_info.range);
    ScopeMarkerEnd();
}

void Rasterizer::DepthStencilCopy(bool is_depth, bool is_stencil) {
    auto& regs = liverpool->regs;

    auto read_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), liverpool->last_db_extent, false);
    auto write_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), liverpool->last_db_extent, true);

    auto& read_image = texture_cache.GetImage(texture_cache.FindImage(read_desc));
    const auto write_id = texture_cache.FindImage(write_desc);
    auto& write_image = texture_cache.GetImage(write_id);
    // The copy destination is never bound as a target, so its stencil plane is linked here.
    texture_cache.AssociateStencil(write_id, write_desc.info);

    VideoCore::SubresourceRange sub_range;
    sub_range.base.layer = liverpool->regs.depth_view.slice_start;
    sub_range.extent.layers = liverpool->regs.depth_view.NumSlices() - sub_range.base.layer;

    ScopeMarkerBegin(fmt::format(
        "DepthStencilCopy:DR={:#x}:SR={:#x}:DW={:#x}:SW={:#x}", regs.depth_buffer.DepthAddress(),
        regs.depth_buffer.StencilAddress(), regs.depth_buffer.DepthWriteAddress(),
        regs.depth_buffer.StencilWriteAddress()));

    runtime.CopyDepthStencil(&read_image, &write_image, sub_range);

    ScopeMarkerEnd();
}

void Rasterizer::FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds) {
    ASSERT_MSG(address % 4 == 0 && num_bytes % 4 == 0,
               "FillBuffer address and size must be a multiple of 4 bytes");
    if (!is_gds) {
        if (num_bytes >= 4096) {
            VideoCore::NoteGpuCopy(address, 0, num_bytes, 32);
        }
        texture_cache.ClearMeta(address);
        if (!buffer_cache.IsRegionGpuModified(address, num_bytes)) {
            u32* buffer = std::bit_cast<u32*>(address);
            std::fill(buffer, buffer + (num_bytes / sizeof(u32)), value);
            return;
        }
    }
    const auto [buffer, offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (is_gds) {
            return {buffer_cache.GetGdsBuffer(), address};
        }
        return buffer_cache.ObtainBuffer(address, num_bytes, true);
    }();
    runtime.FillBuffer(buffer, offset, num_bytes, value);
}

void Rasterizer::CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds) {
    if (!dst_gds && !src_gds && num_bytes >= 4096) {
        const u32 detail =
            (buffer_cache.IsRegionGpuModified(src, num_bytes) ? 2u : 0u) |
            (buffer_cache.IsRegionGpuModified(dst, num_bytes) ? 4u : 0u) |
            (texture_cache.FindImageFromRange(src, num_bytes) ? 8u : 0u);
        VideoCore::NoteGpuCopy(dst, src, num_bytes, detail | ((detail & 14u) != 0 ? 1u : 0u));
    }
    if (!dst_gds && !buffer_cache.IsRegionGpuModified(dst, num_bytes)) {
        if (!src_gds && !buffer_cache.IsRegionGpuModified(src, num_bytes) &&
            !texture_cache.FindImageFromRange(src, num_bytes)) {
            // Both buffers were not transferred to GPU yet. Can safely copy in host memory.
            std::memcpy(std::bit_cast<void*>(dst), std::bit_cast<void*>(src), num_bytes);
            return;
        }
    }
    texture_cache.InvalidateMemoryFromGPU(dst, num_bytes);
    const auto* gds_buffer = buffer_cache.GetGdsBuffer();
    const auto [src_buffer, src_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (src_gds) {
            return {gds_buffer, src};
        }
        // A copy takes what is in memory (or what the GPU wrote there). It must not be handed
        // the stand-in constant the buffer cache gives shaders that read a depth buffer's or a
        // colour target's metadata: that path (texel-buffer reads) is skipped for an address
        // registered as metadata. SHADPS4_META_FILL_STICKY=1 restores the old behaviour.
        static const bool sticky = [] {
            const char* value = std::getenv("SHADPS4_META_FILL_STICKY");
            return value != nullptr && value[0] == '1';
        }();
        const bool is_meta = !sticky && texture_cache.IsMeta(src).has_value();
        if (is_meta) {
            static u32 logged = 0; // GPU thread only
            if (logged++ < 16) {
                LOG_INFO(Render_Vulkan,
                         "A memory copy reads {:#x} ({} bytes to {:#x}), registered as surface "
                         "metadata: memory used, not the stand-in constant",
                         src, num_bytes, dst);
            }
        }
        return buffer_cache.ObtainBuffer(src, num_bytes, false, !is_meta);
    }();
    const auto [dst_buffer, dst_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (dst_gds) {
            return {gds_buffer, dst};
        }
        return buffer_cache.ObtainBuffer(dst, num_bytes, true, true);
    }();
    const vk::BufferCopy copy = {
        .srcOffset = src_offset,
        .dstOffset = dst_offset,
        .size = num_bytes,
    };
    runtime.CopyBuffer(src_buffer, dst_buffer, std::span{&copy, 1});
}

u32 Rasterizer::ReadDataFromGds(u32 gds_offset) {
    auto* gds_buf = buffer_cache.GetGdsBuffer();
    u32 value;
    std::memcpy(&value, gds_buf->mapped_data.data() + gds_offset, sizeof(u32));
    return value;
}

bool Rasterizer::InvalidateMemory(VAddr addr, u64 size, bool assume_locks) {
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.InvalidateMemory(addr, size, assume_locks);
    texture_cache.InvalidateMemory(addr, size);
    return true;
}

bool Rasterizer::ReadMemory(VAddr addr, u64 size, bool assume_locks) {
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.ReadMemory(addr, size, false, assume_locks);
    return true;
}

bool Rasterizer::IsMapped(VAddr addr, u64 size) {
    if (size == 0) {
        // There is no memory, so not mapped.
        return false;
    }
    if (static_cast<u64>(addr) > std::numeric_limits<u64>::max() - size) {
        // Memory range wrapped the address space, cannot be mapped.
        return false;
    }
    const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);

    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    return boost::icl::contains(mapped_ranges, range);
}

void Rasterizer::MapMemory(VAddr addr, u64 size) {
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges += decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::RegisterMemory(VAddr addr, u64 size) {
    page_manager.OnGpuMap(addr, size);
}

void Rasterizer::UnmapMemory(VAddr addr, u64 size) {
    VideoCore::NoteGpuCopy(addr, 0, size, 16);
    // SHADPS4_UNMAP_DOWNLOADS=1 restores copying GPU-written data back before an unmap.
    static const bool download = [] {
        const char* value = std::getenv("SHADPS4_UNMAP_DOWNLOADS");
        return value != nullptr && value[0] == '1';
    }();
    if (download) {
        buffer_cache.InvalidateMemory(addr, size);
    } else {
        buffer_cache.DiscardMemory(addr, size);
    }
    texture_cache.UnmapMemory(addr, size);
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges -= decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::UpdateDynamicState(const GraphicsPipeline* pipeline, const bool is_indexed) const {
    UpdateViewportScissorState();
    UpdateDepthStencilState();
    UpdatePrimitiveState(is_indexed);
    UpdateRasterizationState();
    UpdateColorBlendingState(pipeline);

    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.Commit(instance, scheduler.CommandBuffer());
}

void Rasterizer::UpdateViewportScissorState() const {
    const auto& regs = liverpool->regs;

    const auto combined_scissor_value_tl = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::max({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const auto combined_scissor_value_br = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::min({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const bool enable_offset = !regs.window_scissor.window_offset_disable;

    AmdGpu::Scissor scsr{};
    scsr.top_left_x = combined_scissor_value_tl(
        regs.screen_scissor.top_left_x, s16(regs.window_scissor.top_left_x),
        s16(regs.generic_scissor.top_left_x),
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.top_left_y = combined_scissor_value_tl(
        regs.screen_scissor.top_left_y, s16(regs.window_scissor.top_left_y),
        s16(regs.generic_scissor.top_left_y),
        enable_offset ? regs.window_offset.window_y_offset : 0);
    scsr.bottom_right_x = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_x, regs.window_scissor.bottom_right_x,
        regs.generic_scissor.bottom_right_x,
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.bottom_right_y = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_y, regs.window_scissor.bottom_right_y,
        regs.generic_scissor.bottom_right_y,
        enable_offset ? regs.window_offset.window_y_offset : 0);

    boost::container::static_vector<vk::Viewport, AmdGpu::NUM_VIEWPORTS> viewports;
    boost::container::static_vector<vk::Rect2D, AmdGpu::NUM_VIEWPORTS> scissors;

    if (regs.polygon_control.enable_window_offset &&
        (regs.window_offset.window_x_offset != 0 || regs.window_offset.window_y_offset != 0)) {
        LOG_ERROR(Render_Vulkan,
                  "PA_SU_SC_MODE_CNTL.VTX_WINDOW_OFFSET_ENABLE support is not yet implemented.");
    }

    const auto& vp_ctl = regs.viewport_control;
    for (u32 i = 0; i < AmdGpu::NUM_VIEWPORTS; i++) {
        const auto& vp = regs.viewports[i];
        const auto& vp_d = regs.viewport_depths[i];
        if (vp.xscale == 0) {
            continue;
        }

        const auto zoffset = vp_ctl.zoffset_enable ? vp.zoffset : 0.f;
        const auto zscale = vp_ctl.zscale_enable ? vp.zscale : 1.f;

        vk::Viewport viewport{};

        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_pipeline_graphics.c#L688-689
        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_cmd_buffer.c#L3103-3109
        // When the clip space is ranged [-1...1], the zoffset is centered.
        // By reversing the above viewport calculations, we get the following:
        if (regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW) {
            viewport.minDepth = zoffset - zscale;
            viewport.maxDepth = zoffset + zscale;
        } else {
            viewport.minDepth = zoffset;
            viewport.maxDepth = zoffset + zscale;
        }

        if (!instance.IsDepthRangeUnrestrictedSupported()) {
            // Unrestricted depth range not supported by device. Restrict to valid range.
            viewport.minDepth = std::max(viewport.minDepth, 0.f);
            viewport.maxDepth = std::min(viewport.maxDepth, 1.f);
        }

        if (regs.IsClipDisabled()) {
            // In case if clipping is disabled we patch the shader to convert vertex position
            // from screen space coordinates to NDC by defining a render space as full hardware
            // window range [0..16383, 0..16383] and setting the viewport to its size.
            viewport.x = 0.f;
            viewport.y = 0.f;
            viewport.width = float(std::min<u32>(instance.GetMaxViewportWidth(), 16_KB));
            viewport.height = float(std::min<u32>(instance.GetMaxViewportHeight(), 16_KB));
        } else {
            const auto xoffset = vp_ctl.xoffset_enable ? vp.xoffset : 0.f;
            const auto xscale = vp_ctl.xscale_enable ? vp.xscale : 1.f;
            const auto yoffset = vp_ctl.yoffset_enable ? vp.yoffset : 0.f;
            const auto yscale = vp_ctl.yscale_enable ? vp.yscale : 1.f;

            viewport.x = xoffset - xscale;
            viewport.y = yoffset - yscale;
            viewport.width = xscale * 2.0f;
            viewport.height = yscale * 2.0f;
        }

        viewports.push_back(viewport);

        auto vp_scsr = scsr;
        if (regs.mode_control.vport_scissor_enable) {
            vp_scsr.top_left_x =
                std::max(vp_scsr.top_left_x, s16(regs.viewport_scissors[i].top_left_x));
            vp_scsr.top_left_y =
                std::max(vp_scsr.top_left_y, s16(regs.viewport_scissors[i].top_left_y));
            vp_scsr.bottom_right_x = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_x),
                                              regs.viewport_scissors[i].bottom_right_x);
            vp_scsr.bottom_right_y = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_y),
                                              regs.viewport_scissors[i].bottom_right_y);
        }
        scissors.push_back({
            .offset = {vp_scsr.top_left_x, vp_scsr.top_left_y},
            .extent = {vp_scsr.GetWidth(), vp_scsr.GetHeight()},
        });
    }

    if (viewports.empty()) {
        // Vulkan requires providing at least one viewport.
        constexpr vk::Viewport empty_viewport = {
            .x = -1.0f,
            .y = -1.0f,
            .width = 1.0f,
            .height = 1.0f,
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        constexpr vk::Rect2D empty_scissor = {
            .offset = {0, 0},
            .extent = {1, 1},
        };
        viewports.push_back(empty_viewport);
        scissors.push_back(empty_scissor);
    }

    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetViewports(viewports);
    dynamic_state.SetScissors(scissors);
}

void Rasterizer::UpdateDepthStencilState() const {
    const auto& regs = liverpool->regs;
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto depth_test_enabled =
        regs.depth_control.depth_enable && regs.depth_buffer.DepthValid();
    dynamic_state.SetDepthTestEnabled(depth_test_enabled);
    if (depth_test_enabled) {
        dynamic_state.SetDepthWriteEnabled(regs.depth_control.depth_write_enable &&
                                           !regs.depth_render_control.depth_clear_enable);
        // Test switch (Farpoint: Ctrl+Shift+E): a draw that must match the depth already
        // there exactly ("equal", as a colour pass after a depth-only pass does) is let through
        // if it is as near or nearer, by the direction the last depth-writing draw compared in.
        // Shows whether pixels are lost to the two passes computing slightly different depths.
        static AmdGpu::CompareFunc writing_func = AmdGpu::CompareFunc::GreaterEqual;
        AmdGpu::CompareFunc func = regs.depth_control.depth_func;
        if (regs.depth_control.depth_write_enable &&
            (func == AmdGpu::CompareFunc::Less || func == AmdGpu::CompareFunc::LessEqual ||
             func == AmdGpu::CompareFunc::Greater || func == AmdGpu::CompareFunc::GreaterEqual)) {
            writing_func = func;
        }
        if (func == AmdGpu::CompareFunc::Equal &&
            Common::g_relax_depth_equal.load(std::memory_order_relaxed)) {
            func = writing_func == AmdGpu::CompareFunc::Less ||
                           writing_func == AmdGpu::CompareFunc::LessEqual
                       ? AmdGpu::CompareFunc::LessEqual
                       : AmdGpu::CompareFunc::GreaterEqual;
        }
        dynamic_state.SetDepthCompareOp(LiverpoolToVK::CompareOp(func));
    }

    const auto depth_bounds_test_enabled = regs.depth_control.depth_bounds_enable;
    dynamic_state.SetDepthBoundsTestEnabled(depth_bounds_test_enabled);
    if (depth_bounds_test_enabled) {
        dynamic_state.SetDepthBounds(regs.depth_bounds_min, regs.depth_bounds_max);
    }

    const auto depth_bias_enabled = regs.polygon_control.NeedsBias();
    dynamic_state.SetDepthBiasEnabled(depth_bias_enabled);
    if (depth_bias_enabled) {
        const bool front = regs.polygon_control.enable_polygon_offset_front;
        dynamic_state.SetDepthBias(
            front ? regs.poly_offset.front_offset : regs.poly_offset.back_offset,
            regs.poly_offset.depth_bias,
            (front ? regs.poly_offset.front_scale : regs.poly_offset.back_scale) / 16.f);
    }

    const auto stencil_test_enabled =
        regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid();
    dynamic_state.SetStencilTestEnabled(stencil_test_enabled);
    if (stencil_test_enabled) {
        const StencilOps front_ops{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_front),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_front),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_front),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_ref_func),
        };
        const StencilOps back_ops = regs.depth_control.backface_enable ? StencilOps{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_back),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_back),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_back),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_bf_func),
        } : front_ops;
        dynamic_state.SetStencilOps(front_ops, back_ops);

        const bool stencil_clear = regs.depth_render_control.stencil_clear_enable;
        const auto front = regs.stencil_ref_front;
        const auto back =
            regs.depth_control.backface_enable ? regs.stencil_ref_back : regs.stencil_ref_front;
        // GCN REPLACE_OP writes DB_STENCILREFMASK.STENCILOPVAL, so a face whose stencil ops
        // include ReplaceOp takes its Vulkan reference from op_val.
        const auto& sc = regs.stencil_control;
        const auto uses_op_val = [](AmdGpu::StencilFunc fail, AmdGpu::StencilFunc zpass,
                                    AmdGpu::StencilFunc zfail) {
            return fail == AmdGpu::StencilFunc::ReplaceOp ||
                   zpass == AmdGpu::StencilFunc::ReplaceOp ||
                   zfail == AmdGpu::StencilFunc::ReplaceOp;
        };
        const bool front_op =
            uses_op_val(sc.stencil_fail_front, sc.stencil_zpass_front, sc.stencil_zfail_front);
        const bool back_op =
            regs.depth_control.backface_enable
                ? uses_op_val(sc.stencil_fail_back, sc.stencil_zpass_back, sc.stencil_zfail_back)
                : front_op;
        const auto ref_conflict = [](AmdGpu::CompareFunc func, const AmdGpu::StencilRefMask& ref) {
            return func != AmdGpu::CompareFunc::Always && func != AmdGpu::CompareFunc::Never &&
                   ref.stencil_test_val != ref.stencil_op_val;
        };
        if ((front_op && ref_conflict(regs.depth_control.stencil_ref_func, front)) ||
            (back_op && regs.depth_control.backface_enable &&
             ref_conflict(regs.depth_control.stencil_bf_func, back))) {
            LOG_WARNING(Render_Vulkan, "Stencil test requires test_val while ReplaceOp requires "
                                       "op_val; the stencil test will use op_val");
        }
        dynamic_state.SetStencilReferences(front_op ? front.stencil_op_val : front.stencil_test_val,
                                           back_op ? back.stencil_op_val : back.stencil_test_val);
        dynamic_state.SetStencilWriteMasks(!stencil_clear ? front.stencil_write_mask : 0U,
                                           !stencil_clear ? back.stencil_write_mask : 0U);
        dynamic_state.SetStencilCompareMasks(front.stencil_mask, back.stencil_mask);
    }
}

void Rasterizer::UpdatePrimitiveState(const bool is_indexed) const {
    const auto& regs = liverpool->regs;
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto is_list_topology = [](const AmdGpu::PrimitiveType type) {
        const auto topology = LiverpoolToVK::PrimitiveType(type);
        return topology == vk::PrimitiveTopology::ePointList ||
               topology == vk::PrimitiveTopology::eLineList ||
               topology == vk::PrimitiveTopology::eTriangleList ||
               topology == vk::PrimitiveTopology::eLineListWithAdjacency ||
               topology == vk::PrimitiveTopology::eTriangleListWithAdjacency;
    };
    const auto is_patch_list_topology = [](const AmdGpu::PrimitiveType type) {
        // Quad and rect lists are emulated using tessellation.
        return type == AmdGpu::PrimitiveType::PatchPrimitive ||
               type == AmdGpu::PrimitiveType::QuadList || type == AmdGpu::PrimitiveType::RectList;
    };

    const auto prim_restart =
        (regs.enable_primitive_restart & 1) != 0 &&
        (instance.IsListRestartSupported() || !is_list_topology(regs.primitive_type)) &&
        (instance.IsPatchListRestartSupported() || !is_patch_list_topology(regs.primitive_type));
    ASSERT_MSG(!is_indexed || !prim_restart || regs.primitive_restart_index == 0xFFFF ||
                   regs.primitive_restart_index == 0xFFFFFFFF,
               "Primitive restart index other than -1 is not supported yet");

    const auto cull_mode = LiverpoolToVK::IsPrimitiveCulled(regs.primitive_type)
                               ? LiverpoolToVK::CullMode(regs.polygon_control.CullingMode())
                               : vk::CullModeFlagBits::eNone;
    const auto front_face = LiverpoolToVK::FrontFace(regs.polygon_control.front_face);

    dynamic_state.SetPrimitiveRestartEnabled(prim_restart);
    dynamic_state.SetRasterizerDiscardEnabled(regs.clipper_control.dx_rasterization_kill);
    dynamic_state.SetCullMode(cull_mode);
    dynamic_state.SetFrontFace(front_face);
}

void Rasterizer::UpdateRasterizationState() const {
    const auto& regs = liverpool->regs;
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetLineWidth(regs.line_control.Width());
}

void Rasterizer::UpdateColorBlendingState(const GraphicsPipeline* pipeline) const {
    const auto& regs = liverpool->regs;
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetBlendConstants(regs.blend_constants);
    dynamic_state.SetColorWriteMasks(pipeline->GetGraphicsKey().write_masks);
    dynamic_state.SetAttachmentFeedbackLoopEnabled(attachment_feedback_loop);
}

void Rasterizer::ScopeMarkerBegin(const std::string_view& str, bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopeMarkerEnd(bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.endDebugUtilsLabelEXT();
}

void Rasterizer::ScopedMarkerInsert(const std::string_view& str, bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                         bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
        .color = std::array<f32, 4>(
            {(f32)((color >> 16) & 0xff) / 255.0f, (f32)((color >> 8) & 0xff) / 255.0f,
             (f32)(color & 0xff) / 255.0f, (f32)((color >> 24) & 0xff) / 255.0f})});
}

std::thread::id Rasterizer::GetGpuCommandProcessorThread() {
    return liverpool->GetGpuCommandProcessorThread();
}

#ifdef __linux__
u32 Rasterizer::GetGpuCommandProcessorThreadId() {
    return liverpool->GetGpuCommandProcessorThreadId();
}
#endif

} // namespace Vulkan
