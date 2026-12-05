// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Farpoint pacing probe (diagnostic build, Dec 2026).
//
// Finds out why the title delivers 50-57 frames a second in the open world while the headset runs at 72.
// It ties every slow frame to what the emulator was waiting on during it:
//  - the GPU command processor waiting for the GPU to finish so it can read images back to guest memory,
//  - the GPU command processor waiting for GPU-written buffers to be copied back (guest CPU reads them),
//  - guest (game) threads blocked on a read fault of GPU-written memory, with the guest code address of the read,
//  - new graphics/compute pipelines being created, or the first draw waiting for an asynchronous compile.
// Output, all in shad_log.txt under [Render.Vulkan]: one "Probe:" summary every 10 seconds, and one "Probe spike:" line for
// each frame longer than 25 ms (first 300 per session, all are counted).
// Off with SHADPS4_FARPOINT_PROBE=0. The cost is a mutex and a few counters per readback, fault and frame.

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>
#include <fmt/format.h>
#include "common/logging/log.h"
#include "common/types.h"
#include "common/memory_patcher.h"
#include "common/thread.h"

namespace Common::FarpointProbe {

using Clock = std::chrono::steady_clock;

inline bool Enabled() {
    static const bool on = [] {
        const char* value = std::getenv("SHADPS4_FARPOINT_PROBE");
        return value == nullptr || value[0] != '0';
    }();
    return on;
}

enum class Wait : int { ImageReadback = 0, BufferReadback = 1, FrameBrake = 2 };

inline double Ms(Clock::duration d) {
    return std::chrono::duration<double, std::milli>(d).count();
}

struct FaultSite {
    u64 count{};
    double ms{};
    double max_ms{};
    u64 caller{};
    u64 last_address{};
    std::string thread;
};

struct State {
    std::mutex mutex;
    Clock::time_point period_start = Clock::now();
    Clock::time_point last_flip{};
    // since the last flip
    double frame_wait_ms[3]{};
    u64 frame_wait_n[3]{};
    double frame_fault_ms{};
    u64 frame_faults{};
    u64 frame_fault_top_rip{};
    double frame_fault_top_ms{};
    u64 frame_compiles{};
    double frame_compile_ms{};
    // this period
    std::vector<double> intervals;
    u64 spikes{};
    double wait_ms[3]{};
    double wait_max[3]{};
    u64 wait_n[3]{};
    std::map<u64, FaultSite> faults;
    double fault_ms{};
    u64 fault_n{};
    std::map<std::tuple<u64, u32, u32, u32, bool>, u64> images;
    u64 image_n{};
    u64 async_image_n{};
    u64 async_image_last{};
    u32 async_image_bits{};
    // register/free events of 1x1 render target addresses, keyed by
    // (registered, line, address, w, h, bits, format, tiled, usage, flags)
    std::map<std::tuple<bool, u32, u64, u32, u32, u32, u32, bool, u32, u32>, u64> image_events;
    // emulator reads of guest RAM that cover a read-back 1x1 render target, keyed by
    // (site, pixel, address, size, written, texel)
    std::map<std::tuple<int, u64, u64, u64, bool, bool>, u64> backing_reads;
    u64 eop_n{};
    double eop_ms{};
    double eop_max{};
    u64 compiles{};
    double compile_ms{};
    double compile_max{};
    // session
    u64 spikes_logged{};
};

inline State& Get() {
    static State state;
    return state;
}

// Read watch (Windows only): a hardware data breakpoint on the most read-back single-pixel render target, armed on
// every thread for two minutes, to find out who reads it from memory. Hits are recorded from the exception handler,
// so without locks.
struct WatchHit {
    std::atomic<u64> rip{};
    std::atomic<u64> count{};
    std::atomic<u32> tid{};
};
inline WatchHit g_watch_hits[64];
// draws (0) and compute dispatches (1) the title issued
inline std::atomic<u64> g_gpu_commands[2]{};
inline void AddGpuCommand(int kind) {
    g_gpu_commands[kind].fetch_add(1, std::memory_order_relaxed);
}
// headset frames the OpenXR host has finished copying (for the frame brake)
inline std::atomic<u64> g_hmd_copies{};
inline std::atomic<u64> g_submit_gated{};
inline std::atomic<u64> g_submit_gated_us{};
// set while the OpenXR host is copying a frame to the headset (frame brake level 3)
inline std::atomic<bool> g_hmd_copy_active{};
// SHADPS4_HMD_FRAME_BRAKE: 0 off, 1 wait for the previous frame's GPU work, 2 hold the GPU
// thread until the headset copy is done, 3 (default) only hold back new GPU submissions while a
// headset copy is in progress
inline int BrakeLevel() {
    static const int level = [] {
        const char* value = std::getenv("SHADPS4_HMD_FRAME_BRAKE");
        return value == nullptr ? 3 : std::clamp(std::atoi(value), 0, 3);
    }();
    return level;
}
inline std::atomic<u64> g_watch_total{};
// addresses of 1x1 render targets that are read back (set by the texture cache)
inline std::atomic<u64> g_pixel_addrs[8]{};
inline void AddPixelAddress(u64 address) {
    for (auto& slot : g_pixel_addrs) {
        u64 current = slot.load();
        if (current == address) {
            return;
        }
        if (current == 0 && slot.compare_exchange_strong(current, address)) {
            return;
        }
    }
}
// 1x1 render targets whose memory the emulator was seen uploading for the GPU
inline std::atomic<u64> g_pixel_needed[8]{};
inline bool PixelNeeded(u64 address) {
    for (const auto& slot : g_pixel_needed) {
        const u64 value = slot.load(std::memory_order_relaxed);
        if (value == 0) {
            return false;
        }
        if (value == address) {
            return true;
        }
    }
    return false;
}
inline void MarkPixelNeeded(u64 address) {
    for (auto& slot : g_pixel_needed) {
        u64 current = slot.load();
        if (current == address) {
            return;
        }
        if (current == 0 && slot.compare_exchange_strong(current, address)) {
            LOG_INFO(Render_Vulkan,
                     "Single-pixel render target {:#x}: its memory is uploaded for the GPU, so "
                     "it is always copied back from now on",
                     address);
            return;
        }
    }
}

// the 1x1 render target (8-byte pixel) that [address, address + size) covers, or 0
inline u64 PixelIn(u64 address, u64 size) {
    for (const auto& slot : g_pixel_addrs) {
        const u64 pixel = slot.load(std::memory_order_relaxed);
        if (pixel == 0) {
            break;
        }
        if (pixel < address + size && address < pixel + 8) {
            return pixel;
        }
    }
    return 0;
}
inline std::atomic<u64> g_watch_slot_address[4]{};
inline std::atomic<u64> g_watch_slot_hits[4]{};
inline std::atomic<u64> g_watch_selftest{};
inline std::atomic<u64> g_pixel_reads{};

// a buffer binding that reads memory of a single-pixel render target kept on the GPU
inline void AddPixelRead() {
    g_pixel_reads.fetch_add(1, std::memory_order_relaxed);
}

// what happened to such a binding, and re-uploads of the kept pixel from (stale) guest memory
enum class PixelOutcome : int { Copied, Outside, NoImage, NotNewer, Refreshed, Count };
inline std::atomic<u64> g_pixel_outcomes[static_cast<int>(PixelOutcome::Count)]{};
inline std::atomic<u32> g_pixel_flags[static_cast<int>(PixelOutcome::Count)]{};
inline void AddPixelOutcome(PixelOutcome outcome, u32 image_flags) {
    g_pixel_outcomes[static_cast<int>(outcome)].fetch_add(1, std::memory_order_relaxed);
    g_pixel_flags[static_cast<int>(outcome)].store(image_flags, std::memory_order_relaxed);
}

inline std::atomic<u64> g_watch_address{};
inline std::atomic<int> g_watch_state{}; // 0 not started, 1 armed, 2 finished
inline u64 g_host_base{};
inline u64 g_host_size{};

// defined in video_core/page_manager.cpp
void StartReadWatch(u64 address);
std::string ThreadNameOf(u32 tid);

inline void RecordWatchHit(u64 rip, u32 tid) {
    g_watch_total.fetch_add(1, std::memory_order_relaxed);
    for (auto& hit : g_watch_hits) {
        u64 current = hit.rip.load(std::memory_order_acquire);
        if (current == 0) {
            if (hit.rip.compare_exchange_strong(current, rip)) {
                hit.tid.store(tid, std::memory_order_relaxed);
                hit.count.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        if (current == rip) {
            hit.count.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}

inline std::string Where(u64 address) {
    const u64 base = MemoryPatcher::g_eboot_address;
    const u64 size = MemoryPatcher::g_eboot_image_size;
    if (base != 0 && address >= base && address < base + size) {
        return fmt::format("eboot+{:#x}", address - base);
    }
    if (g_host_base != 0 && address >= g_host_base && address < g_host_base + g_host_size) {
        return fmt::format("shadps4.exe+{:#x}", address - g_host_base);
    }
    return fmt::format("{:#x}", address);
}

// GPU command processor: time spent waiting for the GPU so a readback can complete
inline void AddWait(Wait kind, Clock::time_point start) {
    if (!Enabled()) {
        return;
    }
    const double ms = Ms(Clock::now() - start);
    auto& s = Get();
    std::scoped_lock lk{s.mutex};
    const int k = static_cast<int>(kind);
    s.frame_wait_ms[k] += ms;
    ++s.frame_wait_n[k];
    s.wait_ms[k] += ms;
    s.wait_max[k] = std::max(s.wait_max[k], ms);
    ++s.wait_n[k];
}

// an image queued for readback to guest memory
inline void AddImageReadback(u64 guest_address, u32 width, u32 height, u32 bits, bool storage) {
    if (!Enabled()) {
        return;
    }
    auto& s = Get();
    std::scoped_lock lk{s.mutex};
    ++s.images[{guest_address, width, height, bits, storage}];
    ++s.image_n;
}

// a single-pixel render target copied back without waiting for the GPU, or not copied back at all
inline void AddAsyncImageReadback(u64 guest_address, u32 bits) {
    if (!Enabled()) {
        return;
    }
    auto& s = Get();
    std::scoped_lock lk{s.mutex};
    ++s.async_image_n;
    s.async_image_last = guest_address;
    s.async_image_bits = bits;
}

// a guest thread read GPU-written memory and had to wait for it to be copied back
inline void AddGuestReadFault(u64 rip, u64 caller, u64 address, Clock::time_point start) {
    if (!Enabled()) {
        return;
    }
    const double ms = Ms(Clock::now() - start);
    auto& s = Get();
    std::scoped_lock lk{s.mutex};
    auto& site = s.faults[rip];
    ++site.count;
    site.ms += ms;
    site.max_ms = std::max(site.max_ms, ms);
    site.caller = caller;
    site.last_address = address;
    if (site.thread.empty()) {
        site.thread = Common::GetCurrentThreadName();
    }
    s.fault_ms += ms;
    ++s.fault_n;
    s.frame_fault_ms += ms;
    ++s.frame_faults;
    if (ms > s.frame_fault_top_ms) {
        s.frame_fault_top_ms = ms;
        s.frame_fault_top_rip = rip;
    }
}

// GPU command processor: time spent creating a new pipeline (shader translation, plus the driver compile when it
// is not asynchronous). new_pipeline = false for the wait at the first draw for an asynchronous compile to finish.
// the texture cache registered (created) or freed an image at the address of a 1x1 render target
inline void AddImageEvent(bool registered, u32 line, u64 address, u32 width, u32 height, u32 bits,
                          u32 format, bool tiled, u32 usage, u32 flags) {
    if (!Enabled()) {
        return;
    }
    auto& s = Get();
    std::scoped_lock lk{s.mutex};
    ++s.image_events[{registered, line, address, width, height, bits, format, tiled, usage, flags}];
}

// the buffer cache copied guest RAM covering a read-back 1x1 render target to the GPU.
// site 1: read-only stream buffer, 2: upload for an image (texture), 3: buffer upload
inline void AddBackingRead(int site, u64 address, u64 size, bool written, bool texel) {
    if (!Enabled()) {
        return;
    }
    const u64 pixel = PixelIn(address, size);
    if (pixel == 0) {
        return;
    }
    MarkPixelNeeded(pixel);
    auto& s = Get();
    std::scoped_lock lk{s.mutex};
    ++s.backing_reads[{site, pixel, address, size, written, texel}];
}

// an end-of-pipe fence signalled once the GPU really got there; queued = when it was read
inline void AddHonestEop(Clock::time_point queued) {
    if (!Enabled()) {
        return;
    }
    const double ms = Ms(Clock::now() - queued);
    auto& s = Get();
    std::scoped_lock lk{s.mutex};
    ++s.eop_n;
    s.eop_ms += ms;
    s.eop_max = std::max(s.eop_max, ms);
}

inline void AddPipelineCompile(Clock::time_point start, bool new_pipeline = true) {
    if (!Enabled()) {
        return;
    }
    const double ms = Ms(Clock::now() - start);
    auto& s = Get();
    std::scoped_lock lk{s.mutex};
    s.compiles += new_pipeline;
    s.compile_ms += ms;
    s.compile_max = std::max(s.compile_max, ms);
    s.frame_compiles += new_pipeline;
    s.frame_compile_ms += ms;
}

inline double Percentile(std::vector<double>& v, double p) {
    if (v.empty()) {
        return 0.0;
    }
    const size_t i = std::min(v.size() - 1, static_cast<size_t>(p * (v.size() - 1) + 0.5));
    std::nth_element(v.begin(), v.begin() + i, v.end());
    return v[i];
}

inline void Report(State& s, Clock::time_point now) {
    const double seconds = std::chrono::duration<double>(now - s.period_start).count();
    auto& iv = s.intervals;
    const size_t frames = iv.size();
    const double max_iv = iv.empty() ? 0.0 : *std::max_element(iv.begin(), iv.end());
    const double p50 = Percentile(iv, 0.50), p95 = Percentile(iv, 0.95), p99 = Percentile(iv, 0.99);
    LOG_INFO(Render_Vulkan,
             "Probe: {:.1f} s, {} game frames ({:.1f}/s), frame time p50 {:.1f} ms, p95 {:.1f} ms, "
             "p99 {:.1f} ms, max {:.1f} ms, {} frames over 25 ms",
             seconds, frames, frames / std::max(seconds, 0.001), p50, p95, p99, max_iv, s.spikes);
    {
        const u64 draws = g_gpu_commands[0].exchange(0);
        const u64 dispatches = g_gpu_commands[1].exchange(0);
        const double per = frames != 0 ? 1.0 / frames : 0.0;
        LOG_INFO(Render_Vulkan,
                 "Probe: {} draws and {} compute dispatches ({:.0f} and {:.1f} a frame)", draws,
                 dispatches, draws * per, dispatches * per);
    }
    LOG_INFO(Render_Vulkan,
             "Probe: GPU thread waited for image readbacks {} times, {:.1f} ms (max {:.1f}); for "
             "buffer readbacks {} times, {:.1f} ms (max {:.1f})",
             s.wait_n[0], s.wait_ms[0], s.wait_max[0], s.wait_n[1], s.wait_ms[1], s.wait_max[1]);
    if (const u64 gated = g_submit_gated.exchange(0); gated != 0) {
        LOG_INFO(Render_Vulkan,
                 "Probe: {} GPU submissions held back for a headset copy, {:.1f} ms in total",
                 gated, g_submit_gated_us.exchange(0) / 1000.0);
    }
    if (s.wait_n[2] != 0) {
        LOG_INFO(Render_Vulkan,
                 "Probe: frame brake waited for the previous headset frame {} times, {:.1f} ms "
                 "(max {:.1f})",
                 s.wait_n[2], s.wait_ms[2], s.wait_max[2]);
    }
    LOG_INFO(Render_Vulkan,
             "Probe: game threads blocked reading GPU-written memory {} times, {:.1f} ms total, "
             "from {} code sites",
             s.fault_n, s.fault_ms, s.faults.size());
    std::vector<std::pair<u64, FaultSite*>> sites;
    for (auto& [rip, site] : s.faults) {
        sites.emplace_back(rip, &site);
    }
    std::sort(sites.begin(), sites.end(),
              [](const auto& a, const auto& b) { return a.second->ms > b.second->ms; });
    for (size_t i = 0; i < sites.size() && i < 10; ++i) {
        const auto& [rip, site] = sites[i];
        LOG_INFO(Render_Vulkan,
                 "Probe:   read at {} (caller {}) on {}: {} times, {:.1f} ms, max {:.1f} ms, last "
                 "address {:#x}",
                 Where(rip), Where(site->caller), site->thread, site->count, site->ms, site->max_ms,
                 site->last_address);
    }
    LOG_INFO(Render_Vulkan, "Probe: {} image readbacks of {} different images", s.image_n, s.images.size());
    if (s.async_image_n != 0) {
        LOG_INFO(Render_Vulkan,
                 "Probe: {} single-pixel render target readbacks not waited for or skipped (last "
                 "{:#x}, {} bits)",
                 s.async_image_n, s.async_image_last, s.async_image_bits);
    }
    std::vector<std::pair<u64, std::tuple<u64, u32, u32, u32, bool>>> imgs;
    for (auto& [key, count] : s.images) {
        imgs.emplace_back(count, key);
    }
    std::sort(imgs.begin(), imgs.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    for (size_t i = 0; i < imgs.size() && i < 8; ++i) {
        const auto& [count, key] = imgs[i];
        const auto& [addr, w, h, bits, storage] = key;
        LOG_INFO(Render_Vulkan, "Probe:   image {:#x} {}x{} {} bits ({}): {} readbacks", addr, w, h, bits,
                 storage ? "storage" : "render target", count);
    }
    if (g_watch_state.load() == 0) {
        u64 best_address = 0;
        u64 best_count = 0;
        for (const auto& [key, count] : s.images) {
            const auto& [addr, w, h, bits, storage] = key;
            if (w == 1 && h == 1 && !storage && count > best_count) {
                best_address = addr;
                best_count = count;
            }
        }
        if (best_count >= 200) {
            g_watch_state.store(1);
            g_watch_address.store(best_address);
            LOG_INFO(Render_Vulkan,
                     "Probe watch: arming a read/write watch on {:#x} (read back {} times in this "
                     "period) on every thread for 2 minutes",
                     best_address, best_count);
            StartReadWatch(best_address);
        }
    }
    if (g_watch_state.load() != 0) {
        LOG_INFO(Render_Vulkan, "Probe watch: {:#x} accessed {} times so far ({})",
                 g_watch_address.load(), g_watch_total.load(),
                 g_watch_state.load() == 1 ? "watching" : "finished");
        for (int i = 0; i < 4; ++i) {
            if (const u64 va = g_watch_slot_address[i].load(); va != 0) {
                LOG_INFO(Render_Vulkan, "Probe watch:   address {:#x}: {} accesses", va,
                         g_watch_slot_hits[i].load());
            }
        }
        LOG_INFO(Render_Vulkan, "Probe watch:   self-test read {}",
                 g_watch_selftest.load() != 0 ? "done (its access should be listed below)"
                                              : "not done yet");
        for (auto& hit : g_watch_hits) {
            const u64 rip = hit.rip.load();
            if (rip == 0) {
                break;
            }
            LOG_INFO(Render_Vulkan, "Probe watch:   from {} on {}: {} times", Where(rip),
                     ThreadNameOf(hit.tid.load()), hit.count.load());
        }
    }
    if (const u64 reads = g_pixel_reads.exchange(0); reads != 0 ||
                                                      g_pixel_outcomes[4].load() != 0) {
        u64 n[5];
        u32 f[5];
        for (int i = 0; i < 5; ++i) {
            n[i] = g_pixel_outcomes[i].exchange(0);
            f[i] = g_pixel_flags[i].load();
        }
        LOG_INFO(Render_Vulkan,
                 "Probe: {} buffer bindings read a kept single-pixel render target: {} copied on "
                 "the GPU (flags {:#x}), {} did not cover the pixel, {} found no image, {} skipped "
                 "as not newer (flags {:#x}); {} re-uploads of the kept pixel from guest memory "
                 "(flags {:#x})",
                 reads, n[0], f[0], n[1], n[2], n[3], f[3], n[4], f[4]);
    }
    if (!s.image_events.empty()) {
        std::vector<std::pair<u64, decltype(s.image_events)::key_type>> events;
        for (const auto& [key, count] : s.image_events) {
            events.emplace_back(count, key);
        }
        std::sort(events.begin(), events.end(),
                  [](const auto& a, const auto& b) { return a.first > b.first; });
        LOG_INFO(Render_Vulkan,
                 "Probe: images created or freed at 1x1 render target addresses: {} kinds",
                 events.size());
        for (size_t i = 0; i < events.size() && i < 12; ++i) {
            const auto& [count, key] = events[i];
            const auto& [registered, line, address, w, h, bits, format, tiled, usage, flags] = key;
            LOG_INFO(Render_Vulkan,
                     "Probe:   {} at texture_cache line {}: {:#x} {}x{} {} bits, Vulkan format "
                     "{}, tiled {}, usage {:#x} (1 texture, 2 storage, 4 render target), flags "
                     "{:#x}: {} times",
                     registered ? "created" : "freed", line, address, w, h, bits, format, tiled,
                     usage, flags, count);
        }
        s.image_events.clear();
    }
    if (!s.backing_reads.empty()) {
        std::vector<std::pair<u64, decltype(s.backing_reads)::key_type>> reads;
        for (const auto& [key, count] : s.backing_reads) {
            reads.emplace_back(count, key);
        }
        std::sort(reads.begin(), reads.end(),
                  [](const auto& a, const auto& b) { return a.first > b.first; });
        LOG_INFO(Render_Vulkan, "Probe: guest RAM copies to the GPU covering a 1x1 render target: "
                                "{} kinds",
                 reads.size());
        for (size_t i = 0; i < reads.size() && i < 10; ++i) {
            const auto& [count, key] = reads[i];
            const auto& [site, pixel, address, size, written, texel] = key;
            static constexpr const char* Sites[] = {"?", "read-only stream buffer",
                                                    "upload for an image", "buffer upload"};
            LOG_INFO(Render_Vulkan,
                     "Probe:   {} of {:#x}+{:#x} (covers pixel {:#x}), written {}, texel {}: "
                     "{} times",
                     Sites[site], address, size, pixel, written, texel, count);
        }
        s.backing_reads.clear();
    }
    if (s.eop_n != 0) {
        LOG_INFO(Render_Vulkan,
                 "Probe: {} end-of-pipe fences signalled when the GPU got there, on average "
                 "{:.2f} ms after being read (max {:.1f})",
                 s.eop_n, s.eop_ms / s.eop_n, s.eop_max);
        s.eop_n = 0;
        s.eop_ms = s.eop_max = 0.0;
    }
    LOG_INFO(Render_Vulkan, "Probe: {} new pipelines, GPU thread spent {:.1f} ms creating or waiting for them (max {:.1f})", s.compiles,
             s.compile_ms, s.compile_max);

    s.period_start = now;
    iv.clear();
    s.spikes = 0;
    for (int k = 0; k < 3; ++k) {
        s.wait_ms[k] = s.wait_max[k] = 0.0;
        s.wait_n[k] = 0;
    }
    s.faults.clear();
    s.fault_ms = 0.0;
    s.fault_n = 0;
    s.images.clear();
    s.image_n = 0;
    s.async_image_n = 0;
    s.compiles = 0;
    s.compile_ms = s.compile_max = 0.0;
}

// the game submitted a frame (main video port)
inline void OnFlip() {
    if (!Enabled()) {
        return;
    }
    const auto now = Clock::now();
    auto& s = Get();
    std::scoped_lock lk{s.mutex};
    if (s.last_flip != Clock::time_point{}) {
        const double interval = Ms(now - s.last_flip);
        s.intervals.push_back(interval);
        if (interval > 25.0) {
            ++s.spikes;
            if (s.spikes_logged < 300) {
                ++s.spikes_logged;
                LOG_INFO(Render_Vulkan,
                         "Probe spike: frame took {:.1f} ms. GPU thread waited {:.1f} ms on image "
                         "readbacks ({}) and {:.1f} ms on buffer readbacks ({}); game threads "
                         "blocked {:.1f} ms on {} reads of GPU memory (longest {:.1f} ms at {}); "
                         "{} new pipelines ({:.1f} ms)",
                         interval, s.frame_wait_ms[0], s.frame_wait_n[0], s.frame_wait_ms[1],
                         s.frame_wait_n[1], s.frame_fault_ms, s.frame_faults,
                         s.frame_fault_top_ms,
                         s.frame_faults ? Where(s.frame_fault_top_rip) : std::string{"-"},
                         s.frame_compiles, s.frame_compile_ms);
            }
        }
    }
    s.last_flip = now;
    for (int k = 0; k < 3; ++k) {
        s.frame_wait_ms[k] = 0.0;
        s.frame_wait_n[k] = 0;
    }
    s.frame_fault_ms = s.frame_fault_top_ms = 0.0;
    s.frame_faults = 0;
    s.frame_fault_top_rip = 0;
    s.frame_compiles = 0;
    s.frame_compile_ms = 0.0;
    if (now - s.period_start >= std::chrono::seconds{10}) {
        Report(s, now);
    }
}

} // namespace Common::FarpointProbe
