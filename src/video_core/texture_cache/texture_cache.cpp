// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <bit>
#include <limits>
#include <mutex>
#include <vector>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string_view>
#include <tuple>
#include <chrono>
#include <filesystem>
#include <fstream>
#ifdef _WIN32
#include <windows.h>
#endif
#include <xxhash.h>

#include "common/farpoint_probe.h"
#include "common/slow_operation.h"
#include "common/assert.h"
#include "common/debug.h"
#include "common/div_ceil.h"
#include "common/hash.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/host_compatibility.h"
#include "video_core/texture_cache/texture_cache.h"
#include "video_core/texture_cache/tile_manager.h"

namespace Common {
// Farpoint, Ctrl+Shift+L: textures read at their largest copy only, to tell whether a fault
// lives in the smaller copies a texture carries for distance.
std::atomic<int> g_full_size_textures{0}; // 0 off; 1 largest copy only; 2 no bias only;
                                          // 3 16x anisotropic filtering everywhere
// Farpoint, DLSS upscaling: added to the level bias of the samplers with anisotropic filtering
// (the game's world and lightmap textures), log2(render width / output width), so textures keep
// the detail of the output size while the scene is drawn smaller.
std::atomic<float> g_upscale_lod_bias{0.0f};
// Ctrl+Shift+V: one class of textures is shown at its largest level only (see FindTexture).
std::atomic<int> g_top_level_class{0};
// Ctrl+Shift+X: write out the textures the next two seconds of draws read.
std::atomic<u32> g_texture_capture_requests{0};
// Ctrl+Shift+U: every texture is read again from the title's memory the next time it is used.
std::atomic<u32> g_texture_refresh_requests{0};
// Farpoint (the green world): addresses of layered images with levels that draws or dispatches
// wrote (filled in vk_rasterizer.cpp). A texture capture also writes these images out as the
// graphics card holds them, sampled or not, so the scratch cubes of a sky capture can be read.
std::mutex g_probe_written_mutex;
std::set<VAddr> g_probe_written;
} // namespace Common

namespace VideoCore {

static constexpr u32 MAX_IMAGES = std::numeric_limits<u16>::max();
static constexpr u32 MAX_IMAGE_VIEWS = std::numeric_limits<u16>::max();
static constexpr u32 MAX_SAMPLERS = std::numeric_limits<u16>::max();

namespace {
// The GPU-side memory copies the title asks for (Farpoint moves a texture's smaller levels to
// its replacement this way), kept so that a texture capture can list the recent ones.
struct GpuCopyNote {
    u64 ms;
    VAddr dst;
    VAddr src;
    u64 bytes;
    u32 detail;
};
std::mutex g_gpu_copy_mutex;
std::vector<GpuCopyNote> g_gpu_copies;
size_t g_gpu_copy_next = 0;
constexpr size_t MaxGpuCopies = 1 << 18;
} // namespace

void NoteGpuCopy(VAddr dst, VAddr src, u64 bytes, u32 detail) {
#ifdef _WIN32
    const GpuCopyNote note{GetTickCount64(), dst, src, bytes, detail};
    std::scoped_lock lock{g_gpu_copy_mutex};
    if (g_gpu_copies.size() < MaxGpuCopies) {
        g_gpu_copies.push_back(note);
    } else {
        g_gpu_copies[g_gpu_copy_next] = note;
        g_gpu_copy_next = (g_gpu_copy_next + 1) % MaxGpuCopies;
    }
#endif
}

// The folder of the texture capture in progress, and a count of captures started (GPU thread).
static std::filesystem::path g_capture_directory;
static u32 g_capture_serial = 0;

/// Returns where the texture was written (without extension), or nothing when it was not.
static std::filesystem::path CaptureSampledTexture(const Image& image, const ImageViewInfo& view,
                                                   BufferCache& buffer_cache) {
#ifdef _WIN32
    // Asked for with Ctrl+Shift+X in Farpoint, or (with SHADPS4_TEXTURE_SOURCE_CAPTURE set) by
    // creating the file user/capture-texture-sources. For two seconds every texture with
    // smaller copies that a draw reads is written out as the title's memory holds it, with a
    // text file describing it, so that its copies can be compared with one another.
    static const bool by_file = std::getenv("SHADPS4_TEXTURE_SOURCE_CAPTURE") != nullptr;
    static u32 requests_seen = 0;
    static std::chrono::steady_clock::time_point next_poll{}, deadline{};
    static std::filesystem::path directory;
    static std::set<std::tuple<VAddr, u32, u32>> seen;
    static u64 total_bytes = 0;
    const auto now = std::chrono::steady_clock::now();
    const u32 requests = Common::g_texture_capture_requests.load(std::memory_order_relaxed);
    bool start = requests != requests_seen;
    requests_seen = requests;
    if (by_file && now >= next_poll) {
        next_poll = now + std::chrono::seconds(1);
        std::error_code ec;
        start |= std::filesystem::remove("user/capture-texture-sources", ec);
    }
    if (start) {
        std::error_code ec;
        directory = std::filesystem::path("user/captures") /
                    fmt::format("texture-sources-{}", GetTickCount64());
        std::filesystem::create_directories(directory, ec);
        if (ec) {
            LOG_WARNING(Render_Vulkan, "Texture source capture: cannot make {}",
                        directory.string());
            return {};
        }
        seen.clear();
        total_bytes = 0;
        deadline = now + std::chrono::seconds(2);
        LOG_INFO(Render_Vulkan, "Texture source capture: {}", directory.string());
        g_capture_directory = directory;
        ++g_capture_serial;
        // Oldest first. Copies: detail bit 0 = copied on the GPU side (else in memory), bit 1 =
        // the source was GPU-written, bit 2 = the destination was, bit 3 = a texture sits at
        // the source. Other events: 16 = range unmapped, 32 = range filled, 64 = GPU-written
        // data of a range copied back to memory.
        std::scoped_lock lock{g_gpu_copy_mutex};
        std::ofstream copies(directory / "gpu-copies.txt");
        copies << fmt::format("now={} count={}\n", GetTickCount64(), g_gpu_copies.size());
        for (size_t i = 0; i < g_gpu_copies.size(); ++i) {
            const auto& note = g_gpu_copies[(g_gpu_copy_next + i) % g_gpu_copies.size()];
            copies << fmt::format("{} dst={:x} src={:x} bytes={} detail={}\n", note.ms, note.dst,
                                  note.src, note.bytes, note.detail);
        }
    }
    const auto& info = image.info;
    if (now >= deadline || seen.size() >= 1024 || info.guest_size == 0 ||
        info.guest_size > 96_MB || info.resources.levels < 2) {
        return {};
    }
    const auto key = std::make_tuple(info.guest_address, info.guest_size,
                                     static_cast<u32>(info.pixel_format));
    if (total_bytes + 2 * u64(info.guest_size) > 3072_MB || !seen.insert(key).second) {
        return {};
    }
    // Where the GPU side holds newer data than memory (a GPU copy landed there), an upload
    // reads that instead: bring it to memory first, so that the file shows what an upload sees.
    u32 gpu_written_mips = 0;
    for (u32 m = 0; m < info.resources.levels; ++m) {
        const auto& mip = info.mips_layout[m];
        if (mip.size != 0 &&
            buffer_cache.IsRegionGpuModified(info.guest_address + mip.offset, mip.size)) {
            gpu_written_mips |= 1u << m;
        }
    }
    const bool gpu_written = buffer_cache.IsRegionGpuModified(info.guest_address, info.guest_size);
    if (gpu_written) {
        buffer_cache.ReadMemory(info.guest_address, info.guest_size, false, true);
    }
    // The same read an upload makes: pages the title has not mapped come back as zeros.
    std::vector<u8> bytes(info.guest_size);
    Core::Memory::Instance()->CopySparseMemory(info.guest_address, bytes.data(), bytes.size());
    total_bytes += 2 * bytes.size();
    const auto stem =
        fmt::format("{:x}_{}", info.guest_address, static_cast<u32>(info.pixel_format));
    std::ofstream data(directory / (stem + ".bin"), std::ios::binary);
    data.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    std::ofstream meta(directory / (stem + ".txt"));
    meta << fmt::format(
        "format={} width={} height={} depth={} pitch={} bits={} levels={} layers={} tile={} "
        "bank={} alt={} block={} tiled={} micro_tiled_mips={} flags={:#x} size={}\n",
        vk::to_string(info.pixel_format), info.size.width, info.size.height, info.size.depth,
        info.pitch, info.num_bits, info.resources.levels, info.resources.layers,
        static_cast<u32>(info.tile_mode), info.bank_swizzle, info.alt_tile,
        u32(info.props.is_block), u32(info.props.is_tiled), info.micro_tiled_mips,
        static_cast<u32>(image.flags), info.guest_size);
    meta << fmt::format("view base_level={} levels={} base_layer={} layers={} min_lod={} "
                        "gpu_written={} gpu_written_mips={:#x}\n",
                        view.range.base.level, view.range.extent.levels, view.range.base.layer,
                        view.range.extent.layers, view.min_lod, u32(gpu_written),
                        gpu_written_mips);
    for (u32 m = 0; m < info.resources.levels; ++m) {
        const auto& mip = info.mips_layout[m];
        meta << fmt::format("mip={} offset={} size={} pitch={} height={}\n", m, mip.offset,
                            mip.size, mip.pitch, mip.height);
    }
    if (seen.size() == 1024) {
        LOG_INFO(Render_Vulkan, "Texture source capture: 1024 textures reached, {} MiB",
                 total_bytes >> 20);
    }
    return directory / stem;
#else
    return {};
#endif
}

TextureCache::TextureCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                           Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                           BufferCache& buffer_cache_, PageManager& tracker_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, liverpool{liverpool_},
      buffer_cache{buffer_cache_}, tracker{tracker_}, slot_images{MAX_IMAGES},
      slot_image_views{MAX_IMAGE_VIEWS}, slot_samplers{MAX_SAMPLERS},
      blit_helper{instance, scheduler},
      tile_manager{instance, scheduler, runtime, buffer_cache.GetStreamBuffer()},
      readback_linear_images{EmulatorSettings.IsReadbackLinearImagesEnabled()} {

    u32 max_samplers = instance.GetMaxSamplerAllocationCount();
    trigger_gc_samplers = max_samplers * 3 / 4;
    pressure_gc_samplers = max_samplers * 7 / 8;
    critical_gc_samplers = max_samplers * 15 / 16;

    // Set up garbage collection parameters.
    if (!instance.CanReportMemoryUsage()) {
        trigger_gc_memory = 0;
        pressure_gc_memory = DEFAULT_PRESSURE_GC_MEMORY;
        critical_gc_memory = DEFAULT_CRITICAL_GC_MEMORY;
        return;
    }

    const s64 device_local_memory = static_cast<s64>(instance.GetTotalMemoryBudget());
    const s64 min_spacing_expected = device_local_memory - 1_GB;
    const s64 min_spacing_critical = device_local_memory - 512_MB;
    const s64 mem_threshold = std::min<s64>(device_local_memory, TARGET_GC_THRESHOLD);
    const s64 min_vacancy_expected = (6 * mem_threshold) / 10;
    const s64 min_vacancy_critical = (2 * mem_threshold) / 10;
    const s64 min_pressure_floor =
        std::clamp<s64>(device_local_memory / 4, 256_MB, DEFAULT_PRESSURE_GC_MEMORY);
    const s64 min_critical_floor =
        std::clamp<s64>(device_local_memory / 2, 512_MB, DEFAULT_CRITICAL_GC_MEMORY);
    pressure_gc_memory = static_cast<u64>(
        std::max<s64>(std::min(device_local_memory - min_vacancy_expected, min_spacing_expected),
                      min_pressure_floor));
    critical_gc_memory = static_cast<u64>(
        std::max<s64>(std::min(device_local_memory - min_vacancy_critical, min_spacing_critical),
                      min_critical_floor));
    trigger_gc_memory = static_cast<u64>((device_local_memory - mem_threshold) / 2);
}

TextureCache::~TextureCache() = default;

void TextureCache::ProcessDownloadImages() {
    std::unique_lock lk{download_images_mutex};
    if (download_images.empty()) {
        return;
    }
    static const bool batch = [] {
        const char* value = std::getenv("SHADPS4_BATCH_READBACKS");
        return value == nullptr || value[0] != '0';
    }();
    static const bool timing = std::getenv("SHADPS4_GPU_WAIT_TIMING") != nullptr;
    // Single-pixel render targets (Farpoint reads one back every frame: a 1x1 64-bit target).
    // SHADPS4_PIXEL_READBACKS chooses what happens to them:
    //   wait  - copied back while the GPU thread waits for the GPU (the original behaviour)
    //   async - copied back without waiting; lands on the scheduler's priority thread later
    //           (tested 4 Dec: picture washed out and the headset stuttered, so not usable)
    //   skip  - not copied back at all (tested 4 Dec: the same; something reads the copy)
    //   gpu   - not copied back; buffers that read its memory get it copied in on the GPU
    //           (the 4 Dec read watch saw no CPU access: the reader is a draw's read-only
    //           buffer, filled from guest memory by BufferCache::ObtainBuffer)
    //           (tested 4 Dec, patches 08-10: the image is freed and re-created between
    //           being rendered and being read, so most reads find nothing to copy from)
    // 4 Dec, patches 12-13: nothing reads the copy (no CPU access through any mapping, no RAM
    // upload covers it). The waiting copy only mattered because its GPU wait made the next
    // end-of-pipe fence honest; liverpool.cpp now does that itself (SHADPS4_HONEST_EOP).
    // (tested 4 Dec, patch 14: still washed out, so it is not the end-of-pipe fence either)
    //   finish  - not copied, but the GPU thread still waits for the GPU at this point
    //   nowrite - copied and waited for, but the copy is never written to guest memory
    //           (both tested 4 Dec: washed out, so the written data matters)
    //   repeat  - the first copies of each target are made as usual; a target that keeps
    //             being read back (Farpoint: one, every frame) is no longer copied, unless the
    //             emulator is seen uploading its memory for the GPU. The 4 Dec traces showed
    //             that the data that matters belongs to 1x1 targets read back once at load
    //             (their memory is uploaded later); the per-frame one is never uploaded.
    // Defaults to repeat.
    enum class PixelReadback { Wait, Async, Skip, Gpu, Finish, NoWrite, Repeat };
    static const PixelReadback pixel_mode = [] {
        const char* value = std::getenv("SHADPS4_PIXEL_READBACKS");
        const std::string_view mode = value != nullptr ? value : "repeat";
        const PixelReadback result = mode == "async"     ? PixelReadback::Async
                                     : mode == "skip"    ? PixelReadback::Skip
                                     : mode == "gpu"     ? PixelReadback::Gpu
                                     : mode == "finish"  ? PixelReadback::Finish
                                     : mode == "nowrite" ? PixelReadback::NoWrite
                                     : mode == "wait"    ? PixelReadback::Wait
                                                         : PixelReadback::Repeat;
        static constexpr const char* Names[] = {"wait",   "async",   "skip",  "gpu",
                                                "finish", "nowrite", "repeat"};
        LOG_INFO(Render_Vulkan, "Single-pixel render target readbacks: {}",
                 Names[static_cast<int>(result)]);
        return result;
    }();
    bool pixel_finish = false;
    const auto start = std::chrono::steady_clock::now();
    SmallVector<Common::UniqueFunction<void>, 8> completions;
    u64 bytes = 0;
    u64 images = 0;
    u64 single_pixels = 0;
    const bool grouped = batch && download_images.size() > 1;
    for (const ImageId image_id : download_images) {
        {
            const Image& image = slot_images[image_id];
            const auto& info = image.info;
            if (image.usage.render_target && info.size.width == 1 && info.size.height == 1 &&
                watched_pixels.size() < 16 &&
                std::ranges::find(watched_pixels, info.guest_address) == watched_pixels.end()) {
                watched_pixels.push_back(info.guest_address);
                Common::FarpointProbe::AddPixelAddress(info.guest_address);
            }
        }
        if (pixel_mode != PixelReadback::Wait) {
            const Image& image = slot_images[image_id];
            const auto& info = image.info;
            if (image.usage.render_target && !info.props.is_block && info.size.width == 1 &&
                info.size.height == 1 && info.size.depth == 1 && info.resources.layers == 1) {
                if (pixel_mode == PixelReadback::Repeat) {
                    constexpr u32 CopiesKept = 8;
                    u32& copies = pixel_copies[info.guest_address];
                    const bool needed =
                        Common::FarpointProbe::PixelNeeded(info.guest_address);
                    if (copies < CopiesKept || needed) {
                        ++copies;
                        if (copies == CopiesKept && !needed) {
                            LOG_INFO(Render_Vulkan,
                                     "Single-pixel render target {:#x} is read back over and "
                                     "over; no longer copied back unless its memory is used",
                                     info.guest_address);
                        }
                        goto normal_copy; // the usual waiting copy below
                    } else {
                        if (True(image.flags & ImageFlagBits::GpuModified)) {
                            Common::FarpointProbe::AddAsyncImageReadback(info.guest_address,
                                                                         info.num_bits);
                        }
                        continue;
                    }
                }
                if (pixel_mode == PixelReadback::Finish) {
                    pixel_finish |= True(image.flags & ImageFlagBits::GpuModified);
                    Common::FarpointProbe::AddAsyncImageReadback(info.guest_address,
                                                                 info.num_bits);
                    continue;
                }
                if (pixel_mode == PixelReadback::NoWrite) {
                    if (auto complete = QueueImageDownload(image_id, false, bytes)) {
                        // the copy is made and waited for, then thrown away
                        pixel_finish = true;
                        Common::FarpointProbe::AddAsyncImageReadback(info.guest_address,
                                                                     info.num_bits);
                    }
                    continue;
                }
                if (pixel_mode == PixelReadback::Skip || pixel_mode == PixelReadback::Gpu) {
                    const u32 pixel_bytes = info.num_bits / 8;
                    if (pixel_mode == PixelReadback::Gpu) {
                        auto it = std::ranges::find(gpu_pixels, info.guest_address,
                                                    &GpuPixel::address);
                        if (it != gpu_pixels.end()) {
                            it->bytes = pixel_bytes;
                            it->image_id = image_id;
                        } else if (gpu_pixels.size() < 16) {
                            gpu_pixels.push_back({info.guest_address, pixel_bytes, image_id});
                            LOG_INFO(Render_Vulkan,
                                     "Single-pixel render target {:#x} ({} bytes, {} in memory, "
                                     "tiled {}) stays on the GPU",
                                     info.guest_address, pixel_bytes, info.guest_size,
                                     bool(info.props.is_tiled));
                        }
                    }
                    if (True(image.flags & ImageFlagBits::GpuModified)) {
                        Common::FarpointProbe::AddAsyncImageReadback(info.guest_address,
                                                                     info.num_bits);
                    }
                    continue;
                }
                auto complete = QueueImageDownload(image_id, true, bytes);
                if (complete) {
                    Common::FarpointProbe::AddAsyncImageReadback(info.guest_address,
                                                                 info.num_bits);
                    scheduler.DeferPriorityOperation(std::move(complete));
                }
                continue;
            }
        }
    normal_copy:
        auto complete = QueueImageDownload(image_id, grouped, bytes);
        if (!complete) {
            continue;
        }
        ++images;
        {
            const Image& probe_image = slot_images[image_id];
            Common::FarpointProbe::AddImageReadback(
                probe_image.info.guest_address, probe_image.info.size.width,
                probe_image.info.size.height, probe_image.info.num_bits,
                !probe_image.usage.render_target);
        }
        const auto& size = slot_images[image_id].info.size;
        single_pixels += size.width == 1 && size.height == 1 && size.depth == 1;
        if (grouped) {
            completions.push_back(std::move(complete));
        } else {
            scheduler.Finish();
            complete();
        }
    }
    if (!completions.empty()) {
        scheduler.Finish();
        for (auto& complete : completions) {
            complete();
        }
    }
    if (pixel_finish) {
        const auto finish_start = std::chrono::steady_clock::now();
        scheduler.Finish();
        Common::FarpointProbe::AddWait(Common::FarpointProbe::Wait::ImageReadback, finish_start);
    }
    download_images.clear();
    if (images != 0) {
        Common::FarpointProbe::AddWait(Common::FarpointProbe::Wait::ImageReadback, start);
    }
    if (timing && images != 0) {
        static auto report_start = start;
        static u64 batches = 0, total_images = 0, total_bytes = 0, total_single_pixels = 0;
        static u64 saved_waits = 0;
        static double total_ms = 0.0, max_ms = 0.0;
        const auto end = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double, std::milli>(end - start).count();
        ++batches;
        total_images += images;
        total_bytes += bytes;
        total_single_pixels += single_pixels;
        saved_waits += grouped ? images - 1 : 0;
        total_ms += elapsed;
        max_ms = std::max(max_ms, elapsed);
        if (end - report_start >= std::chrono::seconds{10}) {
            LOG_INFO(Render_Vulkan,
                     "Readback batches: {} batches, {} images ({} single-pixel), {} bytes, "
                     "{} waits avoided, {:.2f}ms total, {:.2f}ms max; batching {}",
                     batches, total_images, total_single_pixels, total_bytes, saved_waits,
                     total_ms, max_ms, batch);
            report_start = end;
            batches = total_images = total_bytes = total_single_pixels = saved_waits = 0;
            total_ms = max_ms = 0.0;
        }
    }
}

void TextureCache::DownloadImageMemory(ImageId image_id, bool sync) {
    u64 bytes = 0;
    auto complete = QueueImageDownload(image_id, !sync, bytes);
    if (!complete) {
        return;
    }
    if (sync) {
        scheduler.Finish();
        complete();
    } else {
        scheduler.DeferPriorityOperation(std::move(complete));
    }
}

Common::UniqueFunction<void> TextureCache::QueueImageDownload(ImageId image_id, bool deferred,
                                                             u64& bytes) {
    Image& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::GpuModified)) {
        return {};
    }
    const bool single_pixel = !image.info.props.is_block && image.info.size.width == 1 &&
                              image.info.size.height == 1 && image.info.size.depth == 1 &&
                              image.info.resources.layers == 1;
    const u32 download_size = single_pixel
                                  ? image.info.num_bits / 8
                                  : image.info.pitch * image.info.size.height * image.info.size.depth *
                                        image.info.resources.layers * (image.info.num_bits / 8);
    ASSERT(download_size <= image.info.guest_size);
    const auto download =
        runtime.GetStagingPool().Request(download_size, MemoryType::HostCached, 16, deferred);
    const vk::BufferImageCopy image_download = {
        .bufferOffset = download.offset,
        .bufferRowLength = single_pixel ? 0u : image.info.pitch,
        .bufferImageHeight = single_pixel ? 0u : image.info.size.height,
        .imageSubresource =
            {
                .aspectMask = image.info.props.is_depth ? vk::ImageAspectFlagBits::eDepth
                                                        : vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
        .imageOffset = {0, 0, 0},
        .imageExtent = {image.info.size.width, image.info.size.height, image.info.size.depth},
    };
    runtime.DownloadImage(&image, download.buffer, std::span{&image_download, 1});
    bytes += download_size;
    return [this, device_addr = image.info.guest_address, download, download_size, deferred] {
        download.Invalidate();
        Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(device_addr),
                                                  download.mapped, download_size);
        if (deferred) {
            runtime.GetStagingPool().FreeDeferred(download);
        }
    };
}

void TextureCache::MarkAsMaybeDirty(ImageId image_id, Image& image) {
    if (image.hash == 0) {
        // Initialize hash
        const u8* addr = std::bit_cast<u8*>(image.info.guest_address);
        image.hash = XXH3_64bits(addr, image.info.guest_size);
    }
    image.flags |= ImageFlagBits::MaybeCpuDirty;
    UntrackImage(image_id);
}

void TextureCache::InvalidateMemory(VAddr addr, size_t size) {
    const auto pages_start = PageManager::GetPageAddr(addr);
    const auto pages_end = PageManager::GetNextPageAddr(addr + size - 1);

    SmallVector<ImageId, 8> image_ids;
    ForEachImageInRegion(pages_start, pages_end - pages_start,
                         [&](ImageId image_id, Image&) { image_ids.push_back(image_id); });

    for (const auto image_id : image_ids) {
        Image& image = slot_images[image_id];
        std::scoped_lock lk{image.mutex};

        const auto image_begin = image.info.guest_address;
        const auto image_end = image.info.guest_address + image.info.guest_size;
        if (image.Overlaps(addr, size)) {
            // Modified region overlaps image, so the image was definitely accessed by this fault.
            // Untrack the image, so that the range is unprotected and the guest can write freely.
            image.flags |= ImageFlagBits::CpuDirty;
            UntrackImage(image_id);
        } else if (pages_end < image_end) {
            // This page access may or may not modify the image.
            // We should not mark it as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            // Remove tracking from this page only.
            UntrackImageHead(image_id);
        } else if (image_begin < pages_start) {
            // This page access does not modify the image but the page should be untracked.
            // We should not mark this image as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            UntrackImageTail(image_id);
        } else {
            // Image begins and ends on this page so it can not receive any more invalidations.
            // We will check it's hash later to see if it really was modified.
            MarkAsMaybeDirty(image_id, image);
        }
    }
}

void TextureCache::InvalidateMemoryFromGPU(VAddr address, size_t max_size) {
    ForEachImageInRegion(address, max_size, [&](ImageId image_id, Image& image) {
        // Only consider images that match base address.
        // TODO: Maybe also consider subresources
        if (image.info.guest_address != address) {
            return;
        }
        // Ensure image is reuploaded when accessed again.
        image.flags |= ImageFlagBits::GpuDirty;
    });
}

void TextureCache::UnmapMemory(VAddr cpu_addr, size_t size) {
    const Common::SlowOperation timing{"TextureCache::UnmapMemory"};
    SmallVector<ImageId, 16> deleted_images;
    ForEachImageInRegion(cpu_addr, size, [&](ImageId id, Image&) { deleted_images.push_back(id); });
    for (const ImageId id : deleted_images) {
        // TODO: Download image data back to host.
        FreeImage(id);
    }
}

ImageId TextureCache::ResolveDepthOverlap(const ImageInfo& requested_info, BindingType binding,
                                          ImageId cache_image_id) {
    auto& cache_image = slot_images[cache_image_id];

    if (!cache_image.info.props.is_depth && !requested_info.props.is_depth) {
        return {};
    }

    const bool stencil_match =
        requested_info.props.has_stencil == cache_image.info.props.has_stencil;
    const bool bpp_match = requested_info.num_bits == cache_image.info.num_bits;

    // If an image in the cache has less slices we need to expand it
    bool recreate = cache_image.info.resources < requested_info.resources;

    switch (binding) {
    case BindingType::Texture:
        // The guest requires a depth sampled texture, but cache can offer only Rxf. Need to
        // recreate the image.
        recreate |= requested_info.props.is_depth && !cache_image.info.props.is_depth;
        break;
    case BindingType::Storage:
        // If the guest is going to use previously created depth as storage, the image needs to be
        // recreated. (TODO: Probably a case with linear rgba8 aliasing is legit)
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::RenderTarget:
        // Render target can have only Rxf format. If the cache contains only Dx[S8] we need to
        // re-create the image.
        ASSERT(!requested_info.props.is_depth);
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::DepthTarget:
        // The guest has requested previously allocated texture to be bound as a depth target.
        // In this case we need to convert Rx float to a Dx[S8] as requested
        recreate |= !cache_image.info.props.is_depth;

        // The guest is trying to bind a depth target and cache has it. Need to be sure that aspects
        // and bpp match
        recreate |= cache_image.info.props.is_depth && !(stencil_match && bpp_match);
        break;
    default:
        break;
    }

    if (recreate) {
        auto new_info = requested_info;
        new_info.resources = std::max(requested_info.resources, cache_image.info.resources);
        new_info.UpdateSize();
        const auto new_image_id = slot_images.Insert(instance, runtime, slot_image_views, new_info);
        RegisterImage(new_image_id);

        // Inherit image usage
        auto& new_image = slot_images[new_image_id];
        new_image.usage = cache_image.usage;
        if (new_info.num_samples == 1 &&
            (new_info.resources.layers > cache_image.info.resources.layers ||
             new_info.resources.levels > cache_image.info.resources.levels)) {
            RefreshImage(new_image);
        }
        new_image.flags &= ~ImageFlagBits::Dirty;
        // When creating a depth buffer through overlap resolution don't clear it on first use.
        new_image.info.meta_info.htile_clear_mask = 0;
        runtime.CopyColorAndDepth(&cache_image, &new_image);

        // Free the cache image.
        FreeImage(cache_image_id);
        return new_image_id;
    }

    // Will be handled by view
    return cache_image_id;
}

// Pieces drawn by the GPU that lie inside the image being looked up (a level or layer of it) but
// were met before any image existed to copy them into (GPU thread only). FindImage copies them in
// once the image exists, instead of leaving them out. Farpoint: a level of a cube or of a depth
// pyramid drawn into its own small image would otherwise stay apart; the larger image keeps old
// or cleared contents in that level (the green sky light: UE4's scratch clear 0, 10000, 0, 0),
// and later draws may keep landing in the small image. SHADPS4_OVERLAP_LEFT_OUT=1 restores
// leaving them out.
struct LeftOutPiece {
    ImageId id;
    u32 mip;
    u32 slice;
};
static std::vector<LeftOutPiece> g_left_out_pieces;

static bool LeaveOutPieces() {
    static const bool leave = [] {
        const char* value = std::getenv("SHADPS4_OVERLAP_LEFT_OUT");
        return value != nullptr && value[0] == '1';
    }();
    return leave;
}

std::tuple<ImageId, int, int> TextureCache::ResolveOverlap(const ImageInfo& image_info,
                                                           BindingType binding,
                                                           ImageId cache_image_id,
                                                           ImageId merged_image_id) {
    static constexpr u64 NUM_FRAMES_BEFORE_REMOVAL = 32;

    auto& cache_image = slot_images[cache_image_id];
    const bool safe_to_delete =
        scheduler.CurrentTick() - cache_image.tick_accessed_last > NUM_FRAMES_BEFORE_REMOVAL;

    // Equal address
    if (image_info.guest_address == cache_image.info.guest_address) {
        const u32 lhs_block_size = image_info.num_bits * image_info.num_samples;
        const u32 rhs_block_size = cache_image.info.num_bits * cache_image.info.num_samples;
        if (image_info.BlockDim() != cache_image.info.BlockDim() ||
            lhs_block_size != rhs_block_size) {
            // Very likely this kind of overlap is caused by allocation from a pool.
            if (safe_to_delete) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        if (const auto depth_image_id = ResolveDepthOverlap(image_info, binding, cache_image_id)) {
            return {depth_image_id, -1, -1};
        }

        // The cached image's contents are older than memory: the title has written this range
        // from the CPU since (a file read, for instance) and the cached image was not used after
        // that. Expanding it would copy those old contents over the freshly read data; for
        // levels the old image has, only memory is right. Farpoint: a pool address once used by
        // a GPU-drawn 128-bit target (256x256, one level) is reused for a BC3 1024x1024 texture,
        // and the expansion below put the old target's texels over the texture's largest level,
        // so it read as blank on the card while memory held the real image (sandstorm dust
        // drawn as dark specks). Treated like pool reuse instead: a new image is made from
        // memory. SHADPS4_EXPAND_STALE=1 restores the old behaviour.
        static const bool expand_stale = [] {
            const char* value = std::getenv("SHADPS4_EXPAND_STALE");
            return value != nullptr && value[0] == '1';
        }();
        // The cases below that copy the cached image into a new one (ExpandImage).
        const bool will_expand =
            (image_info.props.is_block && !cache_image.info.props.is_block) ||
            (image_info.guest_size == cache_image.info.guest_size &&
             (image_info.type == AmdGpu::ImageType::Color3D ||
              cache_image.info.type == AmdGpu::ImageType::Color3D)) ||
            (image_info.pixel_format == cache_image.info.pixel_format &&
             image_info.guest_size > cache_image.info.guest_size &&
             image_info.type == cache_image.info.type &&
             image_info.resources > cache_image.info.resources);
        if (!expand_stale && will_expand && True(cache_image.flags & ImageFlagBits::CpuDirty)) {
            static u32 logged = 0; // GPU thread only
            if (logged++ < 32) {
                LOG_INFO(Render_Vulkan,
                         "Image at {:#x}: cached {} {}x{} ({} levels, {} layers{}) changed in "
                         "memory since; not carried into the {} {}x{} ({} levels) asked for, new "
                         "image made from memory{}",
                         image_info.guest_address, vk::to_string(cache_image.info.pixel_format),
                         cache_image.info.size.width, cache_image.info.size.height,
                         cache_image.info.resources.levels, cache_image.info.resources.layers,
                         True(cache_image.flags & ImageFlagBits::GpuModified) ? ", drawn by the GPU"
                                                                              : "",
                         vk::to_string(image_info.pixel_format), image_info.size.width,
                         image_info.size.height, image_info.resources.levels,
                         safe_to_delete ? ", old one freed" : "");
            }
            if (safe_to_delete) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        // Compressed view of uncompressed image with same block size.
        if (image_info.props.is_block && !cache_image.info.props.is_block) {
            static u32 logged = 0; // GPU thread only
            if (logged++ < 32) {
                LOG_INFO(Render_Vulkan,
                         "Image at {:#x}: {} {}x{} ({} levels) asked for over cached {} {}x{} ({} "
                         "levels), flags {:#x}; the cached image is copied into its first {} "
                         "level(s)",
                         image_info.guest_address, vk::to_string(image_info.pixel_format),
                         image_info.size.width, image_info.size.height,
                         image_info.resources.levels, vk::to_string(cache_image.info.pixel_format),
                         cache_image.info.size.width, cache_image.info.size.height,
                         cache_image.info.resources.levels, u32(cache_image.flags),
                         std::min(image_info.resources.levels, cache_image.info.resources.levels));
            }
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        if (image_info.guest_size == cache_image.info.guest_size &&
            (image_info.type == AmdGpu::ImageType::Color3D ||
             cache_image.info.type == AmdGpu::ImageType::Color3D)) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        const bool pow2_padding_only =
            image_info.props.is_pow2 != cache_image.info.props.is_pow2 &&
            image_info.tile_mode == cache_image.info.tile_mode &&
            image_info.size == cache_image.info.size &&
            image_info.pitch == cache_image.info.pitch && image_info.resources.levels == 1 &&
            cache_image.info.resources.levels == 1 && image_info.resources.layers == 1 &&
            cache_image.info.resources.layers == 1;

        // More layers asked for than the cached image has (Farpoint: a cube render target for a
        // reflection or sky-light capture placed where a single-layer texture used to be). A
        // view of the old image cannot hold the other faces, so every face would be drawn into
        // layer 0 and the capture comes out wrong (the green world after some level changes).
        // Treated like pool reuse instead: a new image is made. Same format and larger is left
        // to the expansion below, which keeps the old content. SHADPS4_LAYER_OVERLAP_VIEW=1
        // restores the old behaviour.
        static const bool layer_view = [] {
            const char* value = std::getenv("SHADPS4_LAYER_OVERLAP_VIEW");
            return value != nullptr && value[0] == '1';
        }();
        const bool expandable = image_info.pixel_format == cache_image.info.pixel_format &&
                                image_info.type == cache_image.info.type &&
                                image_info.guest_size > cache_image.info.guest_size;
        if (!layer_view && image_info.resources.layers > cache_image.info.resources.layers &&
            image_info.type != AmdGpu::ImageType::Color3D &&
            cache_image.info.type != AmdGpu::ImageType::Color3D && !expandable) {
            static u32 logged = 0; // GPU thread only
            if (logged++ < 16) {
                LOG_INFO(Render_Vulkan,
                         "Image at {:#x}: {} layers asked for, {} cached ({} levels, {}); new "
                         "image made{}",
                         image_info.guest_address, image_info.resources.layers,
                         cache_image.info.resources.layers, cache_image.info.resources.levels,
                         vk::to_string(cache_image.info.pixel_format),
                         safe_to_delete ? ", old one freed" : "");
            }
            if (safe_to_delete) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        // Size and resources are less than or equal, use image view.
        if (image_info.pixel_format != cache_image.info.pixel_format ||
            image_info.guest_size <= cache_image.info.guest_size || pow2_padding_only) {
            auto result_id = merged_image_id ? merged_image_id : cache_image_id;
            const auto& result_image = slot_images[result_id];
            const bool is_compatible =
                IsVulkanFormatCompatible(result_image.info.pixel_format, image_info.pixel_format);
            return {is_compatible ? result_id : ImageId{}, -1, -1};
        }

        // Size and resources are greater, expand the image.
        if (image_info.type == cache_image.info.type &&
            image_info.resources > cache_image.info.resources) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        // Size is greater but resources are not, because the tiling mode is different.
        // Likely the address is reused for a image with a different tiling mode.
        if (image_info.tile_mode != cache_image.info.tile_mode) {
            if (safe_to_delete) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        // Enhanced debug logging for unreachable case
        // Calculate expected size based on format and dimensions
        u64 expected_size =
            (static_cast<u64>(image_info.size.width) * static_cast<u64>(image_info.size.height) *
             static_cast<u64>(image_info.size.depth) * static_cast<u64>(image_info.num_bits) / 8);
        LOG_ERROR(Render_Vulkan,
                  "Unresolvable image overlap with equal memory address:\n"
                  "=== OLD IMAGE (cached) ===\n"
                  "  Address:        {:#x}\n"
                  "  Size:           {:#x} bytes\n"
                  "  Format:         {}\n"
                  "  Type:           {}\n"
                  "  Width:          {}\n"
                  "  Height:         {}\n"
                  "  Depth:          {}\n"
                  "  Pitch:          {}\n"
                  "  Mip levels:     {}\n"
                  "  Array layers:   {}\n"
                  "  Samples:        {}\n"
                  "  Tile mode:      {:#x}\n"
                  "  Block size:     {} bits\n"
                  "  Is block-comp:  {}\n"
                  "  Guest size:     {:#x}\n"
                  "  Last accessed:  tick {}\n"
                  "  Safe to delete: {}\n"
                  "  isPow2:         {}\n"
                  "  Alt tile:       {}\n"
                  "\n"
                  "=== NEW IMAGE (requested) ===\n"
                  "  Address:        {:#x}\n"
                  "  Size:           {:#x} bytes\n"
                  "  Format:         {}\n"
                  "  Type:           {}\n"
                  "  Width:          {}\n"
                  "  Height:         {}\n"
                  "  Depth:          {}\n"
                  "  Pitch:          {}\n"
                  "  Mip levels:     {}\n"
                  "  Array layers:   {}\n"
                  "  Samples:        {}\n"
                  "  Tile mode:      {:#x}\n"
                  "  Block size:     {} bits\n"
                  "  Is block-comp:  {}\n"
                  "  Guest size:     {:#x}\n"
                  "  isPow2:         {}\n"
                  "  Alt tile:       {}\n"
                  "\n"
                  "=== COMPARISON ===\n"
                  "  Same format:           {}\n"
                  "  Same type:             {}\n"
                  "  Same tile mode:        {}\n"
                  "  Same block size:       {}\n"
                  "  Same BlockDim:         {}\n"
                  "  Same pitch:            {}\n"
                  "  Same pow2:             {}\n"
                  "  Same alt tile:         {}\n"
                  "  Old resources <= new:  {} (old: {}, new: {})\n"
                  "  Old size <= new size:  {}\n"
                  "  Expected size (calc):  {} bytes\n"
                  "  Size ratio (new/expected): {:.2f}x\n"
                  "  Size ratio (new/old):  {:.2f}x\n"
                  "  Old vs expected diff:  {} bytes ({:+.2f}%)\n"
                  "  New vs expected diff:  {} bytes ({:+.2f}%)\n"
                  "  Merged image ID:       {}\n"
                  "  Binding type:          {}\n"
                  "  Current tick:          {}\n"
                  "  Age (ticks since last access): {}",

                  // Old image details
                  cache_image.info.guest_address, cache_image.info.guest_size,
                  vk::to_string(cache_image.info.pixel_format),
                  static_cast<int>(cache_image.info.type), cache_image.info.size.width,
                  cache_image.info.size.height, cache_image.info.size.depth, cache_image.info.pitch,
                  cache_image.info.resources.levels, cache_image.info.resources.layers,
                  cache_image.info.num_samples, static_cast<u32>(cache_image.info.tile_mode),
                  cache_image.info.num_bits, +cache_image.info.props.is_block,
                  cache_image.info.guest_size, cache_image.tick_accessed_last, safe_to_delete,
                  bool(cache_image.info.props.is_pow2), cache_image.info.alt_tile,

                  // New image details
                  image_info.guest_address, image_info.guest_size,
                  vk::to_string(image_info.pixel_format), static_cast<int>(image_info.type),
                  image_info.size.width, image_info.size.height, image_info.size.depth,
                  image_info.pitch, image_info.resources.levels, image_info.resources.layers,
                  image_info.num_samples, static_cast<u32>(image_info.tile_mode),
                  image_info.num_bits, image_info.props.is_block, image_info.guest_size,
                  bool(image_info.props.is_pow2), image_info.alt_tile,

                  // Comparison
                  (image_info.pixel_format == cache_image.info.pixel_format),
                  (image_info.type == cache_image.info.type),
                  (image_info.tile_mode == cache_image.info.tile_mode),
                  (image_info.num_bits == cache_image.info.num_bits),
                  (image_info.BlockDim() == cache_image.info.BlockDim()),
                  (image_info.pitch == cache_image.info.pitch),
                  (image_info.props.is_pow2 == cache_image.info.props.is_pow2),
                  (image_info.alt_tile == cache_image.info.alt_tile),
                  (cache_image.info.resources <= image_info.resources),
                  cache_image.info.resources.levels, image_info.resources.levels,
                  (cache_image.info.guest_size <= image_info.guest_size), expected_size,

                  // Size ratios
                  static_cast<double>(image_info.guest_size) / expected_size,
                  static_cast<double>(image_info.guest_size) / cache_image.info.guest_size,

                  // Difference between actual and expected sizes with percentages
                  static_cast<s64>(cache_image.info.guest_size) - static_cast<s64>(expected_size),
                  (static_cast<double>(cache_image.info.guest_size) / expected_size - 1.0) * 100.0,

                  static_cast<s64>(image_info.guest_size) - static_cast<s64>(expected_size),
                  (static_cast<double>(image_info.guest_size) / expected_size - 1.0) * 100.0,

                  merged_image_id.index, static_cast<int>(binding), scheduler.CurrentTick(),
                  scheduler.CurrentTick() - cache_image.tick_accessed_last);

        UNREACHABLE_MSG("Encountered unresolvable image overlap with equal memory address.");
    }

    // Right overlap, the image requested is a possible subresource of the image from cache.
    if (image_info.guest_address > cache_image.info.guest_address) {
        if (auto mip = image_info.MipOf(cache_image.info); mip >= 0) {
            if (auto slice = image_info.SliceOf(cache_image.info, mip); slice >= 0) {
                return {cache_image_id, mip, slice};
            }
        }

        // Image isn't a subresource but a chance overlap.
        if (safe_to_delete) {
            FreeImage(cache_image_id);
        }

        return {{}, -1, -1};
    } else {
        // Left overlap, the image from cache is a possible subresource of the image requested
        if (auto mip = cache_image.info.MipOf(image_info); mip >= 0) {
            if (auto slice = cache_image.info.SliceOf(image_info, mip); slice >= 0) {
                // We have a larger image created and a separate one, representing a subres of it
                // bound as render target. In this case we need to rebind render target.
                if (cache_image.binding.is_target) {
                    // Diagnostic (Farpoint: the green world, see ProbeWatch in vk_rasterizer.cpp).
                    static u32 target_lines = 0; // GPU thread only
                    if (image_info.resources.layers >= 6 && image_info.resources.levels > 1 &&
                        target_lines < 200) {
                        ++target_lines;
                        LOG_INFO(Render_Vulkan,
                                 "ProbeWatch: target image {:#x} {}x{} {} is level {} layer {} of "
                                 "the image asked for at {:#x}; dropped without a copy{}",
                                 cache_image.info.guest_address, cache_image.info.size.width,
                                 cache_image.info.size.height,
                                 vk::to_string(cache_image.info.pixel_format), mip, slice,
                                 image_info.guest_address,
                                 merged_image_id ? "" : " (no image yet to rebind to)");
                    }
                    cache_image.binding.needs_rebind = 1u;
                    if (merged_image_id) {
                        GetImage(merged_image_id).binding.is_target = 1u;
                    }

                    FreeImage(cache_image_id);
                    return {merged_image_id, -1, -1};
                }

                // We need to have a larger, already allocated image to copy this one into
                // Diagnostic (Farpoint: the green world, see ProbeWatch in vk_rasterizer.cpp):
                // pieces copied into, or left out of, a layered image with levels are listed.
                static u32 piece_lines = 0; // GPU thread only
                const bool watch_piece = image_info.resources.layers >= 6 &&
                                         image_info.resources.levels > 1 && piece_lines < 400;
                if (merged_image_id) {
                    auto& merged_image = slot_images[merged_image_id];
                    if (watch_piece) {
                        ++piece_lines;
                        LOG_INFO(Render_Vulkan,
                                 "ProbeWatch: image {:#x} {}x{} {}{} copied into level {} layer "
                                 "{} of {:#x}",
                                 cache_image.info.guest_address, cache_image.info.size.width,
                                 cache_image.info.size.height,
                                 vk::to_string(cache_image.info.pixel_format),
                                 True(cache_image.flags & ImageFlagBits::GpuModified)
                                     ? " (drawn by the GPU)"
                                     : "",
                                 mip, slice, merged_image.info.guest_address);
                    }
                    runtime.CopyMip(&cache_image, &merged_image, mip, slice);
                    FreeImage(cache_image_id);
                } else if (True(cache_image.flags & ImageFlagBits::GpuModified) &&
                           !LeaveOutPieces()) {
                    g_left_out_pieces.push_back({cache_image_id, mip, slice});
                } else if (watch_piece) {
                    ++piece_lines;
                    LOG_INFO(Render_Vulkan,
                             "ProbeWatch: image {:#x} {}x{} {}{} is level {} layer {} of the image "
                             "asked for at {:#x}, but there is no image yet to copy it into; "
                             "left out",
                             cache_image.info.guest_address, cache_image.info.size.width,
                             cache_image.info.size.height,
                             vk::to_string(cache_image.info.pixel_format),
                             True(cache_image.flags & ImageFlagBits::GpuModified)
                                 ? " (drawn by the GPU)"
                                 : "",
                             mip, slice, image_info.guest_address);
                }
            }
        }
    }

    return {merged_image_id, -1, -1};
}

ImageId TextureCache::ExpandImage(const ImageInfo& info, ImageId image_id) {
    const auto new_image_id = slot_images.Insert(instance, runtime, slot_image_views, info);
    RegisterImage(new_image_id);

    auto& src_image = slot_images[image_id];
    auto& new_image = slot_images[new_image_id];

    RefreshImage(new_image);
    runtime.CopyImage(&src_image, &new_image);

    if (src_image.binding.is_bound || src_image.binding.is_target) {
        src_image.binding.needs_rebind = 1u;
    }

    FreeImage(image_id);
    TrackImage(new_image_id);
    return new_image_id;
}

ImageId TextureCache::FindImage(ImageDesc& desc, bool exact_fmt) {
    const auto& info = desc.info;
    ASSERT(info.guest_address != 0);
    g_left_out_pieces.clear();

    SmallVector<ImageId, 8> image_ids;
    ForEachImageWithAddress(info.guest_address,
                            [&](ImageId image_id, Image& image) { image_ids.push_back(image_id); });

    ImageId image_id{};

    // Check for a perfect match first
    for (const auto& cache_id : image_ids) {
        auto& cache_image = slot_images[cache_id];
        if (cache_image.info.guest_address != info.guest_address) {
            continue;
        }
        if (cache_image.info.guest_size != info.guest_size) {
            continue;
        }
        if (cache_image.info.size != info.size) {
            continue;
        }
        if (!IsVulkanFormatCompatible(cache_image.info.pixel_format, info.pixel_format) ||
            (cache_image.info.type != info.type && info.size != Extent3D{1, 1, 1})) {
            continue;
        }
        if (exact_fmt && info.pixel_format != cache_image.info.pixel_format) {
            continue;
        }
        image_id = cache_id;
    }

    // Try to resolve overlaps (if any)
    int view_mip{-1};
    int view_slice{-1};
    if (!image_id) {
        image_ids.clear();
        ForEachImageInRegion(info.guest_address, info.guest_size,
                             [&](ImageId id, Image& image) { image_ids.push_back(id); });
        // The level and layer found for the request are kept unless a later overlap gives a
        // different image or a level/layer of its own. Before, each step reset them: when the
        // request was a level of a larger image (a render target at one level of a cube) and a
        // later step merged a small piece into that same image (returning it with no level),
        // the draw went to level 0 instead. Farpoint: UE4's sky-light filter drew faces 3-5 of
        // level 1 into level 0 of the scratch cube, whose level 1 kept the clear value
        // (0, 10000, 0, 0): the green world. SHADPS4_OVERLAP_VIEW_RESET=1 restores the reset.
        static const bool view_reset = [] {
            const char* value = std::getenv("SHADPS4_OVERLAP_VIEW_RESET");
            return value != nullptr && value[0] == '1';
        }();
        for (const auto& cache_id : image_ids) {
            if (view_reset) {
                view_mip = -1;
                view_slice = -1;
            }

            const VAddr piece_address = slot_images[cache_id].info.guest_address;
            const auto& merged_info = image_id ? slot_images[image_id].info : info;
            auto [overlap_image_id, overlap_view_mip, overlap_view_slice] =
                ResolveOverlap(merged_info, desc.type, cache_id, image_id);
            if (!overlap_image_id) {
                continue;
            }
            const bool same_image = overlap_image_id == image_id;
            if (view_reset || !same_image || overlap_view_mip >= 0 || overlap_view_slice >= 0) {
                view_mip = overlap_view_mip;
                view_slice = overlap_view_slice;
            } else if (view_mip >= 0 || view_slice >= 0) {
                static u32 logged = 0; // GPU thread only
                if (logged++ < 32) {
                    LOG_INFO(Render_Vulkan,
                             "Image at {:#x}: level {} layer {} of image {:#x} kept after a piece "
                             "{:#x} was merged into it",
                             info.guest_address, view_mip, view_slice,
                             slot_images[image_id].info.guest_address, piece_address);
                }
            }
            image_id = overlap_image_id;
        }
    }

    if (image_id) {
        Image& image_resolved = slot_images[image_id];
        if (exact_fmt && info.pixel_format != image_resolved.info.pixel_format) {
            // Cannot reuse this image as we need the exact requested format.
            image_id = {};
        } else if (image_resolved.info.resources < info.resources) {
            // The image was clearly picked up wrong.
            FreeImage(image_id);
            image_id = {};
            LOG_WARNING(Render_Vulkan, "Image overlap resolve failed");
        }
    }
    // Create and register a new image
    if (!image_id) {
        image_id = slot_images.Insert(instance, runtime, slot_image_views, info);
        RegisterImage(image_id);
        // Diagnostic (Farpoint: the green world, see ProbeWatch in vk_rasterizer.cpp).
        static u32 new_lines = 0; // GPU thread only
        if (info.resources.layers >= 6 && info.resources.levels > 1 && new_lines < 200) {
            ++new_lines;
            LOG_INFO(Render_Vulkan,
                     "ProbeWatch: new image {:#x} {}x{} {} levels {} layers {} ({})",
                     info.guest_address, info.size.width, info.size.height,
                     vk::to_string(info.pixel_format), info.resources.levels,
                     info.resources.layers,
                     desc.type == BindingType::RenderTarget ? "as a target"
                     : desc.type == BindingType::Storage    ? "as storage"
                                                            : "as a texture");
        }
    }

    // Copy in the GPU-drawn pieces met before the image existed (see g_left_out_pieces).
    if (!g_left_out_pieces.empty()) {
        Image& whole = slot_images[image_id];
        static u32 logged = 0; // GPU thread only
        for (const auto& piece : g_left_out_pieces) {
            Image& part = slot_images[piece.id];
            const auto& wi = whole.info;
            const auto& pi = part.info;
            const u32 w_dim = wi.props.is_block ? 2 : 0;
            const u32 p_dim = pi.props.is_block ? 2 : 0;
            const bool fits =
                piece.id != image_id && wi.guest_address == info.guest_address &&
                piece.mip < wi.resources.levels && piece.slice < wi.resources.layers &&
                wi.num_bits == pi.num_bits && wi.props.is_block == pi.props.is_block &&
                wi.num_samples == pi.num_samples && pi.resources.levels == 1 &&
                !wi.props.is_volume && !pi.props.is_volume &&
                std::max(wi.size.width >> (piece.mip + w_dim), 1u) == (pi.size.width >> p_dim) &&
                std::max(wi.size.height >> (piece.mip + w_dim), 1u) ==
                    (pi.size.height >> p_dim) &&
                std::max<u32>(wi.mips_layout[piece.mip].pitch >> w_dim, 1u) ==
                    (pi.pitch >> p_dim);
            if (logged < 64) {
                ++logged;
                LOG_INFO(Render_Vulkan,
                         "Image at {:#x} ({}x{} {}, {} levels, {} layers): GPU-drawn piece {:#x} "
                         "({}x{} {}) is its level {} layer {}; {}",
                         wi.guest_address, wi.size.width, wi.size.height,
                         vk::to_string(wi.pixel_format), wi.resources.levels, wi.resources.layers,
                         pi.guest_address, pi.size.width, pi.size.height,
                         vk::to_string(pi.pixel_format), piece.mip, piece.slice,
                         fits ? "copied in after the image was made"
                              : "does not fit, left out as before");
            }
            if (!fits) {
                continue;
            }
            RefreshImage(whole);
            runtime.CopyMip(&part, &whole, piece.mip, piece.slice);
            whole.flags |= ImageFlagBits::GpuModified;
            if (part.binding.is_bound || part.binding.is_target) {
                part.binding.needs_rebind = 1u;
            }
            FreeImage(piece.id);
        }
        g_left_out_pieces.clear();
    }

    Image& image = slot_images[image_id];
    image.tick_accessed_last = scheduler.CurrentTick();
    TouchImage(image);

    // If the image requested is a subresource of the image from cache record its location.
    if (view_mip > 0) {
        desc.view_info.range.base.level = view_mip;
    }
    if (view_slice > 0) {
        desc.view_info.range.base.layer = view_slice;
    }

    return image_id;
}

ImageId TextureCache::FindImageFromRange(VAddr address, size_t size, bool ensure_valid) {
    SmallVector<ImageId, 4> image_ids;
    ForEachImageWithAddress(address, [&](ImageId image_id, Image& image) {
        if (ensure_valid && !image.SafeToDownload()) {
            return;
        }
        image_ids.push_back(image_id);
    });
    if (image_ids.size() == 1) {
        // Sometimes image size might not exactly match with requested buffer size
        // If we only found 1 candidate image use it without too many questions.
        return image_ids.back();
    }
    if (!image_ids.empty()) {
        for (s32 i = 0; i < image_ids.size(); ++i) {
            Image& image = slot_images[image_ids[i]];
            if (image.info.guest_size == size) {
                return image_ids[i];
            }
        }
        LOG_WARNING(Render_Vulkan,
                    "Failed to find exact image match for copy addr={:#x}, size={:#x}", address,
                    size);
    }
    return {};
}

float TextureCache::DumpGpuImage(ImageId image_id, const std::filesystem::path& capture) {
    Image& dumped = slot_images[image_id];
    const auto& info = dumped.info;
    const u32 layers = info.resources.layers;
    SmallVector<vk::BufferImageCopy, 16> copies;
    std::string layout;
    u64 total = 0;
    for (u32 m = 0; m < info.resources.levels; ++m) {
        const u32 width = std::max(info.size.width >> m, 1u);
        const u32 height = std::max(info.size.height >> m, 1u);
        const u64 across = info.props.is_block ? (width + 3) / 4 : width;
        const u64 down = info.props.is_block ? (height + 3) / 4 : height;
        const u64 bytes = across * down * (info.num_bits / 8) * layers;
        copies.push_back({
            .bufferOffset = total,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = m,
                .baseArrayLayer = 0,
                .layerCount = layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, 1},
        });
        layout += fmt::format("gpu_mip={} offset={} size={}\n", m, total, bytes);
        total += (bytes + 15) & ~15ull;
    }
    const auto download =
        runtime.GetStagingPool().Request(total, MemoryType::HostCached, 16, false);
    for (auto& copy : copies) {
        copy.bufferOffset += download.offset;
    }
    runtime.DownloadImage(&dumped, download.buffer, copies);
    scheduler.Finish();
    download.Invalidate();
    auto gpu_path = capture;
    gpu_path += ".gpu.bin";
    std::ofstream gpu(gpu_path, std::ios::binary);
    gpu.write(reinterpret_cast<const char*>(download.mapped), total);
    auto meta_path = capture;
    meta_path += ".txt";
    std::ofstream meta(meta_path, std::ios::app);
    meta << layout;
    // Share of level-1 texels at UE4's scratch clear value (green 9000 or more, red below 1).
    float green = -1.0f;
    if (info.pixel_format == vk::Format::eR16G16B16A16Sfloat && info.resources.levels > 1) {
        const u8* level1 = static_cast<const u8*>(download.mapped) + copies[1].bufferOffset -
                           download.offset;
        const u64 texels = u64(std::max(info.size.width >> 1, 1u)) *
                           std::max(info.size.height >> 1, 1u) * std::min(layers, 6u);
        u64 count = 0;
        for (u64 t = 0; t < texels; ++t) {
            u16 r, g;
            std::memcpy(&r, level1 + t * 8, 2);
            std::memcpy(&g, level1 + t * 8 + 2, 2);
            count += g >= 0x7065 && g < 0x7C00 && (r & 0x7FFF) < 0x3C00;
        }
        green = texels ? float(count) / float(texels) : 0.0f;
    }
    return green;
}

ImageView& TextureCache::FindTexture(ImageId image_id, const ImageDesc& desc_in) {
    Image& image = slot_images[image_id];
    // A diagnostic (Ctrl+Shift+V): the textures of one class are seen at their largest level
    // only, as Ctrl+Shift+L does for all of them, to find which class the darkened pieces on
    // Farpoint's rocks come from. 1 all, 2 written by the GPU, 3 loaded from memory, 4 cube or
    // array, 5 block-compressed single-layer, 6 other single-layer.
    ImageDesc desc_copy = desc_in;
    if (const int top_class = Common::g_top_level_class.load(std::memory_order_relaxed);
        top_class != 0 && desc_in.type != BindingType::Storage &&
        desc_in.view_info.range.extent.levels > 1) {
        const bool gpu_written = True(image.flags & ImageFlagBits::GpuModified) ||
                                 image.usage.render_target || image.usage.depth_target;
        const bool layered = image.info.resources.layers > 1;
        const bool block = image.info.props.is_block;
        bool chosen = false;
        switch (top_class) {
        case 1: chosen = true; break;
        case 2: chosen = gpu_written; break;
        case 3: chosen = !gpu_written; break;
        case 4: chosen = layered; break;
        case 5: chosen = !layered && block; break;
        case 6: chosen = !layered && !block; break;
        default: {
            // 11-14 (Ctrl+Shift+N): block-compressed single-layer textures by format.
            const auto format = static_cast<u32>(image.info.pixel_format);
            const bool bc1 = format >= 131 && format <= 134;    // BC1
            const bool bc23 = format >= 135 && format <= 138;   // BC2, BC3
            const bool bc45 = format >= 139 && format <= 142;   // BC4, BC5
            const bool one_block = !layered && block;
            chosen = (top_class == 11 && one_block && bc1) ||
                     (top_class == 12 && one_block && bc23) ||
                     (top_class == 13 && one_block && bc45) ||
                     (top_class == 14 && one_block && !bc1 && !bc23 && !bc45);
            break;
        }
        }
        // 21-24 (Ctrl+Shift+J): BC2/BC3 single-layer textures split further: 21 sRGB, 22 not
        // sRGB, 23 at least 2048 wide, 24 at most 1024 wide.
        // 31-35 (Ctrl+Shift+K): every BC2/BC3 single-layer texture keeps only its first 2, 3, 4,
        // 6 or 8 levels.
        const auto format = static_cast<u32>(image.info.pixel_format);
        const bool bc23 = !layered && block && format >= 135 && format <= 138;
        const bool srgb = format == 136 || format == 138;
        const u32 width = image.info.size.width;
        if (top_class >= 21 && top_class <= 24) {
            chosen = bc23 && ((top_class == 21 && srgb) || (top_class == 22 && !srgb) ||
                              (top_class == 23 && width >= 2048) ||
                              (top_class == 24 && width <= 1024));
        }
        if (top_class >= 31 && top_class <= 35 && bc23) {
            static constexpr u16 kept[] = {2, 3, 4, 6, 8};
            desc_copy.view_info.range.extent.levels =
                std::min(desc_copy.view_info.range.extent.levels, kept[top_class - 31]);
        } else if (chosen) {
            desc_copy.view_info.range.extent.levels = 1;
        }
    }
    const ImageDesc& desc = desc_copy;
    if (desc.type == BindingType::Storage) {
        image.flags |= ImageFlagBits::GpuModified;
        if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8) &&
            image.info.guest_address != 0) {
            std::unique_lock lk{download_images_mutex};
            download_images.emplace(image_id);
        }
    }
    if (const u32 epoch = Common::g_texture_refresh_requests.load(std::memory_order_relaxed);
        image.refresh_epoch != epoch) {
        image.refresh_epoch = epoch;
        if (desc.type != BindingType::Storage &&
            False(image.flags & (ImageFlagBits::GpuModified | ImageFlagBits::GpuDirty)) &&
            !image.usage.render_target && !image.usage.depth_target &&
            image.info.guest_address != 0) {
            std::scoped_lock lk{image.mutex};
            image.flags |= ImageFlagBits::CpuDirty;
            UntrackImage(image_id);
            static u32 logged_epoch = 0; // GPU thread only
            if (logged_epoch != epoch) {
                logged_epoch = epoch;
                LOG_INFO(Render_Vulkan, "Textures are being read again from memory (request {})",
                         epoch);
            }
        }
    }
    UpdateImage(image_id);
    // The texture as the graphics card holds it, level by level, rows packed, written to
    // <capture>.gpu.bin with its layout appended to <capture>.txt.
    if (const auto capture = CaptureSampledTexture(image, desc.view_info, buffer_cache);
        !capture.empty() && image.info.num_samples == 1 && !image.info.props.is_depth &&
        !image.info.props.is_volume) {
        (void)DumpGpuImage(image_id, capture);
    }
#ifdef _WIN32
    // At the start of a capture, also the layered images with levels that draws or dispatches
    // wrote (Farpoint: the scratch and final cubes of a sky capture), named <addr>_<fmt>_written.
    static u32 written_serial = 0; // GPU thread only
    if (written_serial != g_capture_serial) {
        written_serial = g_capture_serial;
        std::vector<VAddr> addresses;
        {
            std::scoped_lock lock{Common::g_probe_written_mutex};
            addresses.assign(Common::g_probe_written.begin(), Common::g_probe_written.end());
        }
        u32 written = 0;
        for (const VAddr address : addresses) {
            ForEachImageWithAddress(address, [&](ImageId id, Image& candidate) {
                const auto& info = candidate.info;
                if (written >= 64 || info.guest_address != address || info.num_samples != 1 ||
                    info.props.is_depth || info.props.is_volume || info.resources.layers < 6 ||
                    info.resources.levels < 2) {
                    return;
                }
                ++written;
                const auto stem = g_capture_directory /
                                  fmt::format("{:x}_{}_written", info.guest_address,
                                              static_cast<u32>(info.pixel_format));
                auto meta_path = stem;
                meta_path += ".txt";
                {
                    std::ofstream meta(meta_path);
                    meta << fmt::format(
                        "format={} width={} height={} levels={} layers={} flags={:#x} "
                        "size={}\n",
                        vk::to_string(info.pixel_format), info.size.width, info.size.height,
                        info.resources.levels, info.resources.layers,
                        static_cast<u32>(candidate.flags), info.guest_size);
                }
                (void)DumpGpuImage(id, stem);
            });
        }
        LOG_INFO(Render_Vulkan, "Texture source capture: {} written layered images added",
                 written);
    }
#endif
    return image.FindView(desc.view_info);
}

ImageView& TextureCache::FindRenderTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    image.flags |= ImageFlagBits::GpuModified;
    if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8)) {
        std::unique_lock lk{download_images_mutex};
        download_images.emplace(image_id);
    }
    image.usage.render_target = 1u;
    UpdateImage(image_id);

    // Register meta data for this color buffer
    if (desc.info.meta_info.cmask_addr) {
        surface_metas.emplace(desc.info.meta_info.cmask_addr,
                              MetaDataInfo{.type = MetaType::CMask});
        image.info.meta_info.cmask_addr = desc.info.meta_info.cmask_addr;
    }

    if (desc.info.meta_info.fmask_addr) {
        surface_metas.emplace(desc.info.meta_info.fmask_addr,
                              MetaDataInfo{.type = MetaType::FMask});
        image.info.meta_info.fmask_addr = desc.info.meta_info.fmask_addr;
    }

    return image.FindView(desc.view_info, false);
}

ImageView& TextureCache::FindDepthTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    image.flags |= ImageFlagBits::GpuModified;
    image.usage.depth_target = 1u;
    UpdateImage(image_id);

    // Register meta data for this depth buffer
    if (desc.info.meta_info.htile_addr) {
        surface_metas.emplace(desc.info.meta_info.htile_addr,
                              MetaDataInfo{.type = MetaType::HTile,
                                           .clear_mask = image.info.meta_info.htile_clear_mask});
        image.info.meta_info.htile_addr = desc.info.meta_info.htile_addr;
    }

    AssociateStencil(image_id, desc.info);

    return image.FindView(desc.view_info, false);
}

void TextureCache::AssociateStencil(ImageId depth_id, const ImageInfo& depth_info) {
    if (depth_info.stencil_addr == 0) {
        return;
    }
    ImageId stencil_id{};
    ForEachImageInRegion(
        depth_info.stencil_addr, depth_info.stencil_size, [&](ImageId image_id, Image& image) {
            if (image.info.guest_address != depth_info.stencil_addr) {
                return;
            }
            if (image.info.pixel_format == vk::Format::eUndefined ||
                Vulkan::LiverpoolToVK::IsFormatStencilCompatible(image.info.pixel_format)) {
                stencil_id = image_id;
            }
        });
    if (!stencil_id) {
        ImageInfo info{};
        info.guest_address = depth_info.stencil_addr;
        info.guest_size = depth_info.stencil_size;
        info.size = depth_info.size;
        stencil_id = slot_images.Insert(instance, runtime, slot_image_views, info);
        RegisterImage(stencil_id);
    }
    Image& stencil_image = slot_images[stencil_id];
    TouchImage(stencil_image);
    stencil_image.AssociateDepth(depth_id, slot_images[depth_id].image_uid);
}

void TextureCache::RefreshImage(Image& image) {
    if (False(image.flags & ImageFlagBits::Dirty) || image.info.num_samples > 1) {
        return;
    }

    RENDERER_TRACE;
    TRACE_HINT(fmt::format("{:x}:{:x}", image.info.guest_address, image.info.guest_size));

    if (True(image.flags & ImageFlagBits::MaybeCpuDirty) &&
        False(image.flags & ImageFlagBits::CpuDirty)) {
        // The image size should be less than page size to be considered MaybeCpuDirty
        // So this calculation should be very uncommon and reasonably fast
        // For now we'll just check up to 64 first pixels
        const auto addr = std::bit_cast<u8*>(image.info.guest_address);
        const u32 w = std::min(image.info.size.width, u32(8));
        const u32 h = std::min(image.info.size.height, u32(8));

        const u32 s_w = image.info.props.is_block ? Common::DivCeil(w, 4u) : w;
        const u32 s_h = image.info.props.is_block ? Common::DivCeil(h, 4u) : h;
        const u32 size = s_w * s_h * (image.info.num_bits / 8);
        const u64 hash = XXH3_64bits(addr, size);
        if (image.hash == hash) {
            image.flags &= ~ImageFlagBits::MaybeCpuDirty;
            return;
        }
        image.hash = hash;
    }

    if (HasGpuPixels() && image.info.size.width == 1 && image.info.size.height == 1) {
        ForEachGpuPixel(image.info.guest_address, 1, [&](GpuPixel&) {
            Common::FarpointProbe::AddPixelOutcome(Common::FarpointProbe::PixelOutcome::Refreshed,
                                                   static_cast<u32>(image.flags));
        });
    }
    const u32 num_layers = image.info.resources.layers;
    const u32 num_mips = image.info.resources.levels;
    const bool is_gpu_modified = True(image.flags & ImageFlagBits::GpuModified);
    const bool is_gpu_dirty = True(image.flags & ImageFlagBits::GpuDirty);

    SmallVector<vk::BufferImageCopy, 14> image_copies;
    for (u32 m = 0; m < num_mips; m++) {
        const u32 width = std::max(image.info.size.width >> m, 1u);
        const u32 height = std::max(image.info.size.height >> m, 1u);
        const u32 depth =
            image.info.props.is_volume ? std::max(image.info.size.depth >> m, 1u) : 1u;
        const auto [mip_size, mip_pitch, mip_height, mip_offset] = image.info.mips_layout[m];
        const u32 extent_width = mip_pitch ? std::min<u32>(mip_pitch, width) : width;
        const u32 extent_height = mip_height ? std::min<u32>(mip_height, height) : height;
        image_copies.push_back({
            .bufferOffset = mip_offset,
            .bufferRowLength = mip_pitch,
            .bufferImageHeight = mip_height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = m,
                .baseArrayLayer = 0,
                .layerCount = num_layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {extent_width, extent_height, depth},
        });
    }

    if (image_copies.empty()) {
        image.flags &= ~ImageFlagBits::Dirty;
        return;
    }

    scheduler.EndRendering();

    const auto [in_buffer, in_offset] =
        buffer_cache.ObtainBufferForImage(image.info.guest_address, image.info.guest_size);
    const auto [buffer, offset] = tile_manager.DetileImage(in_buffer, in_offset, image.info);
    for (auto& copy : image_copies) {
        copy.bufferOffset += offset;
    }

    runtime.UploadImage(&image, buffer, image_copies);
}

vk::Sampler TextureCache::GetSampler(const AmdGpu::Sampler& sharp,
                                     AmdGpu::BorderColorBuffer border_color_base,
                                     const bool is_depth) {
    // Compare and plain uses of one S# need separate samplers.
    const int full_size_only = Common::g_full_size_textures.load(std::memory_order_relaxed);
    const float extra_lod_bias = Common::g_upscale_lod_bias.load(std::memory_order_relaxed);
    const u64 hash = HashCombine(XXH3_64bits(&sharp, sizeof(sharp)),
                                 u64(is_depth) | (u64(full_size_only) << 1) |
                                     (u64(std::bit_cast<u32>(extra_lod_bias)) << 8));
    const auto [it, new_sampler] = samplers.try_emplace(hash);
    if (new_sampler) {
        it->second = slot_samplers.Insert(instance, sharp, border_color_base, is_depth,
                                          full_size_only, extra_lod_bias);
        Sampler& sampler = slot_samplers[it->second];
        sampler.hash = hash;
        sampler_lru_cache.Insert(sampler, gc_tick);
    }

    Sampler& sampler = slot_samplers[it->second];
    sampler_lru_cache.Touch(sampler, gc_tick);
    return sampler.Handle();
}

void TextureCache::NoteImageEvent(bool registered, ImageId image_id, u32 line) {
    if (watched_pixels.empty() || !Common::FarpointProbe::Enabled()) {
        return;
    }
    const Image& image = slot_images[image_id];
    const auto& info = image.info;
    if (std::ranges::find(watched_pixels, info.guest_address) == watched_pixels.end()) {
        return;
    }
    const u32 usage = (image.usage.texture ? 1u : 0u) | (image.usage.storage ? 2u : 0u) |
                      (image.usage.render_target ? 4u : 0u) |
                      (image.usage.depth_target ? 8u : 0u);
    Common::FarpointProbe::AddImageEvent(registered, line, info.guest_address, info.size.width,
                                         info.size.height, info.num_bits,
                                         static_cast<u32>(info.pixel_format),
                                         bool(info.props.is_tiled), usage,
                                         static_cast<u32>(image.flags));
}

void TextureCache::RegisterImage(ImageId image_id, std::source_location where) {
    NoteImageEvent(true, image_id, where.line());
    Image& image = slot_images[image_id];
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered),
               "Trying to register an already registered image");
    image.flags |= ImageFlagBits::Registered;
    total_used_memory += Common::AlignUp(image.info.guest_size, 1024);
    image_lru_cache.Insert(image, gc_tick);
    const auto& info = image.info;
    ASSERT_MSG((info.guest_address & 0xff) == 0, "Trying to register an unaligned image");
    ForEachPage(info.guest_address, info.guest_size, [this, image_id, info](u64 page) {
        page_table[page].entries.emplace_back(BucketEntry{
            .key = u32(info.guest_address >> 8),
            .size = info.guest_size,
            .id = image_id,
        });
    });
}

void TextureCache::UnregisterImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(True(image.flags & ImageFlagBits::Registered),
               "Trying to unregister an already unregistered image");
    image.flags &= ~ImageFlagBits::Registered;
    image_lru_cache.Free(image);
    total_used_memory -= Common::AlignUp(image.info.guest_size, 1024);
    ForEachPage(image.info.guest_address, image.info.guest_size, [this, image_id](u64 page) {
        const auto page_it = page_table.find(page);
        ASSERT_MSG(page_it, "Unregistering unregistered page={:#x}", page << Traits::PAGE_BITS);
        auto& entries = page_it->entries;
        const auto vector_it = std::ranges::find(entries, image_id, &BucketEntry::id);
        ASSERT_MSG(vector_it != entries.end(), "Unregistering unregistered image in page={:#x}",
                   page << Traits::PAGE_BITS);
        entries.erase(vector_it);
    });
}

void TextureCache::TrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::Registered)) {
        return;
    }
    const auto image_begin = image.info.guest_address;
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image_begin == image.track_addr && image_end == image.track_addr_end) {
        return;
    }

    std::scoped_lock lk{image.mutex};
    if (image.IsUntracked()) {
        tracker.UpdatePageWatchers(image_begin, image.info.guest_size, PageOp::Track);
    } else {
        if (image_begin < image.track_addr) {
            tracker.UpdatePageWatchers(image_begin, image.track_addr - image_begin, PageOp::Track);
        }
        if (image.track_addr_end < image_end) {
            tracker.UpdatePageWatchers(image.track_addr_end, image_end - image.track_addr_end,
                                       PageOp::Track);
        }
    }
    image.track_addr = image_begin;
    image.track_addr_end = image_end;
}

void TextureCache::UntrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (image.IsUntracked()) {
        return;
    }
    const auto addr = image.track_addr;
    const auto size = image.track_addr_end - image.track_addr;
    if (size != 0) {
        tracker.UpdatePageWatchers(addr, size, PageOp::Untrack);
    }
    image.track_addr = 0;
    image.track_addr_end = 0;
}

void TextureCache::UntrackImageHead(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_begin = image.info.guest_address;
    if (image.IsUntracked() || image_begin < image.track_addr) {
        return;
    }
    const auto addr = tracker.GetNextPageAddr(image_begin);
    const auto size = addr - image_begin;
    tracker.UpdatePageWatchers(image_begin, size, PageOp::Untrack);

    image.track_addr = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
}

void TextureCache::UntrackImageTail(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image.IsUntracked() || image.track_addr_end < image_end) {
        return;
    }
    ASSERT(image.track_addr_end != 0);
    const auto addr = tracker.GetPageAddr(image_end);
    const auto size = image_end - addr;
    image.track_addr_end = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
    tracker.UpdatePageWatchers(addr, size, PageOp::Untrack);
}

void TextureCache::GarbageCollectImages() {
    if (instance.CanReportMemoryUsage()) {
        total_used_memory = instance.GetDeviceMemoryUsage();
    }
    if (total_used_memory < trigger_gc_memory) {
        return;
    }
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;

    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_memory >= pressure_gc_memory;
        aggresive = allow_aggressive && total_used_memory >= critical_gc_memory;
        ticks_to_destroy = aggresive ? 160 : pressured ? 80 : 16;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
    };
    const auto clean_up = [&](Image& image) {
        if (num_deletions == 0) {
            return true;
        }
        --num_deletions;
        const bool download = image.SafeToDownload();
        const bool tiled = image.info.IsTiled();
        if (tiled && download) {
            // This is a workaround for now. We can't handle non-linear image downloads.
            return false;
        }
        if (download && !pressured) {
            return false;
        }
        const auto image_id = slot_images.GetSlotId(image);
        if (download) {
            DownloadImageMemory(image_id);
        }
        FreeImage(image_id);
        if (total_used_memory < critical_gc_memory) {
            if (aggresive) {
                num_deletions >>= 2;
                aggresive = false;
                return false;
            }
            if (pressured && total_used_memory < pressure_gc_memory) {
                num_deletions >>= 1;
                pressured = false;
            }
        }
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    image_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (total_used_memory >= critical_gc_memory) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        image_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }
}

void TextureCache::GarbageCollectSamplers() {
    total_used_samplers = samplers.size();
    if (total_used_samplers < trigger_gc_samplers) {
        return;
    }
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;

    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_samplers >= pressure_gc_samplers;
        aggresive = allow_aggressive && total_used_samplers >= critical_gc_samplers;
        ticks_to_destroy = aggresive ? 160 : pressured ? 80 : 16;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
    };
    const auto clean_up = [&](Sampler& sampler) {
        if (num_deletions == 0) {
            return true;
        }
        --num_deletions;
        sampler_lru_cache.Free(sampler);
        samplers.erase(sampler.hash);
        const auto sampler_id = slot_samplers.GetSlotId(sampler);
        slot_samplers.Erase(sampler_id);
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (total_used_samplers >= critical_gc_samplers) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }
}

void TextureCache::RunGarbageCollector() {
    GarbageCollectImages();
    GarbageCollectSamplers();
    ++gc_tick;
}

void TextureCache::DeleteImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(image.IsUntracked(), "Image was not untracked");
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered), "Image was not unregistered");

    // Remove any registered meta areas.
    const auto& meta_info = image.info.meta_info;
    if (meta_info.cmask_addr) {
        surface_metas.erase(meta_info.cmask_addr);
    }
    if (meta_info.fmask_addr) {
        surface_metas.erase(meta_info.fmask_addr);
    }
    if (meta_info.htile_addr) {
        surface_metas.erase(meta_info.htile_addr);
    }

    {
        std::unique_lock lk{download_images_mutex};
        if (download_images.contains(image_id)) {
            download_images.erase(image_id);
        }
    }
    for (auto& pixel : gpu_pixels) {
        if (pixel.image_id == image_id) {
            pixel.image_id = {};
        }
    }

    // Reclaim image and any image views it references.
    scheduler.DeferOperation([this, image_id] {
        Image& image = slot_images[image_id];
        for (auto& backing : image.backing_images) {
            for (const ImageViewId image_view_id : backing.image_view_ids) {
                slot_image_views.Erase(image_view_id);
            }
        }
        slot_images.Erase(image_id);
    });
}

} // namespace VideoCore
