// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/memory_patcher.h"

#include "core/libraries/error_codes.h"
#include "core/libraries/kernel/time.h"
#include "core/libraries/libs.h"
#include "core/libraries/move/move.h"
#include "core/libraries/vr_tracker/tracker_compat.h"
#include "core/libraries/vr_tracker/recalibration_state.h"
#include "core/libraries/vr_tracker/virtual_camera_result.h"
#include "core/libraries/vr_tracker/vr_tracker.h"
#include "core/libraries/vr_tracker/vr_tracker_error.h"
#include "core/memory.h"
#include "core/vr/vr_runtime.h"
#include "video_core/amdgpu/liverpool.h"

namespace Common {
extern std::atomic<int> g_cmask_fill; // video_core/buffer_cache/buffer_cache.cpp
// video_core/renderer_vulkan/vk_rasterizer.cpp
extern std::atomic<int> g_partial_stencil_clears;
extern std::atomic<bool> g_relax_depth_equal;
extern std::atomic<u32> g_frame_capture_requests;
extern std::atomic<u32> g_skip_draws;
extern std::atomic<u32> g_view_dump_requests;
extern std::atomic<int> g_full_size_textures; // video_core/texture_cache/texture_cache.cpp
extern std::atomic<u32> g_texture_capture_requests;
extern std::atomic<int> g_top_level_class;
extern std::atomic<u32> g_texture_refresh_requests;
extern std::atomic<float> g_upscale_lod_bias;
} // namespace Common

namespace Vulkan::FarpointDlss { // video_core/renderer_vulkan/vk_farpoint_dlss.cpp
int Mode();
void SetMode(int mode);
bool JitterWanted();
int JitterFlip();
void SetJitterFlip(int flip);
void RequestCapture();
float UpscaleRatio();
void SetOutputSize(u32 width, u32 height);
bool SpatialControl();
void ToggleSpatialControl();
} // namespace Vulkan::FarpointDlss

namespace Libraries::VrTracker {

static bool g_library_initialized = false;

// Internal memory
static void* g_garlic_memory_pointer = nullptr;
static u32 g_garlic_size = 0;
static void* g_onion_memory_pointer = nullptr;
static u32 g_onion_size = 0;
static void* g_work_memory_pointer = nullptr;
static u32 g_work_size = 0;

// Registered handles
// The DualShock 4s registered, in the order they were: the first is the player's, the one the
// host tracks. A console's tracker tells up to four apart by the colour of their light bars;
// a title registers the controller of every player logged in.
struct PadRegistration {
    s32 handle;
    OrbisVrTrackerLedColor color;
};
static std::vector<PadRegistration> g_pads;
static std::mutex g_pads_mutex;
static std::mutex g_moves_mutex;
static std::array<s32, 2> g_move_handles{-1, -1};
static bool IsRegisteredMove(s32 handle) {
    std::scoped_lock lock{g_moves_mutex};
    return handle >= 0 && std::ranges::find(g_move_handles, handle) != g_move_handles.end();
}
static s32 g_gun_handle = -1;
static s32 g_hmd_handle = -1;

/// The registration of a DualShock 4 handle, if it is one.
static std::optional<PadRegistration> FindPad(s32 handle) {
    std::scoped_lock lock{g_pads_mutex};
    for (const PadRegistration& pad : g_pads) {
        if (pad.handle == handle) {
            return pad;
        }
    }
    return std::nullopt;
}

/// Whether a handle is the player's controller, the one the host tracks.
static bool IsPlayersPad(s32 handle) {
    std::scoped_lock lock{g_pads_mutex};
    return !g_pads.empty() && g_pads.front().handle == handle;
}

static bool HeadsetConnected() {
    return Core::Vr::Runtime::Instance().IsHeadsetConnected();
}

// Asked to find a kind of device anew (sceVrTrackerRecalibrate), a console's tracker says for
// a moment that it is calibrating it, and then that it tracks it again. Titles wait for exactly
// that: ASTRO BOT Rescue Mission from its version 1.01 on asks for its controller to be found
// anew on the screen that has the player sit inside a silhouette, and stays there until it has
// seen the controller's status go from calibrating to anything else.
static constexpr u64 RecalibrationTime = 200'000;
static std::array<RecalibrationState, 4> g_recalibrations;
static std::mutex g_recalibrations_mutex;

static void BeginRecalibration(OrbisVrTrackerDeviceType device_type) {
    std::scoped_lock lock{g_recalibrations_mutex};
    g_recalibrations[device_type].Begin(
        Libraries::Kernel::sceKernelGetProcessTime() + RecalibrationTime);
}

/// Whether a result for a device of this kind is to say that it is being calibrated.
static bool IsRecalibrating(OrbisVrTrackerDeviceType device_type, u64 now, unsigned device = 0) {
    std::scoped_lock lock{g_recalibrations_mutex};
    return g_recalibrations[device_type].IsActive(now, device);
}

static void WritePose(OrbisVrTrackerPoseData& out, const Core::Vr::Pose& pose) {
    out.position_x = pose.position.x;
    out.position_y = pose.position.y;
    out.position_z = pose.position.z;
    out.orientation_x = pose.orientation.x;
    out.orientation_y = pose.orientation.y;
    out.orientation_z = pose.orientation.z;
    out.orientation_w = pose.orientation.w;
}

s32 PS4_SYSV_ABI sceVrTrackerQueryMemory(const OrbisVrTrackerQueryMemoryParam* param,
                                         OrbisVrTrackerQueryMemoryResult* result) {
    LOG_DEBUG(Lib_VrTracker, "called");
    if (param == nullptr || result == nullptr ||
        param->size != sizeof(OrbisVrTrackerQueryMemoryParam) ||
        (param->profile != OrbisVrTrackerProfile::ORBIS_VR_TRACKER_PROFILE_000 &&
         param->profile != OrbisVrTrackerProfile::ORBIS_VR_TRACKER_PROFILE_100) ||
        param->calibration_settings.pad_position >
            OrbisVrTrackerCalibrationMode::ORBIS_VR_TRACKER_CALIBRATION_AUTO ||
        // Hmd doesn't support auto calibration
        param->calibration_settings.hmd_position >
            OrbisVrTrackerCalibrationMode::ORBIS_VR_TRACKER_CALIBRATION_MANUAL ||
        param->calibration_settings.move_position >
            OrbisVrTrackerCalibrationMode::ORBIS_VR_TRACKER_CALIBRATION_AUTO ||
        param->calibration_settings.gun_position >
            OrbisVrTrackerCalibrationMode::ORBIS_VR_TRACKER_CALIBRATION_AUTO) {
        return ORBIS_VR_TRACKER_ERROR_ARGUMENT_INVALID;
    }

    // Setting move_position to ORBIS_VR_TRACKER_CALIBRATION_AUTO doubles required onion memory.
    u32 required_onion_size = ORBIS_VR_TRACKER_BASE_ONION_SIZE;
    if (param->calibration_settings.move_position ==
        OrbisVrTrackerCalibrationMode::ORBIS_VR_TRACKER_CALIBRATION_AUTO) {
        required_onion_size *= 2;
    }

    result->direct_memory_onion_size = required_onion_size;
    result->direct_memory_onion_alignment = ORBIS_VR_TRACKER_MEMORY_ALIGNMENT;
    result->direct_memory_garlic_size = ORBIS_VR_TRACKER_GARLIC_SIZE;
    result->direct_memory_garlic_alignment = ORBIS_VR_TRACKER_MEMORY_ALIGNMENT;
    result->work_memory_size = ORBIS_VR_TRACKER_WORK_SIZE;
    result->work_memory_alignment = ORBIS_VR_TRACKER_MEMORY_ALIGNMENT;

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerInit(const OrbisVrTrackerInitParam* param) {
    if (!param)
        return ORBIS_VR_TRACKER_ERROR_ARGUMENT_INVALID;
    OrbisVrTrackerInitParam compatible{};
    if (Common::ElfInfo::Instance().GameSerial() == "CUSA04508" && param->size == 144) {
        DecodeFarpointTrackerInit144(param, param->size, compatible);
        param = &compatible;
        LOG_INFO(Lib_VrTracker, "Using Farpoint's 144-byte tracker initialization ABI");
    }
    if (g_library_initialized) {
        return ORBIS_VR_TRACKER_ERROR_ALREADY_INITIALIZED;
    }

    // Calculate correct onion size for parameter checks
    u32 required_onion_size = ORBIS_VR_TRACKER_BASE_ONION_SIZE;
    if (param->calibration_settings.move_position == ORBIS_VR_TRACKER_CALIBRATION_AUTO) {
        required_onion_size *= 2;
    }

    // Parameter checks are fairly thorough here.
    if (param->size != sizeof(OrbisVrTrackerInitParam) ||
        // Check garlic memory parameters
        param->direct_memory_garlic == nullptr ||
        param->direct_memory_garlic_alignment != ORBIS_VR_TRACKER_MEMORY_ALIGNMENT ||
        param->direct_memory_garlic_size != ORBIS_VR_TRACKER_GARLIC_SIZE ||
        // Check onion memory parameters
        param->direct_memory_onion == nullptr ||
        param->direct_memory_onion_alignment != ORBIS_VR_TRACKER_MEMORY_ALIGNMENT ||
        param->direct_memory_onion_size != required_onion_size ||
        // Check work memory parameters
        param->work_memory == nullptr ||
        param->work_memory_alignment != ORBIS_VR_TRACKER_MEMORY_ALIGNMENT ||
        param->work_memory_size != ORBIS_VR_TRACKER_WORK_SIZE ||
        // Check compute queue parameters
        param->gpu_pipe_id >= AmdGpu::Liverpool::NumComputePipes ||
        param->gpu_queue_id >= AmdGpu::Liverpool::NumQueuesPerPipe ||
        // Check calibration settings
        param->calibration_settings.pad_position >
            OrbisVrTrackerCalibrationMode::ORBIS_VR_TRACKER_CALIBRATION_AUTO ||
        param->calibration_settings.hmd_position >
            OrbisVrTrackerCalibrationMode::ORBIS_VR_TRACKER_CALIBRATION_MANUAL ||
        param->calibration_settings.move_position >
            OrbisVrTrackerCalibrationMode::ORBIS_VR_TRACKER_CALIBRATION_AUTO ||
        param->calibration_settings.gun_position >
            OrbisVrTrackerCalibrationMode::ORBIS_VR_TRACKER_CALIBRATION_AUTO) {
        return ORBIS_VR_TRACKER_ERROR_ARGUMENT_INVALID;
    }

    // A valid allocation may span adjacent VMAs after memory protections split it.
    // Check every byte of the supplied range, rather than requiring one VMA to own it.
    auto* memory = Core::Memory::Instance();
    const auto mapped = [memory](const void* pointer, u64 size) {
        const auto start = reinterpret_cast<VAddr>(pointer);
        if (size == 0 || start > std::numeric_limits<VAddr>::max() - size)
            return false;
        const auto end = start + size;
        for (auto cursor = start; cursor < end;) {
            Libraries::Kernel::OrbisVirtualQueryInfo region{};
            const auto result = memory->VirtualQuery(cursor, 0, &region);
            if (result != 0 || !region.is_committed || region.start > cursor ||
                region.end <= cursor || region.protection == 0) {
                LOG_ERROR(Lib_VrTracker,
                          "Unmapped tracker memory start={:#x} size={:#x} cursor={:#x} result={} "
                          "region={:#x}-{:#x}",
                          start, size, cursor, result, region.start, region.end);
                return false;
            }
            cursor = std::min<VAddr>(region.end, end);
        }
        return true;
    };
    if (!mapped(param->direct_memory_garlic, param->direct_memory_garlic_size) ||
        !mapped(param->direct_memory_onion, param->direct_memory_onion_size) ||
        !mapped(param->work_memory, param->work_memory_size)) {
        return ORBIS_VR_TRACKER_ERROR_ARGUMENT_INVALID;
    }
    g_garlic_memory_pointer = param->direct_memory_garlic;
    g_garlic_size = param->direct_memory_garlic_size;
    g_onion_memory_pointer = param->direct_memory_onion;
    g_onion_size = param->direct_memory_onion_size;
    g_work_memory_pointer = param->work_memory;
    g_work_size = param->work_memory_size;

    // All initialization checks passed.
    LOG_INFO(Lib_VrTracker, "called, virtual headset connected = {}", HeadsetConnected());
    g_library_initialized = true;

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerRegisterDevice(const OrbisVrTrackerDeviceType device_type,
                                            const s32 handle) {
    LOG_TRACE(Lib_VrTracker, "redirected to sceVrTrackerRegisterDeviceInternal");
    return sceVrTrackerRegisterDeviceInternal(device_type, handle, -1, 0);
}

s32 PS4_SYSV_ABI sceVrTrackerRegisterDevice2(const OrbisVrTrackerDeviceType device_type,
                                             const s32 handle) {
    LOG_TRACE(Lib_VrTracker, "redirected to sceVrTrackerRegisterDeviceInternal");
    return sceVrTrackerRegisterDeviceInternal(device_type, handle, -1, 1);
}

s32 PS4_SYSV_ABI sceVrTrackerRegisterDeviceInternal(const OrbisVrTrackerDeviceType device_type,
                                                    const s32 handle, s32 unk0, s32 unk1) {
    LOG_DEBUG(Lib_VrTracker, "Register device_type = {}, handle = {}",
              static_cast<u32>(device_type), handle);
    if (!g_library_initialized) {
        return ORBIS_VR_TRACKER_ERROR_NOT_INIT;
    }
    if (device_type > OrbisVrTrackerDeviceType::ORBIS_VR_TRACKER_DEVICE_GUN || unk0 > 4) {
        return ORBIS_VR_TRACKER_ERROR_ARGUMENT_INVALID;
    }

    // Ignore handle handle validation for now, since most of that logic isn't really handled.
    switch (device_type) {
    case OrbisVrTrackerDeviceType::ORBIS_VR_TRACKER_DEVICE_HMD: {
        if (g_hmd_handle != -1) {
            return ORBIS_VR_TRACKER_ERROR_DEVICE_ALREADY_REGISTERED;
        }
        g_hmd_handle = handle;
        break;
    }
    case OrbisVrTrackerDeviceType::ORBIS_VR_TRACKER_DEVICE_DUALSHOCK4: {
        OrbisVrTrackerLedColor color;
        bool players;
        {
            std::scoped_lock lock{g_pads_mutex};
            for (const PadRegistration& pad : g_pads) {
                if (pad.handle == handle) {
                    return ORBIS_VR_TRACKER_ERROR_DEVICE_ALREADY_REGISTERED;
                }
            }
            if (g_pads.size() >= 4) {
                return ORBIS_VR_TRACKER_ERROR_DEVICE_ALREADY_REGISTERED;
            }
            if (unk0 >= 0) {
                color = static_cast<OrbisVrTrackerLedColor>(unk0);
            } else {
                // The first colour no other controller has.
                s32 free = 0;
                while (std::ranges::any_of(g_pads, [&](const PadRegistration& pad) {
                    return static_cast<s32>(pad.color) == free;
                })) {
                    ++free;
                }
                color = static_cast<OrbisVrTrackerLedColor>(free);
            }
            g_pads.push_back({handle, color});
            players = g_pads.size() == 1;
        }
        if (!players) {
            LOG_INFO(Lib_VrTracker,
                     "Controller {} registered as well: it is not the player's, and nothing "
                     "tracks it",
                     handle);
            break;
        }
        // The camera tells controllers apart by the colour of their light bar, so the system
        // sets it, and titles refer to it ("move the red light bar..."). The real controller
        // should show the same colour.
        static constexpr u8 Colours[5][3] = {
            {0, 0, 255}, {255, 0, 0}, {0, 255, 0}, {255, 0, 255}, {255, 255, 0}};
        const auto& colour = Colours[std::clamp<s32>(static_cast<s32>(color), 0, 4)];
        Core::Vr::Runtime::Instance().SetPadLight(colour[0], colour[1], colour[2]);
        break;
    }
    case OrbisVrTrackerDeviceType::ORBIS_VR_TRACKER_DEVICE_MOVE: {
        const auto hand = Libraries::Move::HandForHandle(handle);
        if (hand < 0)
            return ORBIS_VR_TRACKER_ERROR_ARGUMENT_INVALID;
        std::scoped_lock lock{g_moves_mutex};
        if (g_move_handles[hand] != -1)
            return ORBIS_VR_TRACKER_ERROR_DEVICE_ALREADY_REGISTERED;
        g_move_handles[hand] = handle;
        break;
    }
    case OrbisVrTrackerDeviceType::ORBIS_VR_TRACKER_DEVICE_GUN: {
        if (g_gun_handle != -1) {
            return ORBIS_VR_TRACKER_ERROR_DEVICE_ALREADY_REGISTERED;
        }
        g_gun_handle = handle;
        break;
    }
    default: {
        // Shouldn't be possible to hit this.
        UNREACHABLE();
    }
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerCpuProcess(const OrbisVrTrackerCpuProcessParam* param) {
    LOG_TRACE(Lib_VrTracker, "called");
    if (!g_library_initialized) {
        return ORBIS_VR_TRACKER_ERROR_NOT_INIT;
    }
    // Tracking is done by the host, there is no camera image to process.
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerGetPlayAreaWarningInfo(OrbisVrTrackerPlayAreaWarningInfo* info) {
    if (!info || info->size != sizeof(*info)) {
        return ORBIS_VR_TRACKER_ERROR_ARGUMENT_INVALID;
    }
    const auto size = info->size;
    *info = {};
    info->size = size;
    // The OpenXR runtime owns the physical play-area boundary. No PS camera distance
    // measurement is available, so leave distance validity false.
    return ORBIS_OK;
}

// Farpoint, a left hand of its own.
//
// The title asks its engine for a pose per hand, but both of the engine's tracked-controller
// sources ignore the hand and answer with the one device they follow (the Aim controller), so
// the left hand has nowhere to be but on the gun. Three of the title's own virtual-table
// entries are pointed at the functions below (nothing is written to any game object):
//  - the pose query of each source: a request for the left hand runs the title's own
//    conversion on a private copy of the source, with the left controller in the gun's place;
//  - the tick of the title's hand component: decides whether the left hand mesh rides the left
//    controller or holds the gun's foregrip, using the title's own attach functions.
// Addresses are those of CUSA04508 01.xx as decompiled (image base 0) and are each checked
// before anything is changed.
namespace FarpointLeftHand {

struct BuildOffsets {
    const char* version_name;
    u64 PadPoseSlot;
    u64 PadPoseFn;
    u64 GunPoseSlot;
    u64 GunPoseFn;
    u64 TickSlot;
    u64 TickFn;
    u64 ConvertFn;
    u64 IsDetachedFn;
    u64 AttachLeftHandFn;
    u64 AttachToComponentFn;
    u64 KeepRelativeRules;
    u64 TrackedCharacterClass;
    u64 AttachScript;
    u64 AttachExec;
    u64 DetachScript;
    u64 DetachExec;
    u64 GripPlaceScript;
    u64 GripPlaceExec;
    u64 HandPlaceExec;
    u64 WristScript;
    u64 WristExec;
    u64 IsDetachedScript;
    u64 IsDetachedExec;
    u64 WeaponUpdateScript;
    u64 WeaponUpdateExec;
    u64 IsLeftHandedScript;
    u64 IsLeftHandedExec;
    u64 FNameCtor;
    u64 PlaceHandFn;
    u64 PlaceGripFn;
    u64 PlayerDamageSlot;
    u64 PlayerDamageFn;
    u64 EnemyDamageSlots[2];
    u64 EnemyDamageFn;
    u64 HeatTickSlot;
    u64 HeatTickFn;
    u64 Manager;
    u64 JitterCompare;
    u64 SettingPointer;
    u64 ShadowScalePointer;
    u64 PreRenderSlot;
    u64 PreRenderFn;
    u64 FrustumFn;
    u64 ShadowFitCallSite;
    u64 ShadowFitFn;
    u64 ShadowFitSpare;
    u64 ShadowCasterVolumeFn;
    u64 EitherEyeBoxTestFn;
    u64 EitherEyeSpare;
    std::array<u64, 4> EitherEyeCallSites;
    u64 CutsceneTickSlot;
    u64 CutsceneTickFn;
    u64 CutsceneAppDelta;
};

constexpr BuildOffsets kOffsets100{
    "v01.00",
    0x47391d8, 0x34431a0, // PadPoseSlot, PadPoseFn
    0x47394c8, 0x3445790, // GunPoseSlot, GunPoseFn
    0x44be170, 0x11e4d0,  // TickSlot, TickFn
    0x2a14d40,            // ConvertFn
    0x162680,             // IsDetachedFn
    0x15b420,             // AttachLeftHandFn
    0x1a7cc70,            // AttachToComponentFn
    0x4b2afd0,            // KeepRelativeRules
    0x47676c0,            // TrackedCharacterClass
    0x4769600, 0x1b1b80,  // AttachScript, AttachExec
    0x4769640, 0x1b1d90,  // DetachScript, DetachExec
    0x47696d0, 0x1b23c0,  // GripPlaceScript, GripPlaceExec
    0x1b22c0,             // HandPlaceExec
    0x47696f8, 0x1b2700,  // WristScript, WristExec
    0x4769790, 0x1b2f10,  // IsDetachedScript, IsDetachedExec
    0x47698d8, 0x1b3f60,  // WeaponUpdateScript, WeaponUpdateExec
    0x47697a0, 0x1b2f70,  // IsLeftHandedScript, IsLeftHandedExec
    0x50b3f0,             // FNameCtor
    0x16bdc0,             // PlaceHandFn
    0x16a8e0,             // PlaceGripFn
    0x44c7ac0, 0x167f70,  // PlayerDamageSlot, PlayerDamageFn
    {0x44b1210, 0x44c65b0}, 0xb3a90, // EnemyDamageSlots, EnemyDamageFn
    0x44ae978, 0xaaf90,   // HeatTickSlot, HeatTickFn
    0x4770558,            // Manager
    0x00FE6DA6,           // JitterCompare
    0x4ae0510,            // SettingPointer
    0x4b25e18,            // ShadowScalePointer
    0x4739ed0, 0x344eef0, 0x1ad4f20, // PreRenderSlot, PreRenderFn, FrustumFn
    0x1a4a1ec, 0x1a4b160, 0x1a4b150, 0x1a4bb70, // ShadowFit
    0x1ad4b10, 0x1031b12, {0x1031e26, 0x10321b2, 0x10324c1, 0x103277a}, // EitherEye
    0x45b0188, 0x16e5130, 0x4749120, // Cutscene
};

constexpr BuildOffsets kOffsets108{
    "v01.08",
    0x47e5f98, 0x34c7660, // PadPoseSlot, PadPoseFn
    0x47e6288, 0x34c9cf0, // GunPoseSlot, GunPoseFn
    0x45718d8, 0x150200,  // TickSlot, TickFn
    0x2b2bae0,            // ConvertFn
    0x17c660,             // IsDetachedFn
    0x1743f0,             // AttachLeftHandFn
    0x1af4d60,            // AttachToComponentFn
    0x4bd8b40,            // KeepRelativeRules
    0x4813f08,            // TrackedCharacterClass
    0x48162c8, 0x1e6910,  // AttachScript, AttachExec
    0x4816308, 0x1e6b20,  // DetachScript, DetachExec
    0x48163d8, 0x1e7420,  // GripPlaceScript, GripPlaceExec
    0x1e7320,             // HandPlaceExec
    0x4816400, 0x1e7760,  // WristScript, WristExec
    0x48164a0, 0x1e7f70,  // IsDetachedScript, IsDetachedExec
    0x4816668, 0x1e95f0,  // WeaponUpdateScript, WeaponUpdateExec
    0x48164b0, 0x1e7fd0,  // IsLeftHandedScript, IsLeftHandedExec
    0x5791f0,             // FNameCtor
    0x187d20,             // PlaceHandFn
    0x186840,             // PlaceGripFn
    0x4570d20, 0x183ac0,  // PlayerDamageSlot, PlayerDamageFn
    {0x4559f68, 0x456f7f8}, 0xb7990, // EnemyDamageSlots, EnemyDamageFn
    0x45576c0, 0xae420,   // HeatTickSlot, HeatTickFn
    0x481d7f8,            // Manager
    0x01053326,           // JitterCompare
    0x4b89998,            // SettingPointer
    0x4bd3958,            // ShadowScalePointer
    0x47e6c90, 0x34d3350, 0x1b4d070, // PreRenderSlot, PreRenderFn, FrustumFn
    0x1ac1c4c, 0x1ac2bc0, 0x1ac2bb0, 0x1ac35d0, // ShadowFit
    0x1b4cc60, 0x10890b2, {0x10893c6, 0x1089752, 0x1089a61, 0x1089d1a}, // EitherEye
    0x465c868, 0x175d210, 0x47f5120, // Cutscene
};

static const BuildOffsets* g_offsets = &kOffsets100;

static const BuildOffsets& SelectOffsets(u64 base) {
    static std::atomic<bool> selected{false};
    if (selected.load(std::memory_order_acquire) || base == 0) {
        return *g_offsets;
    }
    const auto read_u64 = [](u64 addr) {
        u64 v{};
        std::memcpy(&v, reinterpret_cast<const void*>(addr), sizeof(v));
        return v;
    };
    const auto matches = [&](const BuildOffsets& o) {
        return read_u64(base + o.PadPoseSlot) == base + o.PadPoseFn &&
               read_u64(base + o.GunPoseSlot) == base + o.GunPoseFn &&
               read_u64(base + o.TickSlot) == base + o.TickFn;
    };
    if (matches(kOffsets100)) {
        g_offsets = &kOffsets100;
    } else if (matches(kOffsets108)) {
        g_offsets = &kOffsets108;
    }
    selected.store(true, std::memory_order_release);
    LOG_INFO(Lib_VrTracker, "Farpoint build offsets selected: {} (base {:#x})",
             g_offsets->version_name, base);
    return *g_offsets;
}

using PoseFn = u64(PS4_SYSV_ABI*)(u8* self, s32 index, u32 hand, void* orientation,
                                  void* position);
using TickFnT = void(PS4_SYSV_ABI*)(u8* self, float delta, s32 type, void* tick_function);
using ConvertFnT = void(PS4_SYSV_ABI*)(u64 unused, const u8* entry, u8* out, s64 prediction,
                                       u8 flag);
using CharacterFn = u64(PS4_SYSV_ABI*)(u8* character);
using AttachFn = u64(PS4_SYSV_ABI*)(u8* child, u8* parent, const u8* rules, u64 socket);
using ExecFn = void(PS4_SYSV_ABI*)(u8* context, u8* frame, void* result);
using SocketTransformFn = void(PS4_SYSV_ABI*)(void* out, u8* self, u64 name, s32 space);

/// Who has the left hand: the title (as shipped), the left controller, or the gun because the
/// player holds it there.
enum class Mode : u32 { Title, Free, Holding };
static std::atomic<Mode> g_mode{Mode::Title};
static std::atomic<u8*> g_owner{nullptr};
static std::atomic<s64> g_mode_time{0};
static s64 NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
/// The mode, for the character the hand component last ticked on, while it still ticks.
static Mode ModeFor(const u8* character) {
    if (character == nullptr || character != g_owner.load() ||
        NowMs() - g_mode_time.load() > 500) {
        return Mode::Title;
    }
    return g_mode.load();
}

static thread_local bool t_left_request = false;
static thread_local const u8* t_entry = nullptr;
static PoseFn g_pad_pose = nullptr;
static PoseFn g_gun_pose = nullptr;
static TickFnT g_tick = nullptr;
static u64 g_base = 0;
// How far the left controller's place is pulled in, in its parent's axes (centimetres), so the
// hand stays on the end of the arm when the player reaches further than the arm is long.
static std::array<std::atomic<float>, 3> g_reach_shift{};
static std::atomic<u64> g_left_answers{};
static std::atomic<u64> g_left_misses{};

static bool ParseVec3(const char* name, Core::Vr::Vec3& out) {
    const char* value = std::getenv(name);
    float x = 0.0f, y = 0.0f, z = 0.0f;
    if (!value || std::sscanf(value, "%f,%f,%f", &x, &y, &z) != 3) {
        return false;
    }
    out = {x, y, z};
    return true;
}

static Core::Vr::Quat AxisAngle(float x, float y, float z, float degrees) {
    const float half = degrees * 0.00872664626f;
    const float s = std::sin(half);
    return {x * s, y * s, z * s, std::cos(half)};
}

struct Settings {
    int level = 2;
    Core::Vr::Vec3 hand_offset{};
    Core::Vr::Vec3 hand_degrees{-45.0f, 0.0f, 0.0f};
    Core::Vr::Quat hand_rotation{0.0f, 0.0f, 0.0f, 1.0f};
    // Where the left controller was at seven grip presses on the foregrip, in the gun's axes.
    bool open_hand = true;
    float reach = 0.98f;        ///< Share of the arm's length the hand may be from the shoulder.
    bool controller_outline = false;
    Core::Vr::Vec3 foregrip{-0.073f, -0.163f, 0.131f};
    float radius = 0.13f;
};

static const Settings& Config() {
    static const Settings settings = [] {
        Settings s;
        if (const char* value = std::getenv("SHADPS4_FARPOINT_LEFT_HAND")) {
            s.level = std::clamp(std::atoi(value), 0, 2);
        }
        ParseVec3("SHADPS4_FARPOINT_LEFT_OFFSET", s.hand_offset);
        ParseVec3("SHADPS4_FARPOINT_LEFT_ROTATION", s.hand_degrees);
        // Pitch about X (negative tips the fingers down), then yaw about Y, then roll about Z,
        // in the controller's own axes.
        s.hand_rotation = Core::Vr::Normalize(Core::Vr::Multiply(
            Core::Vr::Multiply(AxisAngle(0.0f, 1.0f, 0.0f, s.hand_degrees.y),
                               AxisAngle(1.0f, 0.0f, 0.0f, s.hand_degrees.x)),
            AxisAngle(0.0f, 0.0f, 1.0f, s.hand_degrees.z)));
        if (const char* value = std::getenv("SHADPS4_FARPOINT_LEFT_HAND_POSE")) {
            s.open_hand = std::strcmp(value, "grip") != 0;
        }
        if (const char* value = std::getenv("SHADPS4_FARPOINT_LEFT_REACH")) {
            const float reach = static_cast<float>(std::atof(value));
            s.reach = reach >= 0.5f && reach <= 1.5f ? reach : 0.0f; // 0 turns the limit off
        }
        if (const char* value = std::getenv("SHADPS4_FARPOINT_CONTROLLER_OUTLINE")) {
            s.controller_outline = std::strcmp(value, "1") == 0;
        }
        ParseVec3("SHADPS4_FARPOINT_FOREGRIP", s.foregrip);
        if (const char* value = std::getenv("SHADPS4_FARPOINT_GRAB_RADIUS")) {
            const float radius = static_cast<float>(std::atof(value));
            if (radius > 0.01f && radius < 2.0f) {
                s.radius = radius;
            }
        }
        LOG_INFO(Lib_VrTracker,
                 "Farpoint left hand: level {}, offset ({:.3f}, {:.3f}, {:.3f}), rotation "
                 "({:.1f}, {:.1f}, {:.1f}), foregrip ({:.3f}, {:.3f}, {:.3f}), grab radius "
                 "{:.3f}",
                 s.level, s.hand_offset.x, s.hand_offset.y, s.hand_offset.z, s.hand_degrees.x,
                 s.hand_degrees.y, s.hand_degrees.z, s.foregrip.x,
                 s.foregrip.y, s.foregrip.z, s.radius);
        return s;
    }();
    return settings;
}

/// The left controller, placed as the hand mesh wants it.
static Core::Vr::DeviceState LeftDevice() {
    Core::Vr::DeviceState state = Core::Vr::Runtime::Instance().GetMove(0).device;
    const auto& config = Config();
    const Core::Vr::Vec3 shift = Core::Vr::Rotate(state.pose.orientation, config.hand_offset);
    state.pose.position.x += shift.x;
    state.pose.position.y += shift.y;
    state.pose.position.z += shift.z;
    state.pose.orientation =
        Core::Vr::Normalize(Core::Vr::Multiply(state.pose.orientation, config.hand_rotation));
    return state;
}

struct HandInputs {
    bool tracked{};
    bool grip{};
    bool gun_tracked{};
    float distance{};
    Core::Vr::Vec3 local{}; ///< The left controller as seen from the gun, in the gun's axes.
};

static HandInputs ReadInputs() {
    auto& runtime = Core::Vr::Runtime::Instance();
    const auto left = runtime.GetMove(0);
    const auto gun = runtime.GetTrackedPad();
    HandInputs in;
    in.tracked = left.connected && left.device.tracked;
    in.grip = (left.buttons & 0x04) != 0;
    in.gun_tracked = gun.tracked;
    const Core::Vr::Vec3 delta{left.device.pose.position.x - gun.pose.position.x,
                               left.device.pose.position.y - gun.pose.position.y,
                               left.device.pose.position.z - gun.pose.position.z};
    in.local = Core::Vr::Rotate(Core::Vr::Conjugate(gun.pose.orientation), delta);
    const auto& grip_point = Config().foregrip;
    in.distance = std::sqrt((in.local.x - grip_point.x) * (in.local.x - grip_point.x) +
                            (in.local.y - grip_point.y) * (in.local.y - grip_point.y) +
                            (in.local.z - grip_point.z) * (in.local.z - grip_point.z));
    return in;
}

/// Stands in for the title's tracker object on the private copy: the same query, answered by
/// the title's own conversion with the left controller behind it.
static void PS4_SYSV_ABI FakeTrackerResult(void* self, s32 slot, u8* out, u8 fresh, u8 flag) {
    std::memset(out, 0, 0x114);
    if (t_entry == nullptr || g_base == 0) {
        return;
    }
    t_left_request = true;
    reinterpret_cast<ConvertFnT>(g_base + g_offsets->ConvertFn)(0, t_entry, out, 0, 0);
    t_left_request = false;
}
static void PS4_SYSV_ABI FakeTrackerUnused() {}
static void* const g_fake_vtable[8] = {
    reinterpret_cast<void*>(&FakeTrackerUnused), reinterpret_cast<void*>(&FakeTrackerUnused),
    reinterpret_cast<void*>(&FakeTrackerUnused), reinterpret_cast<void*>(&FakeTrackerResult),
    reinterpret_cast<void*>(&FakeTrackerUnused), reinterpret_cast<void*>(&FakeTrackerUnused),
    reinterpret_cast<void*>(&FakeTrackerUnused), reinterpret_cast<void*>(&FakeTrackerUnused)};
static void* const* g_fake_tracker = g_fake_vtable;

template <typename T>
static T Read(const u8* address) {
    T value;
    std::memcpy(&value, address, sizeof(T));
    return value;
}

static u64 LeftPose(PoseFn original, u8* self, s32 index, u32 hand, void* orientation,
                    void* position) {
    if ((hand & 0xff) != 0 || Config().level == 0 || index < 0 || index > 3) {
        return original(self, index, hand, orientation, position);
    }
    // The source's own conditions for having a tracked device in this place.
    const u8* place = self + 0x1610 + static_cast<s64>(index) * 0x20;
    const s32 slot = Read<s32>(place + 0x10);
    u8* const tracker = Read<u8*>(self + 0x1698);
    if (Read<s32>(place + 0x8) != index || slot < 0 || slot > 7 || place[0x4] == 0 ||
        tracker == nullptr) {
        return original(self, index, hand, orientation, position);
    }
    const u8* entry = tracker + 0x30 + static_cast<s64>(slot) * 0x130;
    if (entry[0] == 0) {
        return original(self, index, hand, orientation, position);
    }

    // A private copy: the title's function keeps a history for smoothing and the last good
    // position in the object, and those belong to the gun.
    constexpr size_t ObjectSize = 0x16b0;
    alignas(32) static thread_local u8 shadow[ObjectSize + 0x20];
    std::memcpy(shadow, self, ObjectSize);
    shadow[0x10] = 0;                                  // not smoothing
    std::memset(shadow + 0x24, 0, 4);                  // smoothing length
    std::memset(shadow + 0x2c, 0, 4);                  // smoothing run-on
    void* fake = &g_fake_tracker;
    std::memcpy(shadow + 0x1698, &fake, sizeof(fake)); // tracker object
    std::memset(shadow + 0x16a0, 0, 8);                // and no reference count to touch
    t_entry = entry;
    const u64 result = original(shadow, index, hand, orientation, position);
    t_entry = nullptr;
    if ((result & 0xff) != 0 && position != nullptr) {
        float at[3];
        std::memcpy(at, position, sizeof(at));
        for (int i = 0; i < 3; ++i) {
            at[i] += g_reach_shift[i].load(std::memory_order_relaxed);
        }
        std::memcpy(position, at, sizeof(at));
    }
    ((result & 0xff) != 0 ? g_left_answers : g_left_misses).fetch_add(1);
    return result;
}

static u64 PS4_SYSV_ABI PadPoseHook(u8* self, s32 index, u32 hand, void* orientation,
                                    void* position) {
    return LeftPose(g_pad_pose, self, index, hand, orientation, position);
}
static u64 PS4_SYSV_ABI GunPoseHook(u8* self, s32 index, u32 hand, void* orientation,
                                    void* position) {
    return LeftPose(g_gun_pose, self, index, hand, orientation, position);
}

// The title's scripts decide for themselves when the hand goes on the gun or back to the body,
// and aim the arm at the gun's grip. While the hand is the player's, those four script calls are
// answered here instead: attach and detach do nothing, and the two that say where the arm should
// reach answer with where the hand mesh is.
static ExecFn g_attach_exec = nullptr;
static ExecFn g_detach_exec = nullptr;
static ExecFn g_grip_place_exec = nullptr;
static ExecFn g_wrist_exec = nullptr;
static ExecFn g_is_detached_exec = nullptr;
// How often each was asked while the hand was the player's: attach, detach, grip place, wrist,
// is-detached.
static std::array<std::atomic<u64>, 5> g_script_calls{};

/// What every native entry does once its parameters are read: step over the end marker.
static void FinishFrame(u8* frame) {
    u64 code = Read<u64>(frame + 0x20);
    code += code != 0 ? 1 : 0;
    std::memcpy(frame + 0x20, &code, sizeof(code));
}
static void PS4_SYSV_ABI AttachExecHook(u8* context, u8* frame, void* result) {
    if (ModeFor(context) == Mode::Free) {
        FinishFrame(frame);
        g_script_calls[0].fetch_add(1);
        return;
    }
    g_attach_exec(context, frame, result);
}
static void PS4_SYSV_ABI DetachExecHook(u8* context, u8* frame, void* result) {
    if (ModeFor(context) != Mode::Title) {
        FinishFrame(frame);
        g_script_calls[1].fetch_add(1);
        return;
    }
    g_detach_exec(context, frame, result);
}
static void PS4_SYSV_ABI GripPlaceExecHook(u8* context, u8* frame, void* result) {
    if (ModeFor(context) == Mode::Free) {
        // The same two outputs, measured to the hand mesh instead of the gun's grip.
        g_script_calls[2].fetch_add(1);
        reinterpret_cast<ExecFn>(g_base + g_offsets->HandPlaceExec)(context, frame, result);
        return;
    }
    g_grip_place_exec(context, frame, result);
}
/// The engine's transform: rotation, then translation, then scale, 16 bytes each.
struct GameTransform {
    Core::Vr::Quat rotation;
    float translation[4];
    float scale[4];
};
static_assert(sizeof(GameTransform) == 0x30);

static void PS4_SYSV_ABI WristExecHook(u8* context, u8* frame, void* result) {
    u8* const hand = ModeFor(context) == Mode::Free ? Read<u8*>(context + 0x810) : nullptr;
    // The gun's mesh, as the title's own function finds it.
    u8* gun_mesh = nullptr;
    if (hand != nullptr && result != nullptr &&
        static_cast<s32>(context[0xaf8]) < Read<s32>(context + 0xba0)) {
        u8* const weapon =
            Read<u8*>(Read<const u8*>(context + 0xb98) + static_cast<u64>(context[0xaf8]) * 8);
        if (weapon != nullptr) {
            gun_mesh = reinterpret_cast<u8*>(
                Read<CharacterFn>(Read<const u8*>(weapon) + 0x608)(weapon));
        }
    }
    if (gun_mesh == nullptr) {
        g_wrist_exec(context, frame, result);
        return;
    }
    // The title asks the gun's mesh for its hand socket, measured from the gun (the actor that
    // owns the mesh), and its scripts carry that along with the gun. So the hand's place is
    // answered the same way: measured from the gun. Where the gun is follows from one of its
    // sockets asked both ways, in the world and from the gun.
    FinishFrame(frame);
    using NameFn = void(PS4_SYSV_ABI*)(u64* out, const char* text, s32 find_type);
    static std::atomic<u64> socket_name{0};
    u64 name = socket_name.load();
    if (name == 0) {
        reinterpret_cast<NameFn>(g_base + g_offsets->FNameCtor)(&name, "SecondaryHandAttachment", 1);
        socket_name.store(name);
    }
    const auto gun_socket = Read<SocketTransformFn>(Read<const u8*>(gun_mesh) + 0x3b8);
    const auto hand_socket = Read<SocketTransformFn>(Read<const u8*>(hand) + 0x3b8);
    alignas(16) GameTransform in_world{}, from_gun{}, hand_world{};
    gun_socket(&in_world, gun_mesh, name, 0);
    gun_socket(&from_gun, gun_mesh, name, 1);
    hand_socket(&hand_world, hand, 0, 0);
    const Core::Vr::Quat gun_turn = Core::Vr::Normalize(
        Core::Vr::Multiply(in_world.rotation, Core::Vr::Conjugate(from_gun.rotation)));
    const Core::Vr::Vec3 carried = Core::Vr::Rotate(
        gun_turn, {from_gun.translation[0], from_gun.translation[1], from_gun.translation[2]});
    const Core::Vr::Vec3 gun_at{in_world.translation[0] - carried.x,
                                in_world.translation[1] - carried.y,
                                in_world.translation[2] - carried.z};
    const Core::Vr::Quat back = Core::Vr::Conjugate(gun_turn);
    const Core::Vr::Vec3 place =
        Core::Vr::Rotate(back, {hand_world.translation[0] - gun_at.x,
                                hand_world.translation[1] - gun_at.y,
                                hand_world.translation[2] - gun_at.z});
    alignas(16) GameTransform answer = from_gun; // its scale
    answer.rotation = Core::Vr::Normalize(Core::Vr::Multiply(back, hand_world.rotation));
    answer.translation[0] = place.x;
    answer.translation[1] = place.y;
    answer.translation[2] = place.z;
    std::memcpy(result, &answer, sizeof(answer));
    if (g_script_calls[3].fetch_add(1) % 720 == 0) {
        LOG_INFO(Lib_VrTracker,
                 "Farpoint left hand wrist: gun socket from the gun ({:.1f}, {:.1f}, {:.1f}), in "
                 "the world ({:.1f}, {:.1f}, {:.1f}); hand in the world ({:.1f}, {:.1f}, "
                 "{:.1f}); answered ({:.1f}, {:.1f}, {:.1f}); scale {:.2f}",
                 from_gun.translation[0], from_gun.translation[1], from_gun.translation[2],
                 in_world.translation[0], in_world.translation[1], in_world.translation[2],
                 hand_world.translation[0], hand_world.translation[1],
                 hand_world.translation[2], place.x, place.y, place.z, from_gun.scale[0]);
    }
}
static void PS4_SYSV_ABI IsDetachedExecHook(u8* context, u8* frame, void* result) {
    // Only the hand's own animation asks this: detached is its relaxed pose, attached its
    // gripping one. Off the gun the true answer (detached) is given unless the gripping pose was
    // asked for (SHADPS4_FARPOINT_LEFT_HAND_POSE=grip).
    if (Config().open_hand || ModeFor(context) != Mode::Free || result == nullptr) {
        g_is_detached_exec(context, frame, result);
        return;
    }
    FinishFrame(frame);
    *static_cast<u8*>(result) = 0;
    g_script_calls[4].fetch_add(1);
}

// The arm. The body's animation script (PlayerMaleAnimBP, read from the cooked asset) lets the
// left arm go whenever the wrist is further from the shoulder than DetachArmLength or too far
// round to the side of the gun, a rule made for a rigid two-handed controller:
//     if (far || to the side) LeftArmAttached = false;
// While the hand is the player's, that one "false" in the script's code is made "true", so the
// arm always reaches for the wrist; otherwise it is put back. The place is found from a call
// the same script makes every frame a known distance further on,
//     CanLeftArmDetach = !Character.IsLeftHanded()
// followed directly by  CanRightArmDetach = Character.IsLeftHanded(),
// recognised by the script code around it. (Answering that call "left-handed" instead also
// keeps the arm, but makes the left hand the one the gun must stay with: the gun is then
// pulled after the left hand.)
static ExecFn g_is_left_handed_exec = nullptr;
static std::atomic<u64> g_arm_kept{};
static bool IsArmDetachSite(const u8* code) {
    // In memory: opcodes with 8-byte object pointers and 4-byte skip sizes between them.
    if (code == nullptr || code[0] != 0x16 || code[1] != 0x14 || code[2] != 0x00 ||
        code[11] != 0x68 || code[20] != 0x00 || code[29] != 0x16) {
        return false; // not: local = CallMath(function, local)
    }
    if (code[30] != 0x14 || code[31] != 0x01 || code[40] != 0x00) {
        return false; // not: member = local
    }
    if (code[49] != 0x14 || code[50] != 0x00 || code[59] != 0x19 || code[60] != 0x00 ||
        code[81] != 0x1c || code[90] != 0x16 || Read<u32>(code + 69) != 10) {
        return false; // not: local = object.Function()
    }
    if (code[91] != 0x14 || code[92] != 0x01 || code[101] != 0x00) {
        return false; // not: member = local
    }
    const u64 negated = Read<u64>(code + 3);
    const u64 answer = Read<u64>(code + 21);
    return negated != answer && Read<u64>(code + 41) == negated &&
           Read<u64>(code + 51) == answer && Read<u64>(code + 73) == answer &&
           Read<u64>(code + 102) == answer;
}
static void PS4_SYSV_ABI IsLeftHandedExecHook(u8* context, u8* frame, void* result) {
    // Offsets within the script's code as loaded: the end of the IsLeftHanded call, and the
    // statement "LeftArmAttached = false" (opcode, member, 8-byte pointer, value).
    constexpr s64 CallEnd = 10167;
    constexpr s64 Detach = 8620;
    u8* const code = Read<u8*>(frame + 0x20);
    if (context == g_owner.load() && IsArmDetachSite(code)) {
        u8* const statement = code - CallEnd + Detach;
        // if-not-jump just before it; "pop" and "LeftArmAttached = true" just after.
        if (statement[-14] == 0x07 && statement[0] == 0x14 && statement[1] == 0x01 &&
            (statement[10] == 0x28 || statement[10] == 0x27) && statement[11] == 0x4d &&
            statement[12] == 0x14 && statement[13] == 0x01 && statement[22] == 0x27 &&
            Read<u64>(statement + 2) == Read<u64>(statement + 14)) {
            // Also while the player holds the gun with it: the rule would otherwise let the
            // arm go when the gun is swung across it.
            const bool keep = ModeFor(context) != Mode::Title;
            statement[10] = keep ? 0x27 : 0x28;
            if (keep) {
                g_arm_kept.fetch_add(1);
            }
        } else {
            static bool told = false;
            if (!told) {
                told = true;
                LOG_WARNING(Lib_VrTracker,
                            "Farpoint left hand: the arm rule is not where it was expected in "
                            "the animation script; left as it is");
            }
        }
    }
    g_is_left_handed_exec(context, frame, result);
}

// When the right arm cannot reach where the controller is, the title's script holds the gun at
// the arm's reach (UpdateWeaponAttachment with "broken") and the title fades in an outline of
// the controller at its true place, on a flag that call sets and nothing else reads. The gun is
// still held at the arm's reach; the flag is cleared so that the outline stays away.
static ExecFn g_weapon_update_exec = nullptr;
static void PS4_SYSV_ABI WeaponUpdateExecHook(u8* context, u8* frame, void* result) {
    g_weapon_update_exec(context, frame, result);
    if (!Config().controller_outline && context != nullptr && context == g_owner.load()) {
        context[0xbad] = 0;
    }
}

/// Points one script function object at a function above. Its native entry is stored somewhere
/// in the object: found by value, and only changed if found exactly once.
static bool PointScript(u64 object_global, u64 exec, ExecFn hook, ExecFn& original,
                        const char* name) {
    u8* const object = Read<u8*>(reinterpret_cast<const u8*>(g_base + object_global));
    if (object == nullptr) {
        return false; // not made yet
    }
    const u64 expected = g_base + exec;
    int found = -1;
    int count = 0;
    for (int offset = 0x28; offset < 0x120; offset += 8) {
        if (Read<u64>(object + offset) == expected) {
            found = offset;
            ++count;
        }
    }
    const u64 target = reinterpret_cast<u64>(hook);
    if (count != 1 || (target & 1) != 0) {
        LOG_WARNING(Lib_VrTracker,
                    "Farpoint left hand: script function {} not as expected ({} matches); left "
                    "as it is",
                    name, count);
        return true; // do not try again
    }
    original = reinterpret_cast<ExecFn>(expected);
    std::memcpy(object + found, &target, sizeof(target));
    LOG_INFO(Lib_VrTracker, "Farpoint left hand: script function {} answered here (+{:#x})",
             name, found);
    return true;
}
static void InstallScripts() {
    static bool attach = false, detach = false, grip = false, wrist = false; // game thread
    static bool is_detached = false;
    static bool is_left_handed = false;
    static bool weapon_update = false;
    if (!weapon_update) {
        weapon_update = PointScript(g_offsets->WeaponUpdateScript, g_offsets->WeaponUpdateExec,
                                    &WeaponUpdateExecHook, g_weapon_update_exec,
                                    "UpdateWeaponAttachment");
    }
    if (!is_left_handed) {
        is_left_handed = PointScript(g_offsets->IsLeftHandedScript, g_offsets->IsLeftHandedExec,
                                     &IsLeftHandedExecHook, g_is_left_handed_exec, "IsLeftHanded");
    }
    if (!is_detached) {
        is_detached = PointScript(g_offsets->IsDetachedScript, g_offsets->IsDetachedExec,
                                  &IsDetachedExecHook, g_is_detached_exec, "IsDetachedLeftHand");
    }
    if (!attach) {
        attach = PointScript(g_offsets->AttachScript, g_offsets->AttachExec, &AttachExecHook,
                             g_attach_exec, "AttachLeftHand");
    }
    if (!detach) {
        detach = PointScript(g_offsets->DetachScript, g_offsets->DetachExec, &DetachExecHook,
                             g_detach_exec, "DetachLeftHand");
    }
    if (!grip) {
        grip = PointScript(g_offsets->GripPlaceScript, g_offsets->GripPlaceExec, &GripPlaceExecHook,
                           g_grip_place_exec, "GetLeftHandWeaponGripRelativeLocationAndRotation");
    }
    if (!wrist) {
        wrist = PointScript(g_offsets->WristScript, g_offsets->WristExec, &WristExecHook,
                            g_wrist_exec, "GetLeftWristTransform");
    }
}

// A census, for finding out what the title's scripts ask of the character each frame: every
// other script-callable function of the character is counted (by who has the hand) and then
// run as it is.
struct Native {
    const char* name;
    u64 object;
    u64 exec;
};
constexpr Native Natives[] = {
    {"ActivateScanner", 0x47695f0, 0x1b1ac0},
    {"AddLaserPointer", 0x47695f8, 0x1b1b60},
    {"AttachRightHand", 0x4769608, 0x1b1ba0},
    {"AttachWeaponsToMotionController", 0x4769610, 0x1b1bc0},
    {"CanPickupWeapon", 0x4769618, 0x1b1be0},
    {"ChangeWeaponClass", 0x4769620, 0x1b1c90},
    {"CheckWeaponSwitchPositionsCode", 0x4769628, 0x1b1d70},
    {"DetachRightHand", 0x4769648, 0x1b1db0},
    {"DoKnockOut", 0x4769650, 0x1b1dd0},
    {"DoReorient", 0x4769658, 0x1b1e00},
    {"DoRevivePostPossess", 0x4769660, 0x1b1e20},
    {"DoRevivePrePossess", 0x4769668, 0x1b1e50},
    {"EmptyWeaponSlot", 0x4769678, 0x1b1e80},
    {"GetBoneOffsetFromSurface", 0x4769688, 0x1b1eb0},
    {"GetChestToNeckTransform", 0x4769690, 0x1b20d0},
    {"GetControllerConfiguration", 0x4769698, 0x1b2150},
    {"GetControllerStickTurnFade", 0x47696a0, 0x1b2180},
    {"GetControllerStickTurnRate", 0x47696a8, 0x1b21b0},
    {"GetControllerStickTurnType", 0x47696b0, 0x1b21e0},
    {"GetHeadTransform", 0x47696b8, 0x1b2210},
    {"GetHeightAlpha", 0x47696c0, 0x1b2290},
    {"GetLeftHandRelativeLocationAndRotation", 0x47696c8, 0x1b22c0},
    {"GetLeftShoulderLocation", 0x47696d8, 0x1b24c0},
    {"GetLeftShoulderWorldLocation", 0x47696e0, 0x1b2570},
    {"GetLeftTriggerFingerValue", 0x47696e8, 0x1b2620},
    {"GetLeftWristOrientation", 0x47696f0, 0x1b2650},
    {"GetMaxHealth", 0x4769700, 0x1b2780},
    {"GetMeshTransform", 0x4769708, 0x1b27c0},
    {"GetMotionControllerTransform", 0x4769710, 0x1b2840},
    {"GetNeckToHeadTransform", 0x4769718, 0x1b28c0},
    {"GetNonSelectedWeapon", 0x4769720, 0x1b2940},
    {"GetRightHandRelativeLocationAndRotation", 0x4769728, 0x1b2970},
    {"GetRightHandWeaponGripRelativeLocationAndRotation", 0x4769730, 0x1b2a70},
    {"GetRightTriggerFingerValue", 0x4769738, 0x1b2b70},
    {"GetRightWristOrientation", 0x4769740, 0x1b2ba0},
    {"GetRightWristTransform", 0x4769748, 0x1b2c50},
    {"GetScale", 0x4769750, 0x1b2cd0},
    {"GetSelectedWeapon", 0x4769758, 0x1b2d00},
    {"GetWeaponAttachmentMotionController", 0x4769760, 0x1b2d30},
    {"GetWeaponShoulderBreakingDistance", 0x4769768, 0x1b2d60},
    {"GetWeaponShoulderCurrentDistance", 0x4769770, 0x1b2d90},
    {"GetWorldTrackedHeadLocation", 0x4769778, 0x1b2dc0},
    {"GetWorldTrackedHeadOrientation", 0x4769780, 0x1b2e00},
    {"HasWeapon", 0x4769788, 0x1b2e60},
    {"IsDetachedRightHand", 0x4769798, 0x1b2f40},
    {"IsRevivable", 0x47697a8, 0x1b2fa0},
    {"IsRightHanded", 0x47697b0, 0x1b2fd0},
    {"MulticastAddLaserPointer", 0x47697b8, 0x1b3000},
    {"OnRep_ControllerConfiguration", 0x47697d8, 0x1b3030},
    {"OnRep_ReviveAccumulatedTime", 0x47697e0, 0x1b3050},
    {"OnRep_SelectedWeapon", 0x47697e8, 0x1b3070},
    {"OnSkinReplicated", 0x4769800, 0x1b3090},
    {"PauseCharacterControl", 0x4769808, 0x1b30b0},
    {"ResumeCharacterControl", 0x4769818, 0x1b30d0},
    {"SendVoiceOverRadioSwitchToClient", 0x4769820, 0x1b30f0},
    {"SendVoiceOverRadioSwitchToServer", 0x4769828, 0x1b31a0},
    {"ServerAddLaserPointer", 0x4769830, 0x1b3280},
    {"ServerSetUnlimitedAmmo", 0x4769838, 0x1b32d0},
    {"ServerSetWeapon", 0x4769840, 0x1b33b0},
    {"SetLocomotionDisabled", 0x4769848, 0x1b34c0},
    {"SetMeshKnockedOut", 0x4769850, 0x1b3560},
    {"SetThreatLevel", 0x4769858, 0x1b3650},
    {"SetWeapon0", 0x4769860, 0x1b36f0},
    {"SetWeapon1", 0x4769868, 0x1b37a0},
    {"SetWeaponSelection", 0x4769870, 0x1b3850},
    {"SetWeaponSelectionServer", 0x4769878, 0x1b38f0},
    {"ShowPlayArea", 0x4769880, 0x1b39b0},
    {"SpawnWeapons", 0x4769888, 0x1b3a50},
    {"StopAllFiring", 0x4769890, 0x1b3af0},
    {"SwapWeaponsWithPickup", 0x4769898, 0x1b3b10},
    {"SwapWeaponsWithPickupServerMsg", 0x47698a0, 0x1b3bc0},
    {"TakeDamageReplicated", 0x47698b0, 0x1b3cd0},
    {"ToggleFlashlight", 0x47698b8, 0x1b3e50},
    {"UnlimitedAmmo", 0x47698c0, 0x1b3e70},
    {"UpdateControllerTracking", 0x47698c8, 0x1b3e90},
    {"UpdateSkin", 0x47698d0, 0x1b3eb0},
};
constexpr size_t NativeCount = sizeof(Natives) / sizeof(Natives[0]);
static std::array<ExecFn, NativeCount> g_census_original{};
static std::array<std::array<std::atomic<u32>, 3>, NativeCount> g_census{};
template <size_t N>
static void PS4_SYSV_ABI CensusHook(u8* context, u8* frame, void* result) {
    if (context == g_owner.load()) {
        g_census[N][static_cast<u32>(ModeFor(context))].fetch_add(1);
    }
    g_census_original[N](context, frame, result);
}
template <size_t... I>
static std::array<ExecFn, sizeof...(I)> MakeCensusHooks(std::index_sequence<I...>) {
    return {&CensusHook<I>...};
}
static void InstallCensus() {
    if (g_offsets != &kOffsets100) {
        return;
    }
    static const std::array<ExecFn, NativeCount> hooks =
        MakeCensusHooks(std::make_index_sequence<NativeCount>{});
    static std::array<bool, NativeCount> done{}; // game thread
    static bool all_done = false;
    if (all_done) {
        return;
    }
    size_t remaining = 0;
    for (size_t i = 0; i < NativeCount; ++i) {
        if (done[i]) {
            continue;
        }
        u8* const object = Read<u8*>(reinterpret_cast<const u8*>(g_base + Natives[i].object));
        if (object == nullptr) {
            ++remaining;
            continue;
        }
        done[i] = true;
        const u64 expected = g_base + Natives[i].exec;
        const u64 target = reinterpret_cast<u64>(hooks[i]);
        if (Read<u64>(object + 0xb0) != expected || (target & 1) != 0) {
            LOG_WARNING(Lib_VrTracker, "Farpoint left hand: census cannot count {}",
                        Natives[i].name);
            continue;
        }
        g_census_original[i] = reinterpret_cast<ExecFn>(expected);
        std::memcpy(object + 0xb0, &target, sizeof(target));
    }
    if (remaining == 0) {
        all_done = true;
        LOG_INFO(Lib_VrTracker, "Farpoint left hand: census counting {} script functions",
                 NativeCount);
    }
}
static void ReportCensus() {
    std::string line;
    for (size_t i = 0; i < NativeCount; ++i) {
        const u32 title = g_census[i][0].load();
        const u32 free_hand = g_census[i][1].load();
        const u32 holding = g_census[i][2].load();
        if (title + free_hand + holding == 0) {
            continue;
        }
        line += ' ';
        line += Natives[i].name;
        line += ' ' + std::to_string(title) + '/' + std::to_string(free_hand) + '/' +
                std::to_string(holding) + ';';
    }
    LOG_INFO(Lib_VrTracker,
             "Farpoint left hand census (calls with the hand the title's/free/holding):{}",
             line.empty() ? " none" : line);
}

/// Runs on the game thread after the left hand component has taken its pose.
static void UpdateHand(u8* component) {
    if (component[0x68c] != 0) {
        return; // the right hand's component
    }
    u8* const owner = Read<u8*>(component + 0xb0);
    const u8* const tracked_class = Read<const u8*>(reinterpret_cast<const u8*>(g_base) +
                                                    g_offsets->TrackedCharacterClass);
    if (owner == nullptr || tracked_class == nullptr) {
        return;
    }
    // The title's own test that the owner is a TrackedCharacter.
    const u8* const owner_class = Read<const u8*>(owner + 0x10);
    if (owner_class == nullptr) {
        return;
    }
    const s32 depth = Read<s32>(tracked_class + 0x90);
    if (depth < 0 || depth > Read<s32>(owner_class + 0x90)) {
        return;
    }
    const u8* const chain = Read<const u8*>(owner_class + 0x88);
    if (chain == nullptr || Read<const u8*>(chain + static_cast<s64>(depth) * 8) !=
                                tracked_class + 0x88) {
        return;
    }
    if (Read<u8*>(owner + 0x930) != component) {
        return;
    }
    // Only the player at this headset: other players' hands come over the network.
    const u8* const owner_vtable = Read<const u8*>(owner);
    const auto locally_controlled = Read<CharacterFn>(owner_vtable + 0x678);
    if ((locally_controlled(owner) & 0xff) == 0) {
        return;
    }
    u8* const hand = Read<u8*>(owner + 0x810);
    if (hand == nullptr) {
        return;
    }

    const HandInputs in = ReadInputs();
    const bool following = Config().level >= 2 && component[0x68f] != 0 && in.tracked;
    static bool holding = false; // game thread only
    Mode mode;
    if (!following) {
        holding = false;
        mode = Mode::Title; // a controller put down leaves the hand to the title
    } else if (!in.grip) {
        holding = false;
        mode = Mode::Free;
    } else {
        if (in.gun_tracked && in.distance < Config().radius) {
            holding = true;
        }
        mode = holding ? Mode::Holding : Mode::Free;
    }
    if (Config().level >= 2) {
        InstallScripts();
        InstallCensus();
    }
    g_owner.store(owner);
    g_mode.store(mode);
    g_mode_time.store(NowMs());

    const auto attach_to_gun = reinterpret_cast<CharacterFn>(g_base + g_offsets->AttachLeftHandFn);
    bool on_gun = (reinterpret_cast<CharacterFn>(g_base + g_offsets->IsDetachedFn)(owner) & 0xff) == 0;
    const u8* parent = Read<const u8*>(hand + 0xf0);
    static u32 changes = 0;
    static Mode mode_before = Mode::Title;
    if (mode == Mode::Free && parent != component) {
        // The title's AttachLeftHand leaves the hand at its parent's origin; from the gun, the
        // hand then moves to the left controller's component keeping that, as the title's own
        // DetachLeftHand moves it to the body.
        if (!on_gun) {
            attach_to_gun(owner);
            on_gun = (reinterpret_cast<CharacterFn>(g_base + g_offsets->IsDetachedFn)(owner) & 0xff) == 0;
        }
        if (on_gun) {
            reinterpret_cast<AttachFn>(g_base + g_offsets->AttachToComponentFn)(
                hand, component, reinterpret_cast<const u8*>(g_base + g_offsets->KeepRelativeRules), 0);
            if (changes++ < 40) {
                LOG_INFO(Lib_VrTracker, "Farpoint left hand: on the left controller");
            }
        }
    } else if (mode != Mode::Free && parent == component) {
        // Back to the gun: because the player holds it there, or for the title to place.
        attach_to_gun(owner);
        if (changes++ < 40) {
            LOG_INFO(Lib_VrTracker,
                     "Farpoint left hand: on the gun ({}), {:.3f} m from the foregrip point",
                     mode == Mode::Holding ? "grip held" : "controller not followed",
                     in.distance);
        }
    } else if (mode == Mode::Holding && mode_before != Mode::Holding && !on_gun) {
        attach_to_gun(owner);
        if (changes++ < 40) {
            LOG_INFO(Lib_VrTracker, "Farpoint left hand: on the gun (grip held), from the body");
        }
    }
    mode_before = mode;

    // The reach limit. The arm is as long as its bones; the hand is asked to be no further
    // from the shoulder than that.
    float arm_length = 0.0f;
    float reach_now = 0.0f;
    Core::Vr::Vec3 shift{};
    u8* const body = Read<u8*>(owner + 0x3f8);
    u8* const root = Read<u8*>(owner + 0x928);
    if (mode == Mode::Free && Config().reach > 0.0f && body != nullptr && root != nullptr) {
        using NameFn = void(PS4_SYSV_ABI*)(u64* out, const char* text, s32 find_type);
        static u64 bones[3]{}; // game thread
        if (bones[0] == 0) {
            const auto make_name = reinterpret_cast<NameFn>(g_base + g_offsets->FNameCtor);
            make_name(&bones[1], "LeftForearm", 1);
            make_name(&bones[2], "LeftWrist", 1);
            make_name(&bones[0], "LeftArm", 1);
        }
        const auto body_socket = Read<SocketTransformFn>(Read<const u8*>(body) + 0x3b8);
        alignas(16) GameTransform shoulder{}, elbow{}, wrist{}, hand_place{}, root_place{};
        body_socket(&shoulder, body, bones[0], 0);
        body_socket(&elbow, body, bones[1], 0);
        body_socket(&wrist, body, bones[2], 0);
        Read<SocketTransformFn>(Read<const u8*>(component) + 0x3b8)(&hand_place, component, 0, 0);
        Read<SocketTransformFn>(Read<const u8*>(root) + 0x3b8)(&root_place, root, 0, 0);
        const auto between = [](const GameTransform& a, const GameTransform& b) {
            const float x = a.translation[0] - b.translation[0];
            const float y = a.translation[1] - b.translation[1];
            const float z = a.translation[2] - b.translation[2];
            return std::sqrt(x * x + y * y + z * z);
        };
        arm_length = between(shoulder, elbow) + between(elbow, wrist);
        // (Bones that are not found come back as the mesh's own place: lengths of nothing.)
        if (arm_length > 30.0f && arm_length < 100.0f) {
            // Where the controller itself is: the place asked for last, without the pull.
            const Core::Vr::Vec3 before{g_reach_shift[0].load(), g_reach_shift[1].load(),
                                        g_reach_shift[2].load()};
            const Core::Vr::Vec3 pulled = Core::Vr::Rotate(root_place.rotation, before);
            const Core::Vr::Vec3 from_shoulder{
                hand_place.translation[0] - pulled.x - shoulder.translation[0],
                hand_place.translation[1] - pulled.y - shoulder.translation[1],
                hand_place.translation[2] - pulled.z - shoulder.translation[2]};
            reach_now = std::sqrt(from_shoulder.x * from_shoulder.x +
                                  from_shoulder.y * from_shoulder.y +
                                  from_shoulder.z * from_shoulder.z);
            const float limit = arm_length * Config().reach;
            if (reach_now > limit && reach_now > 1.0f) {
                const float back = limit / reach_now - 1.0f;
                shift = Core::Vr::Rotate(Core::Vr::Conjugate(root_place.rotation),
                                         {from_shoulder.x * back, from_shoulder.y * back,
                                          from_shoulder.z * back});
            }
        }
    }
    g_reach_shift[0].store(shift.x);
    g_reach_shift[1].store(shift.y);
    g_reach_shift[2].store(shift.z);

    on_gun = (reinterpret_cast<CharacterFn>(g_base + g_offsets->IsDetachedFn)(owner) & 0xff) == 0;
    parent = Read<const u8*>(hand + 0xf0);

    static u32 ticks = 0;
    static bool grip_before = false;
    const bool pressed = in.grip && !grip_before;
    grip_before = in.grip;
    if (pressed || ticks++ % 720 == 0) {
        const u8* const right = Read<const u8*>(owner + 0x938);
        const auto vec = [](const u8* at) {
            return std::array<float, 3>{Read<float>(at), Read<float>(at + 4), Read<float>(at + 8)};
        };
        const auto left_at = vec(component + 0x1e0);
        const auto left_turn = vec(component + 0x1ec);
        const auto right_at = right ? vec(right + 0x1e0) : std::array<float, 3>{};
        const auto right_turn = right ? vec(right + 0x1ec) : std::array<float, 3>{};
        // Where the title's own two functions put the hand's place and the gun's grip place.
        using PlaceFn = void(PS4_SYSV_ABI*)(u8* character, float* location, float* rotation);
        alignas(16) float hand_at[4]{}, hand_turn[4]{}, grip_at[4]{}, grip_turn[4]{};
        reinterpret_cast<PlaceFn>(g_base + g_offsets->PlaceHandFn)(owner, hand_at, hand_turn);
        reinterpret_cast<PlaceFn>(g_base + g_offsets->PlaceGripFn)(owner, grip_at, grip_turn);
        LOG_INFO(Lib_VrTracker,
                 "Farpoint left hand places: hand ({:.1f}, {:.1f}, {:.1f}) turn ({:.1f}, {:.1f}, "
                 "{:.1f}); gun grip ({:.1f}, {:.1f}, {:.1f}) turn ({:.1f}, {:.1f}, {:.1f})",
                 hand_at[0], hand_at[1], hand_at[2], hand_turn[0], hand_turn[1], hand_turn[2],
                 grip_at[0], grip_at[1], grip_at[2], grip_turn[0], grip_turn[1], grip_turn[2]);
        LOG_INFO(Lib_VrTracker,
                 "Farpoint left hand reach: arm {:.1f} cm, controller {:.1f} cm from the "
                 "shoulder, pulled in by ({:.1f}, {:.1f}, {:.1f})",
                 arm_length, reach_now, shift.x, shift.y, shift.z);
        ReportCensus();
        const char* where = on_gun              ? "on the gun"
                            : parent == component ? "on the left controller"
                            : parent == Read<const u8*>(owner + 0x3f8) ? "on the body"
                                                                       : "elsewhere";
        LOG_INFO(Lib_VrTracker,
                 "Farpoint left hand{}: mesh {}, mode {}, script calls answered here: attach {}, "
                 "detach {}, grip place {}, wrist {}, is-detached {}, arm kept {}; controller mode {}, "
                 "followed {}, grip {}, "
                 "left controller from the gun ({:.3f}, {:.3f}, {:.3f}) m, {:.3f} m from the "
                 "foregrip point; game left ({:.1f}, {:.1f}, {:.1f}) turn ({:.1f}, {:.1f}, "
                 "{:.1f}), game right ({:.1f}, {:.1f}, {:.1f}) turn ({:.1f}, {:.1f}, {:.1f}); "
                 "left poses answered {}, missed {}",
                 pressed ? " (grip pressed)" : "", where,
                 mode == Mode::Free ? "free" : mode == Mode::Holding ? "holding" : "title",
                 g_script_calls[0].load(), g_script_calls[1].load(), g_script_calls[2].load(),
                 g_script_calls[3].load(), g_script_calls[4].load(), g_arm_kept.load(),
                 static_cast<u32>(owner[0xa70]), following, in.grip,
                 in.local.x, in.local.y, in.local.z, in.distance, left_at[0], left_at[1],
                 left_at[2], left_turn[0], left_turn[1], left_turn[2], right_at[0], right_at[1],
                 right_at[2], right_turn[0], right_turn[1], right_turn[2], g_left_answers.load(),
                 g_left_misses.load());
    }
}

static void PS4_SYSV_ABI TickHook(u8* self, float delta, s32 type, void* tick_function) {
    g_tick(self, delta, type, tick_function);
    UpdateHand(self);
}

/// Points the three table entries at the functions above, once, if they hold what is expected.
// Play aids, off unless asked for. Each points one of the title's virtual-table entries at a
// function here, after checking what the entry holds; no game object is written except the
// weapon's own heat value.
//  - SHADPS4_FARPOINT_GOD=1: the player at this headset takes no damage (the player
//    character's TakeDamage answers 0 for it).
//  - SHADPS4_FARPOINT_DAMAGE=<number>: damage to enemies is multiplied (the enemy characters'
//    TakeDamage is given the larger figure).
//  - SHADPS4_FARPOINT_NO_OVERHEAT=1: weapons do not heat up (the heat component's tick starts
//    from a heat of zero, and the title's own code then ends any overheat).
namespace Cheats {
using DamageFn = float(PS4_SYSV_ABI*)(u8* self, float damage, void* event, void* instigator,
                                      void* causer);
static DamageFn g_player_damage = nullptr;
static DamageFn g_enemy_damage = nullptr;
static TickFnT g_heat_tick = nullptr;
static bool g_god = false;
static bool g_no_overheat = false;
static float g_damage_scale = 1.0f;
static std::atomic<u64> g_blocked{};
static std::atomic<u64> g_scaled{};

static float PS4_SYSV_ABI PlayerDamageHook(u8* self, float damage, void* event, void* instigator,
                                           void* causer) {
    if (g_god && self != nullptr) {
        // Only the player at this headset.
        const auto locally_controlled = Read<CharacterFn>(Read<const u8*>(self) + 0x678);
        if ((locally_controlled(self) & 0xff) != 0) {
            if (g_blocked.fetch_add(1) == 0) {
                LOG_INFO(Lib_VrTracker, "Farpoint play aids: first damage to the player set aside");
            }
            return 0.0f;
        }
    }
    return g_player_damage(self, damage, event, instigator, causer);
}
static float PS4_SYSV_ABI EnemyDamageHook(u8* self, float damage, void* event, void* instigator,
                                          void* causer) {
    if (g_damage_scale != 1.0f) {
        if (g_scaled.fetch_add(1) == 0) {
            LOG_INFO(Lib_VrTracker, "Farpoint play aids: first damage to an enemy, {} made {}",
                     damage, damage * g_damage_scale);
        }
        damage *= g_damage_scale;
    }
    return g_enemy_damage(self, damage, event, instigator, causer);
}
static void PS4_SYSV_ABI HeatTickHook(u8* self, float delta, s32 type, void* tick_function) {
    if (g_no_overheat && self != nullptr) {
        const float none = 0.0f;
        std::memcpy(self + 0x110, &none, sizeof(none)); // CurrentHeat
    }
    g_heat_tick(self, delta, type, tick_function);
}

static void Install(u64 base) {
    if (const char* value = std::getenv("SHADPS4_FARPOINT_GOD")) {
        g_god = value[0] == '1';
    }
    if (const char* value = std::getenv("SHADPS4_FARPOINT_NO_OVERHEAT")) {
        g_no_overheat = value[0] == '1';
    }
    if (const char* value = std::getenv("SHADPS4_FARPOINT_DAMAGE")) {
        const float scale = static_cast<float>(std::atof(value));
        if (scale >= 0.1f && scale <= 1000.0f) {
            g_damage_scale = scale;
        }
    }
    LOG_INFO(Lib_VrTracker,
             "Farpoint play aids: no damage to the player {}, damage to enemies x{}, no weapon "
             "overheating {}",
             g_god, g_damage_scale, g_no_overheat);
    const auto holds = [base](u64 slot, u64 function) {
        return Read<u64>(reinterpret_cast<const u8*>(base + slot)) == base + function;
    };
    const auto point = [base](u64 slot, void* function) {
        std::memcpy(reinterpret_cast<void*>(base + slot), &function, sizeof(function));
    };
    const auto& o = SelectOffsets(base);
    if (g_god) {
        if (holds(o.PlayerDamageSlot, o.PlayerDamageFn)) {
            g_player_damage = reinterpret_cast<DamageFn>(base + o.PlayerDamageFn);
            point(o.PlayerDamageSlot, reinterpret_cast<void*>(&PlayerDamageHook));
        } else {
            LOG_WARNING(Lib_VrTracker, "Farpoint play aids: player damage entry not as expected");
        }
    }
    if (g_damage_scale != 1.0f) {
        if (holds(o.EnemyDamageSlots[0], o.EnemyDamageFn) &&
            holds(o.EnemyDamageSlots[1], o.EnemyDamageFn)) {
            g_enemy_damage = reinterpret_cast<DamageFn>(base + o.EnemyDamageFn);
            point(o.EnemyDamageSlots[0], reinterpret_cast<void*>(&EnemyDamageHook));
            point(o.EnemyDamageSlots[1], reinterpret_cast<void*>(&EnemyDamageHook));
        } else {
            LOG_WARNING(Lib_VrTracker, "Farpoint play aids: enemy damage entries not as expected");
        }
    }
    if (g_no_overheat) {
        if (holds(o.HeatTickSlot, o.HeatTickFn)) {
            g_heat_tick = reinterpret_cast<TickFnT>(base + o.HeatTickFn);
            point(o.HeatTickSlot, reinterpret_cast<void*>(&HeatTickHook));
        } else {
            LOG_WARNING(Lib_VrTracker, "Farpoint play aids: weapon heat entry not as expected");
        }
    }
}
} // namespace Cheats

// SHADPS4_FARPOINT_CVARS="name=value;name=value": engine settings (console variables) to hold
// at the given values, for trying things without a new build. A value with a '.' is taken as
// a float, any other as an integer. The game's console manager is asked for each by name
// (as the game's own code does), and the two copies of the value it keeps, the game thread's
// and the renderer's, are both written. Settings of other kinds are reported and skipped.
namespace Cvars {
struct Held {
    std::string name;
    bool is_float{};
    float f{};
    s32 i{};
    u8* data{}; // two values: game thread's, renderer's
    u8* variable{};
    bool by_text{}; // no plain data: set through the variable's own "set from text"
    bool given_up{};
    bool on{true};  // held at the wanted value; off: held at what the game had
    bool has_was{}; // what the game had when first seen
    float was_f{};
    s32 was_i{};
};
static std::array<Held, 16> g_held;
static u32 g_count = 0;
static std::thread::id g_game_thread;
static std::atomic<bool> g_text_pending{false};
static std::atomic<bool> g_either_eye_installed{false};
static std::atomic<bool> g_either_eye_on{false};

static void Parse() {
    const char* text = std::getenv("SHADPS4_FARPOINT_CVARS");
    if (text == nullptr) {
        return;
    }
    std::string rest{text};
    while (!rest.empty() && g_count < g_held.size()) {
        const size_t end = rest.find(';');
        const std::string item = rest.substr(0, end);
        rest = end == std::string::npos ? std::string{} : rest.substr(end + 1);
        const size_t equals = item.find('=');
        if (equals == std::string::npos || equals == 0 || equals + 1 >= item.size()) {
            continue;
        }
        Held& held = g_held[g_count++];
        held.name = item.substr(0, equals);
        // A leading '-' : known to the keys, but left at the game's own value until switched.
        if (held.name.front() == '-') {
            held.name.erase(0, 1);
            held.on = false;
        }
        const std::string value = item.substr(equals + 1);
        held.is_float = value.find('.') != std::string::npos;
        held.f = static_cast<float>(std::atof(value.c_str()));
        held.i = static_cast<s32>(std::atol(value.c_str()));
    }
}

/// One setting held at its wanted value (or at the game's, when switched off).
static void ApplyOne(u64 base, Held& held) {
    using FindFn = u8*(PS4_SYSV_ABI*)(u8* manager, const char16_t* name);
    using DataFn = u8*(PS4_SYSV_ABI*)(u8* variable);
    {
        if (held.given_up) {
            return;
        }
        if (held.data == nullptr) {
            u8* const manager = Read<u8*>(reinterpret_cast<const u8*>(base + SelectOffsets(base).Manager));
            if (manager == nullptr) {
                return;
            }
            char16_t name[96]{};
            for (size_t at = 0; at < held.name.size() && at < 95; ++at) {
                name[at] = static_cast<char16_t>(static_cast<unsigned char>(held.name[at]));
            }
            const u8* const manager_table = Read<const u8*>(manager);
            u8* const variable = Read<FindFn>(manager_table + 0x88)(manager, name);
            if (variable == nullptr) {
                LOG_WARNING(Lib_VrTracker, "Farpoint setting {}: the game has none by that name",
                            held.name);
                held.given_up = true;
                return;
            }
            const u8* const table = Read<const u8*>(variable);
            held.variable = variable;
            held.data = Read<DataFn>(table + (held.is_float ? 0x40 : 0x38))(variable);
            held.by_text = held.data == nullptr;
        }
        if (held.by_text) {
            // A setting that refers to a value kept elsewhere. It is read with the variable's
            // "as integer" / "as float" (+0x68 / +0x70) and set with its "set from text"
            // (+0x60) at the console's priority, on the game thread only.
            if (std::this_thread::get_id() != g_game_thread) {
                g_text_pending.store(true, std::memory_order_relaxed);
                return;
            }
            using GetIntFn = s32(PS4_SYSV_ABI*)(u8* variable);
            using GetFloatFn = float(PS4_SYSV_ABI*)(u8* variable);
            using SetFn = void(PS4_SYSV_ABI*)(u8* variable, const char16_t* value, u32 set_by);
            const u8* const table = Read<const u8*>(held.variable);
            std::string wanted;
            bool differs = false;
            std::string had;
            if (held.is_float) {
                const float now = Read<GetFloatFn>(table + 0x70)(held.variable);
                if (!held.has_was) {
                    held.has_was = true;
                    held.was_f = now;
                }
                const float value = held.on ? held.f : held.was_f;
                differs = now != value;
                wanted = std::to_string(value);
                had = std::to_string(now);
            } else {
                const s32 now = Read<GetIntFn>(table + 0x68)(held.variable);
                if (!held.has_was) {
                    held.has_was = true;
                    held.was_i = now;
                }
                const s32 value = held.on ? held.i : held.was_i;
                differs = now != value;
                wanted = std::to_string(value);
                had = std::to_string(now);
            }
            if (differs) {
                char16_t text[32]{};
                for (size_t at = 0; at < wanted.size() && at < 31; ++at) {
                    text[at] = static_cast<char16_t>(wanted[at]);
                }
                Read<SetFn>(table + 0x60)(held.variable, text, 0x09000000);
                LOG_INFO(Lib_VrTracker, "Farpoint setting {}: set to {} from text (it was {})",
                         held.name, wanted, had);
            }
            return;
        }
        if (held.is_float) {
            const float game = Read<float>(held.data);
            const float render = Read<float>(held.data + 4);
            if (!held.has_was) {
                held.has_was = true;
                held.was_f = game;
            }
            const float wanted = held.on ? held.f : held.was_f;
            if (game != wanted || render != wanted) {
                std::memcpy(held.data, &wanted, 4);
                std::memcpy(held.data + 4, &wanted, 4);
                LOG_INFO(Lib_VrTracker, "Farpoint setting {}: set to {} (it was {} and {})",
                         held.name, wanted, game, render);
            }
        } else {
            const s32 game = Read<s32>(held.data);
            const s32 render = Read<s32>(held.data + 4);
            if (!held.has_was) {
                held.has_was = true;
                held.was_i = game;
            }
            const s32 wanted = held.on ? held.i : held.was_i;
            if (game != wanted || render != wanted) {
                std::memcpy(held.data, &wanted, 4);
                std::memcpy(held.data + 4, &wanted, 4);
                LOG_INFO(Lib_VrTracker, "Farpoint setting {}: set to {} (it was {} and {})",
                         held.name, wanted, game, render);
            }
        }
    }
}

static void Apply(u64 base) {
    for (u32 index = 0; index < g_count; ++index) {
        ApplyOne(base, g_held[index]);
    }
}

// DLSS upscaling (see FarpointDlss): the game is made to draw each eye at the render size of the
// chosen quality, with as many camera offsets a cycle as DLSS asks for at that size, and the
// textures' level bias lowered to match. The full size is the game's own: its screen
// percentage as found at start (280 in the PC VR release) of the headset panel the emulator
// reports (1920x1080 for both eyes; core/libraries/hmd/hmd.cpp), rounded up as the game does.
[[maybe_unused]] static void Upscale(u64 base) {
    constexpr double PanelWidth = 1920.0;
    constexpr double PanelHeight = 1080.0;
    static Held percent{.name = "r.ScreenPercentage", .is_float = true, .on = false};
    static Held samples{.name = "r.TemporalAASamples", .on = false};
    static float last_ratio = -1.0f;
    static u32 full_width = 0;
    if (!percent.has_was) {
        ApplyOne(base, percent);
        if (!percent.has_was || percent.given_up) {
            return;
        }
        const double base_percent = percent.was_f;
        full_width = static_cast<u32>(std::ceil(PanelWidth * base_percent / 100.0 - 1e-3)) / 2;
        const u32 full_height =
            static_cast<u32>(std::ceil(PanelHeight * base_percent / 100.0 - 1e-3));
        Vulkan::FarpointDlss::SetOutputSize(full_width, full_height);
        LOG_INFO(Lib_VrTracker, "Farpoint DLSS: the game's own eye size is {}x{} ({}%)", full_width,
                 full_height, base_percent);
    }
    const float ratio = Vulkan::FarpointDlss::UpscaleRatio();
    if (ratio != last_ratio) {
        last_ratio = ratio;
        const bool on = ratio > 0.0f && full_width != 0;
        percent.on = on;
        samples.on = on;
        float bias = 0.0f;
        if (on) {
            // UE4 scales each eye's rectangle (0-960 and 960-1920 of the panel's width) with
            // its start rounded down and its end rounded up. With 960 x scale a quarter pixel
            // above (eye width - 1), both eyes come out exactly `eye_width` wide, the right one
            // starting a column before the left one ends, and both eyes together 2 x eye width
            // - 1 wide. (At a value just below a whole number the right eye would be a column
            // wider than the left: build 75.)
            const u32 eye_width = std::max<u32>(
                64, static_cast<u32>(std::lround(static_cast<double>(full_width) * ratio)));
            percent.f = static_cast<float>((eye_width - 0.75) * 100.0 / (PanelWidth / 2.0));
            samples.i =
                std::clamp<s32>(static_cast<s32>(std::lround(8.0 / (ratio * ratio))), 8, 255);
            bias = std::log2(static_cast<float>(eye_width) / static_cast<float>(full_width));
            LOG_INFO(Lib_VrTracker,
                     "Farpoint DLSS: eyes drawn {} wide of {} (screen percentage {}), {} camera "
                     "offsets a cycle, texture bias {:.3f}",
                     eye_width, full_width, percent.f, samples.i, bias);
        } else {
            LOG_INFO(Lib_VrTracker, "Farpoint DLSS: eyes drawn at the game's own size");
        }
        Common::g_upscale_lod_bias.store(bias, std::memory_order_relaxed);
    }
    ApplyOne(base, percent);
    ApplyOne(base, samples);
}

// Ctrl+Shift+1 to 9 switch the first nine settings of the list between the wanted value and
// what the game had; Ctrl+Shift+0 switches them all together. A high beep says a setting is
// now held at the wanted value, a low one that it is back to the game's.
#ifdef _WIN32
extern "C" __declspec(dllimport) short __stdcall GetAsyncKeyState(int key);
extern "C" __declspec(dllimport) int __stdcall Beep(unsigned long frequency,
                                                    unsigned long milliseconds);
// (On a thread of its own: the sound holds its caller up for as long as it lasts.)
static void Sound(bool high) {
    std::thread{[high] { Beep(high ? 1320 : 440, 70); }}.detach();
}

// Several short high beeps (none: one low beep), for keys that step through numbered states.
static void Count(int times) {
    std::thread{[times] {
        if (times == 0) {
            Beep(440, 70);
        }
        for (int i = 0; i < times; ++i) {
            Beep(1320, 60);
            std::this_thread::sleep_for(std::chrono::milliseconds(90));
        }
    }}.detach();
}

static void Keys(u64 base) {
    static std::array<bool, 10> was_down{};
    const bool chord = (GetAsyncKeyState(0x11) & 0x8000) != 0 && // Ctrl
                       (GetAsyncKeyState(0x10) & 0x8000) != 0;   // Shift
    // Ctrl+Shift+R: the right-edge object fix (see EitherEye), when it is installed.
    if (g_either_eye_installed.load(std::memory_order_relaxed)) {
        static bool r_was_down = false;
        const bool r_down = chord && (GetAsyncKeyState('R') & 0x8000) != 0;
        if (r_down && !r_was_down) {
            const bool now_on = !g_either_eye_on.load(std::memory_order_relaxed);
            g_either_eye_on.store(now_on, std::memory_order_relaxed);
            LOG_INFO(Lib_VrTracker, "Farpoint either eye: switched {}", now_on ? "on" : "off");
            Sound(now_on);
        }
        r_was_down = r_down;
    }
    // Ctrl+Shift+M: how a shader's read of a colour fast-clear mask is answered (see
    // buffer_cache.cpp): "all drawn" (high beep) or what the memory holds (low beep).
    {
        static bool m_was_down = false;
        const bool m_down = chord && (GetAsyncKeyState('M') & 0x8000) != 0;
        if (m_down && !m_was_down) {
            const bool now_on = Common::g_cmask_fill.load(std::memory_order_relaxed) == 0;
            Common::g_cmask_fill.store(now_on ? 1 : 0, std::memory_order_relaxed);
            LOG_INFO(Lib_VrTracker, "Farpoint: fast-clear mask reads now answered {}",
                     now_on ? "as all drawn" : "with what the memory holds");
            Sound(now_on);
        }
        m_was_down = m_down;
    }
    // Ctrl+Shift+P: stencil clears limited to the clearing draw's rectangle (the fix for the
    // one-eyed ground glow) or over the whole target as before it.
    // Ctrl+Shift+E: "equal" depth tests let through as "as near or nearer".
    // Ctrl+Shift+C: write a list of the next three frames' draws to the log folder.
    {
        static bool p_was_down = false;
        static bool e_was_down = false;
        static bool c_was_down = false;
        const bool p_down = chord && (GetAsyncKeyState('P') & 0x8000) != 0;
        const bool e_down = chord && (GetAsyncKeyState('E') & 0x8000) != 0;
        const bool c_down = chord && (GetAsyncKeyState('C') & 0x8000) != 0;
        if (p_down && !p_was_down) {
            const bool now_on = Common::g_partial_stencil_clears.load(std::memory_order_relaxed) == 0;
            Common::g_partial_stencil_clears.store(now_on ? 1 : 0, std::memory_order_relaxed);
            LOG_INFO(Lib_VrTracker, "Farpoint: stencil clears now {}",
                     now_on ? "limited to the draw's rectangle" : "over the whole target");
            Sound(now_on);
        }
        if (e_down && !e_was_down) {
            const bool now_on = !Common::g_relax_depth_equal.load(std::memory_order_relaxed);
            Common::g_relax_depth_equal.store(now_on, std::memory_order_relaxed);
            LOG_INFO(Lib_VrTracker, "Farpoint: equal depth tests now {}",
                     now_on ? "let through when as near or nearer" : "exact");
            Sound(now_on);
        }
        if (c_down && !c_was_down) {
            const u32 number =
                Common::g_frame_capture_requests.fetch_add(1, std::memory_order_relaxed) + 1;
            LOG_INFO(Lib_VrTracker, "Farpoint: frame capture {} asked for", number);
            Sound(true);
        }
        p_was_down = p_down;
        e_was_down = e_down;
        c_was_down = c_down;
    }
    // Ctrl+Shift+D: surface decals left out. Ctrl+Shift+T: see-through surfaces left out.
    // Ctrl+Shift+L: textures read at their largest copy only. All three are for finding which
    // part of the picture a fault comes from; a high beep means the part is left out.
    {
        static bool d_was_down = false;
        static bool t_was_down = false;
        static bool l_was_down = false;
        const bool d_down = chord && (GetAsyncKeyState('D') & 0x8000) != 0;
        const bool t_down = chord && (GetAsyncKeyState('T') & 0x8000) != 0;
        const bool l_down = chord && (GetAsyncKeyState('L') & 0x8000) != 0;
        if (d_down && !d_was_down) {
            const bool now_on =
                ((Common::g_skip_draws.fetch_xor(1, std::memory_order_relaxed) ^ 1) & 1) != 0;
            LOG_INFO(Lib_VrTracker, "Farpoint: surface decals now {}",
                     now_on ? "left out" : "drawn");
            Sound(now_on);
        }
        if (t_down && !t_was_down) {
            const bool now_on =
                ((Common::g_skip_draws.fetch_xor(2, std::memory_order_relaxed) ^ 2) & 2) != 0;
            LOG_INFO(Lib_VrTracker, "Farpoint: see-through surfaces now {}",
                     now_on ? "left out" : "drawn");
            Sound(now_on);
        }
        if (l_down && !l_was_down) {
            const bool now_on = Common::g_full_size_textures.load(std::memory_order_relaxed) != 1;
            Common::g_full_size_textures.store(now_on ? 1 : 0, std::memory_order_relaxed);
            LOG_INFO(Lib_VrTracker, "Farpoint: textures now read {}",
                     now_on ? "at their largest copy only" : "as the title asks");
            Sound(now_on);
        }
        // Ctrl+Shift+B: the samplers' level bias dropped, the range of levels left alone.
        static bool b_was_down = false;
        const bool b_down = chord && (GetAsyncKeyState('B') & 0x8000) != 0;
        if (b_down && !b_was_down) {
            const bool now_on = Common::g_full_size_textures.load(std::memory_order_relaxed) != 2;
            Common::g_full_size_textures.store(now_on ? 2 : 0, std::memory_order_relaxed);
            LOG_INFO(Lib_VrTracker, "Farpoint: texture level bias now {}",
                     now_on ? "dropped" : "as the title asks");
            Sound(now_on);
        }
        b_was_down = b_down;
        // Ctrl+Shift+V: steps through the classes of textures shown at their largest level only
        // (0 none, then 1-6; one high beep per step number, a low beep for none).
        static bool v_was_down = false;
        const bool v_down = chord && (GetAsyncKeyState('V') & 0x8000) != 0;
        if (v_down && !v_was_down) {
            static constexpr const char* names[] = {
                "none", "all", "written by the GPU", "loaded from memory", "cube or array",
                "block-compressed, one layer", "other, one layer"};
            const int now = Common::g_top_level_class.load(std::memory_order_relaxed);
            const int next = ((now > 6 ? 0 : now) + 1) % 7;
            Common::g_top_level_class.store(next, std::memory_order_relaxed);
            LOG_INFO(Lib_VrTracker, "Farpoint: largest level only for textures: {} ({})", next,
                     names[next]);
            Count(next);
        }
        v_was_down = v_down;
        // Ctrl+Shift+N: steps through block-compressed single-layer textures by format, shown at
        // their largest level only: 0 none, 1 BC1, 2 BC2/BC3, 3 BC4/BC5, 4 other.
        static bool n_was_down = false;
        const bool n_down = chord && (GetAsyncKeyState('N') & 0x8000) != 0;
        if (n_down && !n_was_down) {
            static constexpr const char* names[] = {"none", "BC1", "BC2/BC3", "BC4/BC5",
                                                    "other block formats"};
            const int now = Common::g_top_level_class.load(std::memory_order_relaxed);
            const int step = now >= 11 && now <= 14 ? now - 10 : 0;
            const int next = (step + 1) % 5;
            Common::g_top_level_class.store(next == 0 ? 0 : next + 10, std::memory_order_relaxed);
            LOG_INFO(Lib_VrTracker, "Farpoint: largest level only for block textures: {} ({})",
                     next, names[next]);
            Count(next);
        }
        n_was_down = n_down;
        // Ctrl+Shift+J / K: steps within BC2/BC3 textures (see TextureCache::FindTexture).
        // J: largest level only for 1 sRGB, 2 not sRGB, 3 at least 2048 wide, 4 at most 1024.
        // K: all of them keep only their first 1 2, 2 3, 3 4, 4 6, 5 8 levels.
        static bool j_was_down = false;
        static bool k_was_down = false;
        const bool j_down = chord && (GetAsyncKeyState('J') & 0x8000) != 0;
        const bool k_down = chord && (GetAsyncKeyState('K') & 0x8000) != 0;
        if (j_down && !j_was_down) {
            static constexpr const char* names[] = {"none", "sRGB", "not sRGB", "2048 wide or more",
                                                    "1024 wide or less"};
            const int now = Common::g_top_level_class.load(std::memory_order_relaxed);
            const int next = ((now >= 21 && now <= 24 ? now - 20 : 0) + 1) % 5;
            Common::g_top_level_class.store(next == 0 ? 0 : next + 20, std::memory_order_relaxed);
            LOG_INFO(Lib_VrTracker, "Farpoint: largest level only for BC3 textures: {} ({})", next,
                     names[next]);
            Count(next);
        }
        if (k_down && !k_was_down) {
            static constexpr const char* names[] = {"all", "2", "3", "4", "6", "8"};
            const int now = Common::g_top_level_class.load(std::memory_order_relaxed);
            const int next = ((now >= 31 && now <= 35 ? now - 30 : 0) + 1) % 6;
            Common::g_top_level_class.store(next == 0 ? 0 : next + 30, std::memory_order_relaxed);
            LOG_INFO(Lib_VrTracker, "Farpoint: BC3 textures keep their first {} levels",
                     names[next]);
            Count(next);
        }
        j_was_down = j_down;
        k_was_down = k_down;
        // Ctrl+Shift+A: 16x anisotropic filtering on every filtered sampler.
        static bool a_was_down = false;
        const bool a_down = chord && (GetAsyncKeyState('A') & 0x8000) != 0;
        if (a_down && !a_was_down) {
            const bool now_on = Common::g_full_size_textures.load(std::memory_order_relaxed) != 3;
            Common::g_full_size_textures.store(now_on ? 3 : 0, std::memory_order_relaxed);
            LOG_INFO(Lib_VrTracker, "Farpoint: 16x anisotropic filtering everywhere {}",
                     now_on ? "on" : "off");
            Sound(now_on);
        }
        a_was_down = a_down;
        d_was_down = d_down;
        t_was_down = t_down;
        l_was_down = l_down;
    }
    // Ctrl+Shift+U: every texture is read again from the title's memory at its next use.
    // Ctrl+Shift+X: the textures read in the next two seconds are written to user\\captures.
    {
        static bool u_was_down = false;
        static bool x_was_down = false;
        const bool u_down = chord && (GetAsyncKeyState('U') & 0x8000) != 0;
        const bool x_down = chord && (GetAsyncKeyState('X') & 0x8000) != 0;
        if (u_down && !u_was_down) {
            const u32 number =
                Common::g_texture_refresh_requests.fetch_add(1, std::memory_order_relaxed) + 1;
            LOG_INFO(Lib_VrTracker, "Farpoint: texture re-read {} asked for", number);
            Sound(true);
        }
        if (x_down && !x_was_down) {
            const u32 number =
                Common::g_texture_capture_requests.fetch_add(1, std::memory_order_relaxed) + 1;
            LOG_INFO(Lib_VrTracker, "Farpoint: texture capture {} asked for", number);
            Sound(true);
        }
        u_was_down = u_down;
        x_was_down = x_down;
        // Ctrl+Shift+W: each eye's View uniform buffer written to user\log (DLSS groundwork).
        static bool w_was_down = false;
        const bool w_down = chord && (GetAsyncKeyState('W') & 0x8000) != 0;
        if (w_down && !w_was_down) {
            const u32 number =
                Common::g_view_dump_requests.fetch_add(1, std::memory_order_relaxed) + 1;
            LOG_INFO(Lib_VrTracker, "Farpoint: View buffer dump {} asked for", number);
            Sound(true);
        }
        w_was_down = w_down;
        // Ctrl+Shift+G: DLAA off, on, motion vectors shown (beeps: one low = off, one high =
        // DLAA, two high = the motion view).
        static bool g_was_down = false;
        const bool g_down = chord && (GetAsyncKeyState('G') & 0x8000) != 0;
        if (g_down && !g_was_down) {
            const int mode = (Vulkan::FarpointDlss::Mode() + 1) % 3;
            Vulkan::FarpointDlss::SetMode(mode);
            static constexpr const char* names[] = {"off", "DLAA", "motion vectors shown"};
            LOG_INFO(Lib_VrTracker, "Farpoint: DLAA mode {} ({})", mode, names[mode]);
            Count(mode);
        }
        g_was_down = g_down;
        // Ctrl+Shift+H: which way the camera's sub-pixel offset is told to DLAA (1-4 beeps:
        // as UE4 has it, x turned round, y turned round, both).
        static bool h_was_down = false;
        const bool h_down = chord && (GetAsyncKeyState('H') & 0x8000) != 0;
        if (h_down && !h_was_down) {
            const int flip = (Vulkan::FarpointDlss::JitterFlip() + 1) % 4;
            Vulkan::FarpointDlss::SetJitterFlip(flip);
            static constexpr const char* names[] = {"as UE4 has it", "x turned round",
                                                    "y turned round", "both turned round"};
            LOG_INFO(Lib_VrTracker, "Farpoint: DLAA camera offset {} ({})", flip, names[flip]);
            Count(flip + 1);
        }
        h_was_down = h_down;
        // Ctrl+Shift+Y: a capture of the DLAA inputs and output (see FarpointDlss), to measure
        // the motion vectors.
        static bool y_was_down = false;
        const bool y_down = chord && (GetAsyncKeyState('Y') & 0x8000) != 0;
        if (y_down && !y_was_down) {
            Vulkan::FarpointDlss::RequestCapture();
            LOG_INFO(Lib_VrTracker, "Farpoint: DLAA / DLSS capture asked for");
            Sound(true);
        }
        y_was_down = y_down;

        // Ctrl+Shift+S: while upscaling, the game's smaller picture scaled up in DLSS's place (a
        // control for the upscaling path; high beep = control on).
        static bool s_was_down = false;
        const bool s_down = chord && (GetAsyncKeyState('S') & 0x8000) != 0;
        if (s_down && !s_was_down) {
            Vulkan::FarpointDlss::ToggleSpatialControl();
            Sound(Vulkan::FarpointDlss::SpatialControl());
        }
        s_was_down = s_down;

        // The camera's sub-pixel offset a frame (UE4's temporal AA jitter), while DLAA runs and
        // only then. The game has the code; it runs it only for its own temporal AA (AA method
        // 2, view+0x11F0). The one compare that decides it, at 0x00FE6DA6
        // (cmp dword [rbx+r14+0x11F0], 2; jne 0x00FE6E60), is made to compare with 1 (FXAA,
        // what the game uses) while DLAA runs, and back to 2 when it does not. Nothing else
        // of method 2 changes: the temporal AA pass itself is chosen elsewhere. The offsets
        // reach the View buffer's TemporalAAParams; ClipToPrevClip is made without them.
        static int jitter_state = -1; // -1 not checked; 0 unusable; 1 checked
        static bool jitter_on = false;
        u8* const compare = reinterpret_cast<u8*>(base + SelectOffsets(base).JitterCompare);
        if (jitter_state < 0) {
            static constexpr u8 Expected[] = {0x42, 0x83, 0xBC, 0x33, 0xF0, 0x11, 0x00, 0x00};
            static constexpr u8 Branch[] = {0x0F, 0x85, 0xAB, 0x00, 0x00, 0x00};
            const bool as_expected = std::memcmp(compare, Expected, sizeof(Expected)) == 0 &&
                                     compare[8] == 0x02 &&
                                     std::memcmp(compare + 9, Branch, sizeof(Branch)) == 0;
            jitter_state = as_expected ? 1 : 0;
            if (!as_expected) {
                LOG_WARNING(Lib_VrTracker,
                            "Farpoint DLAA: the game's temporal AA jitter code is not as "
                            "expected: no camera offsets");
            }
        }
        const bool want = jitter_state == 1 && Vulkan::FarpointDlss::JitterWanted();
        if (jitter_state == 1 && want != jitter_on) {
            jitter_on = want;
            compare[8] = want ? 0x01 : 0x02;
            LOG_INFO(Lib_VrTracker, "Farpoint DLAA: the game's camera offsets {}",
                     want ? "on" : "off");
        }
    }
    Upscale(base);
    if (g_count == 0) {
        return;
    }
    for (int digit = 0; digit < 10; ++digit) {
        const bool down = chord && (GetAsyncKeyState('0' + digit) & 0x8000) != 0;
        const bool pressed = down && !was_down[digit];
        was_down[digit] = down;
        if (!pressed) {
            continue;
        }
        bool now_on = false;
        if (digit == 0) {
            now_on = !g_held[0].on;
            for (u32 index = 0; index < g_count; ++index) {
                g_held[index].on = now_on;
            }
            LOG_INFO(Lib_VrTracker, "Farpoint settings: all {}", now_on ? "held" : "as the game's");
        } else if (static_cast<u32>(digit) <= g_count) {
            Held& held = g_held[digit - 1];
            held.on = !held.on;
            now_on = held.on;
            LOG_INFO(Lib_VrTracker, "Farpoint setting {} ({}): {}", digit, held.name,
                     now_on ? "held" : "as the game's");
        } else {
            continue;
        }
        Apply(base);
        Sound(now_on);
    }
}
#else
static void Keys(u64) {}
#endif
} // namespace Cvars

// SHADPS4_FARPOINT_RIGHT_EYE_CULLING=1: the game works out which objects are in view for the
// left eye and uses the answer for the right eye as well (its r.OcclusionNoRightEye setting,
// 1 as shipped). A headset that shows more toward the temple than toward the nose then loses
// distant objects at the right eye's outer edge. With the setting at 0 the right eye is
// worked out by itself, at the cost of that work.
namespace RightEye {
static bool g_wanted = false;
static u64 g_image = 0;
static float g_shadow_scale = -1.0f;
static void Apply(u64 base, bool first) {
    if (first) {
        g_image = base;
        Cvars::g_game_thread = std::this_thread::get_id();
        Cvars::Parse();
        Cvars::Apply(base);
        if (const char* scale = std::getenv("SHADPS4_FARPOINT_SHADOW_SCALE");
            scale != nullptr && *scale != '\0') {
            const float wanted = static_cast<float>(std::atof(scale));
            if (wanted >= 0.0f && wanted <= 2.0f) {
                g_shadow_scale = wanted;
            }
        }
        const char* value = std::getenv("SHADPS4_FARPOINT_RIGHT_EYE_CULLING");
        g_wanted = value != nullptr && value[0] == '1';
    }
    if (!g_wanted) {
        return;
    }
    auto* const values =
        Read<s32*>(reinterpret_cast<const u8*>(base + SelectOffsets(base).SettingPointer));
    if (values == nullptr) {
        if (first) {
            LOG_WARNING(Lib_VrTracker, "Farpoint right eye: the setting is not there yet");
        }
        return;
    }
    const s32 game = values[0];
    const s32 render = values[1];
    if (game == 0 && render == 0) {
        return;
    }
    if ((game != 0 && game != 1) || (render != 0 && render != 1)) {
        if (first) {
            LOG_WARNING(Lib_VrTracker,
                        "Farpoint right eye: the setting holds {} and {}, not as expected; left "
                        "as it is",
                        game, render);
        }
        g_wanted = false;
        return;
    }
    values[0] = 0;
    values[1] = 0;
    LOG_INFO(Lib_VrTracker,
             "Farpoint right eye: objects in view are now worked out for each eye (the setting "
             "was {} and {})",
             game, render);
}
// SHADPS4_FARPOINT_SHADOW_SCALE=<0 to 2>: the game's r.Shadow.DistanceScale, which scales how
// far from the camera the sun's detailed (near) shadow maps reach (15 m in the Prologue at 1;
// the game itself limits the scale to 2). For finding out whether shadows that change as the
// head turns do so where the detailed maps end. The setting's place is known to the game only
// once it has drawn a shadow, so it is looked for now and then.
static void ApplyShadowScale(u64 base) {
    if (g_shadow_scale < 0.0f) {
        return;
    }
    auto* const values =
        Read<float*>(reinterpret_cast<const u8*>(base + SelectOffsets(base).ShadowScalePointer));
    if (values == nullptr) {
        return;
    }
    const float game = values[0];
    const float render = values[1];
    if (game == g_shadow_scale && render == g_shadow_scale) {
        return;
    }
    const auto plausible = [](float value) { return value >= 0.0f && value <= 16.0f; };
    if (!plausible(game) || !plausible(render)) {
        LOG_WARNING(Lib_VrTracker,
                    "Farpoint shadow scale: the setting holds {} and {}, not as expected; left "
                    "as it is",
                    game, render);
        g_shadow_scale = -1.0f;
        return;
    }
    values[0] = g_shadow_scale;
    values[1] = g_shadow_scale;
    LOG_INFO(Lib_VrTracker, "Farpoint shadow scale: set to {} (it was {} and {})", g_shadow_scale,
             game, render);
}

// The game may set these again (a level load, a settings screen); looked at now and then.
static void Again() {
    static std::atomic<u32> calls{0};
    if (g_image == 0) {
        return;
    }
    const u32 call = calls.fetch_add(1, std::memory_order_relaxed);
    if (Cvars::g_text_pending.load(std::memory_order_relaxed) &&
        std::this_thread::get_id() == Cvars::g_game_thread) {
        Cvars::g_text_pending.store(false, std::memory_order_relaxed);
        Cvars::Apply(g_image);
    }
    if ((call & 0x7) == 0) {
        static std::atomic<bool> busy{false};
        if (!busy.exchange(true)) {
            Cvars::Keys(g_image);
            busy.store(false);
        }
    }
    if ((call & 0x3ff) != 0) {
        return;
    }
    if (g_wanted) {
        Apply(g_image, false);
    }
    ApplyShadowScale(g_image);
    Cvars::Apply(g_image);
}
} // namespace RightEye

// SHADPS4_FARPOINT_WIDE_CULL=1: the game works out which objects are in view for the left eye
// and uses the answer for the right eye, so a headset that shows more toward the temple than
// toward the nose loses distant objects at the right eye's outer edge. Here the left eye's
// volume for that test (and nothing else: not its picture, not the shadows' fit) is rebuilt
// as wide to both sides as the wider side, each time the headset's late pose update has
// rebuilt it and before the renderer uses it.
namespace WideCull {
using PreRenderFnT = void(PS4_SYSV_ABI*)(u8* self, void* commands, u8* view);
using FrustumFnT = void(PS4_SYSV_ABI*)(u8* volume, const float* matrix, u32 near_plane);
static PreRenderFnT g_pre_render = nullptr;
static FrustumFnT g_frustum = nullptr;
static float g_margin = 1.03f;

static void PS4_SYSV_ABI PreRenderHook(u8* self, void* commands, u8* view) {
    g_pre_render(self, commands, view);
    if (view == nullptr || Read<s32>(view + 0x8c0) != 1) { // the left eye's view only
        return;
    }
    // The eye's projection: x' = a x + b z, w = z. It shows from -(1 + b) / a to (1 - b) / a.
    const float a = Read<float>(view + 0xc0);
    const float b = Read<float>(view + 0xe0);
    if (!(a > 0.2f && a < 5.0f) || !(b > -0.9f && b < 0.9f)) {
        return;
    }
    const float widest = std::max((1.0f + b) / a, (1.0f - b) / a) * g_margin;
    const float scale = (1.0f / widest) / a; // new a over old a; the new b is 0
    const float shift = -b * scale;
    alignas(16) float matrix[16];
    std::memcpy(matrix, view + 0x1c0, sizeof(matrix));
    for (int row = 0; row < 4; ++row) {
        matrix[row * 4] = scale * matrix[row * 4] + shift * matrix[row * 4 + 3];
    }
    g_frustum(view + 0x9d0, matrix, 0);
    static std::atomic<u32> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) == 0) {
        LOG_INFO(Lib_VrTracker,
                 "Farpoint wide cull: the left eye's view is {:.3f} / {:.3f} (tangents, left and "
                 "right); objects are now tested against {:.3f} to both sides",
                 (1.0f + b) / a, (1.0f - b) / a, widest);
    }
}

static void Install(u64 base) {
    const char* value = std::getenv("SHADPS4_FARPOINT_WIDE_CULL");
    if (value == nullptr || value[0] != '1') {
        return;
    }
    const auto& o = SelectOffsets(base);
    if (Read<u64>(reinterpret_cast<const u8*>(base + o.PreRenderSlot)) != base + o.PreRenderFn) {
        LOG_WARNING(Lib_VrTracker, "Farpoint wide cull: the view entry is not as expected");
        return;
    }
    g_pre_render = reinterpret_cast<PreRenderFnT>(base + o.PreRenderFn);
    g_frustum = reinterpret_cast<FrustumFnT>(base + o.FrustumFn);
    void* const hook = reinterpret_cast<void*>(&PreRenderHook);
    std::memcpy(reinterpret_cast<void*>(base + o.PreRenderSlot), &hook, sizeof(hook));
    LOG_INFO(Lib_VrTracker, "Farpoint wide cull: installed");
}
} // namespace WideCull

// SHADPS4_FARPOINT_SHADOWS_AROUND_PLAYER=1: the game fits each of the sun's shadow maps to the
// slice of the left eye's view it serves: a sphere out in front of the head, which swings
// round as the head turns, and with it the set of objects that may cast into the map. Here
// the sphere is put around the eye instead, with the radius that still holds the whole slice
// whichever way the head faces, and the casters' volume is made from a box around it. The
// maps then depend on where the player stands and not on where they look, at the cost of
// somewhat coarser maps (about a fifth for a headset's wide view).
//
// The fit (0x1a4b160) is called from one place in the shadow set-up (0x1a4a1ec). That call
// is pointed at 16 unused bytes just before the fit, which jump to the function below.
namespace ShadowFit {
struct Sphere {
    float x, y, z, w;
};
using FitFnT = Sphere(PS4_SYSV_ABI*)(u8* light, u8* view, s32 cascade, u8 precomputed,
                                     float* settings);
using CasterVolumeFnT = void(PS4_SYSV_ABI*)(u8* light, const float* corners,
                                            const float* direction, u8* volume, void* near_plane,
                                            void* far_plane);
static FitFnT g_fit = nullptr;
static CasterVolumeFnT g_caster_volume = nullptr;

static Sphere PS4_SYSV_ABI FitHook(u8* light, u8* view, s32 cascade, u8 precomputed,
                                   float* settings) {
    const Sphere fitted = g_fit(light, view, cascade, precomputed, settings);
    if (light == nullptr || view == nullptr) {
        return fitted;
    }
    const float origin[3]{Read<float>(view + 0x40c), Read<float>(view + 0x410),
                          Read<float>(view + 0x414)};
    const float p00 = Read<float>(view + 0x4d0);
    const float p11 = Read<float>(view + 0x4e4);
    const float dx = fitted.x - origin[0];
    const float dy = fitted.y - origin[1];
    const float dz = fitted.z - origin[2];
    const float ahead = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (!(fitted.w > 1.0f) || !std::isfinite(ahead) || !(p00 > 0.05f) || !(p11 > 0.05f)) {
        return fitted;
    }
    // Always enough: the fitted sphere lies wholly within this one.
    float radius = ahead + fitted.w;
    if (settings != nullptr) {
        // The slice's far corners are the farthest points from the eye: far depth times the
        // length of (1, tangent sideways, tangent up).
        const float far_depth = std::max(settings[1], settings[4]);
        // (The eye's wider side and taller side: the game's own fit takes the mean.)
        const float sideways = (1.0f + std::abs(Read<float>(view + 0x4f0))) / p00;
        const float upward = (1.0f + std::abs(Read<float>(view + 0x4f4))) / p11;
        const float exact =
            far_depth * std::sqrt(1.0f + sideways * sideways + upward * upward) * 1.02f;
        if (exact > std::max(fitted.w, ahead) && exact < radius) {
            radius = exact;
        }
        // The casters: whatever can throw a shadow into a box around the sphere, set out as
        // the game sets out a slice (near four corners, then far four; right and up, right
        // and down, left and up, left and down), along fixed axes.
        float corners[24];
        for (int corner = 0; corner < 8; ++corner) {
            corners[corner * 3 + 0] = origin[0] + (corner < 4 ? -radius : radius);
            corners[corner * 3 + 1] = origin[1] + ((corner & 2) == 0 ? radius : -radius);
            corners[corner * 3 + 2] = origin[2] + ((corner & 1) == 0 ? radius : -radius);
        }
        const float direction[3]{-Read<float>(light + 0x20), -Read<float>(light + 0x30),
                                 -Read<float>(light + 0x40)};
        alignas(16) float near_plane[4];
        alignas(16) float far_plane[4];
        g_caster_volume(light, corners, direction, reinterpret_cast<u8*>(settings) + 0x20,
                        near_plane, far_plane);
    }
    static std::atomic<u32> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
        LOG_INFO(Lib_VrTracker,
                 "Farpoint shadow fit: cascade {}: the game's sphere is {:.0f} cm ahead with "
                 "radius {:.0f} cm; now around the eye with radius {:.0f} cm",
                 cascade, ahead, fitted.w, radius);
    }
    return {origin[0], origin[1], origin[2], radius};
}

static void Install(u64 base) {
    const char* value = std::getenv("SHADPS4_FARPOINT_SHADOWS_AROUND_PLAYER");
    if (value == nullptr || value[0] != '1') {
        return;
    }
    const auto& o = SelectOffsets(base);
    u8* const call = reinterpret_cast<u8*>(base + o.ShadowFitCallSite);
    u8* const spare = reinterpret_cast<u8*>(base + o.ShadowFitSpare);
    const bool call_as_expected =
        call[0] == 0xe8 && static_cast<s64>(o.ShadowFitCallSite) + 5 + Read<s32>(call + 1) ==
                               static_cast<s64>(o.ShadowFitFn);
    const bool spare_as_expected =
        std::all_of(spare, spare + 16, [](u8 byte) { return byte == 0x90; });
    if (!call_as_expected || !spare_as_expected) {
        LOG_WARNING(Lib_VrTracker, "Farpoint shadow fit: the game's code is not as expected");
        return;
    }
    g_fit = reinterpret_cast<FitFnT>(base + o.ShadowFitFn);
    g_caster_volume = reinterpret_cast<CasterVolumeFnT>(base + o.ShadowCasterVolumeFn);
    // jmp [rip+0]; <address>
    u8 stub[14]{0xff, 0x25, 0x00, 0x00, 0x00, 0x00};
    const u64 hook = reinterpret_cast<u64>(&FitHook);
    std::memcpy(stub + 6, &hook, sizeof(hook));
    std::memcpy(spare, stub, sizeof(stub));
    const s32 to_spare =
        static_cast<s32>(static_cast<s64>(o.ShadowFitSpare) - static_cast<s64>(o.ShadowFitCallSite) - 5);
    std::memcpy(call + 1, &to_spare, sizeof(to_spare));
    LOG_INFO(Lib_VrTracker, "Farpoint shadow fit: installed");
}
} // namespace ShadowFit

// SHADPS4_FARPOINT_EITHER_EYE_CULL=1: the game decides which objects are in view for the left
// eye and uses the answer for the right eye, so objects (and what they cast) are lost at the
// right eye's outer edge on a headset that shows more toward the temple than toward the nose.
// Here the one question "is this object's box inside the view's volume?", where the four
// visibility workers ask it, is answered yes if the box is inside either eye's volume. The
// views, their volumes, the projection and the shadow set-up are all left as the game has
// them, and the right eye still takes the left eye's answer.
//
// Each worker calls the box test (0x1ad4b10) directly, once. Those four calls are pointed at
// 14 unused bytes just before the first worker, which jump to the function below.
namespace EitherEye {
constexpr u64 VolumeInView = 0x9d0;
constexpr u64 PassInView = 0x8c0; // 1 left eye, 2 right eye
constexpr u64 ViewStride = 0x2570;
using BoxTestFnT = u64(PS4_SYSV_ABI*)(u8* volume, const float* centre, const void* half_size);
static BoxTestFnT g_box_test = nullptr;
static std::atomic<u64> g_kept{0};

static u64 PS4_SYSV_ABI BoxTestHook(u8* volume, const float* centre, const void* half_size) {
    const u64 inside = g_box_test(volume, centre, half_size);
    if ((inside & 0xff) != 0 || !Cvars::g_either_eye_on.load(std::memory_order_relaxed)) {
        return inside;
    }
    u8* const view = volume - VolumeInView;
    if (Read<s32>(view + PassInView) != 1) {
        return inside;
    }
    u8* const right = view + ViewStride;
    if (Read<s32>(right + PassInView) != 2) {
        return inside;
    }
    const u64 inside_right = g_box_test(right + VolumeInView, centre, half_size);
    if ((inside_right & 0xff) != 0) {
        const u64 kept = g_kept.fetch_add(1, std::memory_order_relaxed) + 1;
        if (kept == 1 || (kept & 0xfffff) == 0) {
            LOG_INFO(Lib_VrTracker,
                     "Farpoint either eye: {} objects kept so far that only the right eye sees",
                     kept);
        }
    }
    return inside_right;
}

static void Install(u64 base) {
    // "1": on. "key": installed but off until Ctrl+Shift+R (which switches it either way).
    const char* value = std::getenv("SHADPS4_FARPOINT_EITHER_EYE_CULL");
    const bool on = value != nullptr && value[0] == '1';
    if (!on && !(value != nullptr && std::string_view{value} == "key")) {
        return;
    }
    const auto& o = SelectOffsets(base);
    u8* const spare = reinterpret_cast<u8*>(base + o.EitherEyeSpare);
    bool as_expected = std::all_of(spare, spare + 14, [](u8 byte) { return byte == 0x90; });
    for (const u64 site : o.EitherEyeCallSites) {
        const u8* const call = reinterpret_cast<const u8*>(base + site);
        // add rdi, 0x9d0 ; call <box test>
        as_expected = as_expected && Read<u32>(call - 4) == 0x9d0 && call[0] == 0xe8 &&
                      static_cast<s64>(site) + 5 + Read<s32>(call + 1) ==
                          static_cast<s64>(o.EitherEyeBoxTestFn);
    }
    if (!as_expected) {
        LOG_WARNING(Lib_VrTracker, "Farpoint either eye: the game's code is not as expected");
        return;
    }
    g_box_test = reinterpret_cast<BoxTestFnT>(base + o.EitherEyeBoxTestFn);
    // jmp [rip+0]; <address>
    u8 stub[14]{0xff, 0x25, 0x00, 0x00, 0x00, 0x00};
    const u64 hook = reinterpret_cast<u64>(&BoxTestHook);
    std::memcpy(stub + 6, &hook, sizeof(hook));
    std::memcpy(spare, stub, sizeof(stub));
    for (const u64 site : o.EitherEyeCallSites) {
        const s32 to_spare =
            static_cast<s32>(static_cast<s64>(o.EitherEyeSpare) - static_cast<s64>(site) - 5);
        std::memcpy(reinterpret_cast<u8*>(base + site) + 1, &to_spare, sizeof(to_spare));
    }
    Cvars::g_either_eye_on.store(on, std::memory_order_relaxed);
    Cvars::g_either_eye_installed.store(true, std::memory_order_relaxed);
    LOG_INFO(Lib_VrTracker, "Farpoint either eye: installed, {} (Ctrl+Shift+R switches it)",
             on ? "on" : "off");
}
} // namespace EitherEye

// Cutscene pacing log (on unless SHADPS4_FARPOINT_CUTSCENE_LOG=0). Farpoint's story scenes are
// level sequences: a sequence actor placed in the level is ticked once a frame with the
// frame's length, and its player moves the scene's position on by rate x that length. Here
// that tick is watched. While a scene plays, a line a second says how the scene's own clock
// and the real clock moved, so that it can be told whether the scene kept step, and how even
// the frames were.
namespace Cutscene {
using TickFnT = void(PS4_SYSV_ABI*)(u8* actor, float delta);
using Clock = std::chrono::steady_clock;
static TickFnT g_tick = nullptr;
static u64 g_image = 0;

struct Scene {
    u8* player{};
    bool playing{};
    Clock::time_point started{};
    Clock::time_point last_tick{};
    Clock::time_point last_report{};
    float start_position{};
    // Since the scene started.
    double story_total{};
    double delta_total{};
    u32 ticks_total{};
    double worst_gap_total{};
    u32 long_gaps_total{}; // frames more than 25 ms after the one before
    // Since the last line.
    double story{};
    double delta{};
    u32 ticks{};
    double worst_gap{};
    u32 long_gaps{};
    double worst_delta{};
    double worst_app_delta{};
    u32 jumps{}; // position changes that are not rate x frame length (seeks, loops)
};
static std::array<Scene, 8> g_scenes;

static Scene* Find(u8* player) {
    Scene* spare = nullptr;
    for (Scene& scene : g_scenes) {
        if (scene.player == player) {
            return &scene;
        }
        if (spare == nullptr && !scene.playing) {
            spare = &scene;
        }
    }
    if (spare != nullptr) {
        *spare = Scene{};
        spare->player = player;
    }
    return spare;
}

static double Seconds(Clock::duration time) {
    return std::chrono::duration<double>(time).count();
}

static void Line(Scene& scene, Clock::time_point now, float position) {
    const double wall = Seconds(now - scene.last_report);
    LOG_INFO(Lib_VrTracker,
             "Farpoint cutscene {:#x}: at {:.2f} s; in the last {:.2f} s real: scene moved {:.3f} s "
             "over {} frames ({:.1f} a second), frame lengths given {:.3f} s (longest {:.1f} ms, "
             "engine's longest {:.1f} ms); longest real gap between frames {:.1f} ms, {} over "
             "25 ms, {} jumps",
             reinterpret_cast<u64>(scene.player), position, wall, scene.story, scene.ticks,
             wall > 0.0 ? scene.ticks / wall : 0.0, scene.delta, scene.worst_delta * 1000.0,
             scene.worst_app_delta * 1000.0, scene.worst_gap * 1000.0, scene.long_gaps,
             scene.jumps);
    scene.last_report = now;
    scene.story = scene.delta = scene.worst_gap = scene.worst_delta = scene.worst_app_delta = 0.0;
    scene.ticks = scene.long_gaps = scene.jumps = 0;
}

static void PS4_SYSV_ABI TickHook(u8* actor, float delta) {
    u8* const player = actor != nullptr ? Read<u8*>(actor + 0x3a8) : nullptr;
    if (player == nullptr) {
        g_tick(actor, delta);
        return;
    }
    const bool was_playing = Read<u8>(player + 0x58) != 0;
    const float before = Read<float>(player + 0x5c);
    g_tick(actor, delta);
    const bool playing = Read<u8>(player + 0x58) != 0;
    if (!was_playing && !playing) {
        return;
    }
    Scene* const scene = Find(player);
    if (scene == nullptr) {
        return;
    }
    const auto now = Clock::now();
    const float after = Read<float>(player + 0x5c);
    const float rate = Read<float>(player + 0x70);
    if (!scene->playing) {
        scene->playing = true;
        scene->started = scene->last_tick = scene->last_report = now;
        scene->start_position = before;
        LOG_INFO(Lib_VrTracker,
                 "Farpoint cutscene {:#x}: started (sequence {:#x}, from {:.2f} s of {:.2f} s, rate "
                 "{:.2f})",
                 reinterpret_cast<u64>(player), reinterpret_cast<u64>(Read<u8*>(player + 0x48)), before,
                 Read<float>(player + 0x68) - Read<float>(player + 0x64), rate);
    }
    const double gap = Seconds(now - scene->last_tick);
    scene->last_tick = now;
    const double moved = static_cast<double>(after) - before;
    const double app_delta =
        Read<double>(reinterpret_cast<const u8*>(g_image + g_offsets->CutsceneAppDelta));
    ++scene->ticks;
    ++scene->ticks_total;
    scene->delta += delta;
    scene->delta_total += delta;
    scene->worst_delta = std::max(scene->worst_delta, static_cast<double>(delta));
    scene->worst_app_delta = std::max(scene->worst_app_delta, app_delta);
    scene->worst_gap = std::max(scene->worst_gap, gap);
    scene->worst_gap_total = std::max(scene->worst_gap_total, gap);
    if (gap > 0.025) {
        ++scene->long_gaps;
        ++scene->long_gaps_total;
    }
    if (std::abs(moved - static_cast<double>(rate) * delta) > 0.002) {
        ++scene->jumps;
    } else {
        scene->story += moved;
        scene->story_total += moved;
    }
    if (!playing) {
        Line(*scene, now, after);
        const double wall = Seconds(now - scene->started);
        LOG_INFO(Lib_VrTracker,
                 "Farpoint cutscene {:#x}: ended at {:.2f} s. It played {:.2f} s of scene in {:.2f} "
                 "s real ({:+.2f} s), over {} frames ({:.1f} a second); frame lengths given "
                 "{:.2f} s; longest real gap {:.0f} ms, {} over 25 ms",
                 reinterpret_cast<u64>(player), after, scene->story_total, wall, scene->story_total - wall,
                 scene->ticks_total, wall > 0.0 ? scene->ticks_total / wall : 0.0,
                 scene->delta_total, scene->worst_gap_total * 1000.0, scene->long_gaps_total);
        scene->playing = false;
        scene->player = nullptr;
    } else if (Seconds(now - scene->last_report) >= 1.0) {
        Line(*scene, now, after);
    }
}

static void Install(u64 base) {
    const char* value = std::getenv("SHADPS4_FARPOINT_CUTSCENE_LOG");
    if (value != nullptr && value[0] == '0') {
        return;
    }
    const auto& o = SelectOffsets(base);
    if (Read<u64>(reinterpret_cast<const u8*>(base + o.CutsceneTickSlot)) !=
        base + o.CutsceneTickFn) {
        LOG_WARNING(Lib_VrTracker, "Farpoint cutscene log: the tick entry is not as expected");
        return;
    }
    g_image = base;
    g_tick = reinterpret_cast<TickFnT>(base + o.CutsceneTickFn);
    void* const hook = reinterpret_cast<void*>(&TickHook);
    std::memcpy(reinterpret_cast<void*>(base + o.CutsceneTickSlot), &hook, sizeof(hook));
    LOG_INFO(Lib_VrTracker, "Farpoint cutscene log: installed");
}
} // namespace Cutscene

static void Install() {
    static std::atomic<bool> done{false};
    if (done.exchange(true)) {
        return;
    }
    if (Common::ElfInfo::Instance().GameSerial() != "CUSA04508") {
        return;
    }
    const u64 base = MemoryPatcher::g_eboot_address;
    if (base == 0) {
        return;
    }
    const auto& o = SelectOffsets(base);
    Cheats::Install(base);
    RightEye::Apply(base, true);
    WideCull::Install(base);
    ShadowFit::Install(base);
    EitherEye::Install(base);
    Cutscene::Install(base);
    if (Config().level == 0) {
        return;
    }
    const auto holds = [base](u64 slot, u64 function) {
        return Read<u64>(reinterpret_cast<const u8*>(base + slot)) == base + function;
    };
    if (!holds(o.PadPoseSlot, o.PadPoseFn) || !holds(o.GunPoseSlot, o.GunPoseFn) ||
        !holds(o.TickSlot, o.TickFn)) {
        LOG_WARNING(Lib_VrTracker,
                    "Farpoint left hand: this is not the build of the game it was made for "
                    "(table entries {:#x}, {:#x}, {:#x} at base {:#x}); left as it is",
                    Read<u64>(reinterpret_cast<const u8*>(base + o.PadPoseSlot)),
                    Read<u64>(reinterpret_cast<const u8*>(base + o.GunPoseSlot)),
                    Read<u64>(reinterpret_cast<const u8*>(base + o.TickSlot)), base);
        return;
    }
    g_base = base;
    g_pad_pose = reinterpret_cast<PoseFn>(base + o.PadPoseFn);
    g_gun_pose = reinterpret_cast<PoseFn>(base + o.GunPoseFn);
    g_tick = reinterpret_cast<TickFnT>(base + o.TickFn);
    const auto point = [base](u64 slot, void* function) {
        std::memcpy(reinterpret_cast<void*>(base + slot), &function, sizeof(function));
    };
    point(o.PadPoseSlot, reinterpret_cast<void*>(&PadPoseHook));
    point(o.GunPoseSlot, reinterpret_cast<void*>(&GunPoseHook));
    point(o.TickSlot, reinterpret_cast<void*>(&TickHook));
    LOG_INFO(Lib_VrTracker, "Farpoint left hand: installed ({}) at base {:#x}", o.version_name,
             base);
}

} // namespace FarpointLeftHand

s32 PS4_SYSV_ABI sceVrTrackerGetResult(const OrbisVrTrackerGetResultParam* param,
                                       OrbisVrTrackerResultData* result) {
    LOG_TRACE(Lib_VrTracker, "called");
    if (!g_library_initialized) {
        return ORBIS_VR_TRACKER_ERROR_NOT_INIT;
    }
    static std::atomic<unsigned> diagnostics{};
    if (diagnostics.fetch_add(1) < 8 && param) {
        LOG_INFO(Lib_VrTracker, "Tracker request: size {} expected {}, handle {}, type {}",
                 param->size, sizeof(OrbisVrTrackerGetResultParam), param->handle,
                 static_cast<unsigned>(param->result_type));
    }
    if (param == nullptr || result == nullptr ||
        param->size != sizeof(OrbisVrTrackerGetResultParam) || param->handle < 0) {
        return ORBIS_VR_TRACKER_ERROR_ARGUMENT_INVALID;
    }

    FarpointLeftHand::Install();
    FarpointLeftHand::RightEye::Again();
    const bool left_request = FarpointLeftHand::t_left_request;
    const s32 handle = param->handle;
    const bool is_hmd = handle == g_hmd_handle;
    const bool is_gun = handle == g_gun_handle;
    const int move_hand = IsRegisteredMove(handle) ? Libraries::Move::HandForHandle(handle) : -1;
    const bool is_move = move_hand >= 0;
    const auto pad_registration = FindPad(handle);
    // (Another player's controller is registered, but nothing tracks it.)
    const bool is_pad = pad_registration.has_value() && IsPlayersPad(handle);
    if (!is_hmd && !pad_registration && !is_move && handle != g_gun_handle) {
        return ORBIS_VR_TRACKER_ERROR_DEVICE_NOT_REGISTERED;
    }

    std::memset(result, 0, sizeof(OrbisVrTrackerResultData));
    result->handle = handle;
    result->user_frame_number = param->user_frame_number;
    result->camera_orientation_w = 1.0f;

    // The headset, first gamepad and registered Aim weapon can use host tracking.
    if (!HeadsetConnected() || (!is_hmd && !is_pad && !is_gun && !is_move)) {
        result->status = OrbisVrTrackerStatus::ORBIS_VR_TRACKER_STATUS_NOT_TRACKING;
        return ORBIS_OK;
    }

    auto& runtime = Core::Vr::Runtime::Instance();
    const auto move_sample = is_move ? runtime.GetMove(move_hand) : Core::Vr::MoveState{};
    if (is_move)
        result->connected = move_sample.connected;
    // (Farpoint's left hand asks through the device its engine follows: see FarpointLeftHand.)
    const Core::Vr::DeviceState state = left_request ? FarpointLeftHand::LeftDevice()
                                        : is_move    ? move_sample.device
                                        : is_hmd     ? runtime.GetHead()
                                        : is_gun     ? runtime.GetTrackedPad()
                                                     : runtime.GetPad();
    if ((is_gun || is_move || left_request) && !state.tracked) {
        result->status = OrbisVrTrackerStatus::ORBIS_VR_TRACKER_STATUS_NOT_TRACKING;
        return ORBIS_OK;
    }

    static std::atomic<u32> result_calls{};
    if (const u32 call = result_calls.fetch_add(1); call < 4 || call % 1200 == 0) {
        LOG_DEBUG(
            Lib_VrTracker,
            "call {}: handle = {:#x}, result_type = {}, prediction_time = {}, orientation_type "
            "= {}, usage_type = {}, position = ({:.3f}, {:.3f}, {:.3f})",
            call, handle, static_cast<u32>(param->result_type), param->prediction_time,
            static_cast<u32>(param->orientation_type), static_cast<u32>(param->usage_type),
            state.pose.position.x, state.pose.position.y, state.pose.position.z);
    }

    // The host already predicts poses for the moment its display lights up, which replaces the
    // prediction the guest asks for here.
    const u64 now = Libraries::Kernel::sceKernelGetProcessTime();
    result->connected = 1;
    result->timestamp = param->prediction_time != 0 ? param->prediction_time : now;
    result->device_timestamp = now;
    result->recalibrate_necessity =
        OrbisVrTrackerRecalibrateNecessityType::ORBIS_VR_TRACKER_RECALIBRATE_NECESSITY_NOTHING;
    result->playarea_brightness_risk =
        OrbisVrTrackerPlayareaBrightnessRiskType::ORBIS_VR_TRACKER_PLAYAREA_BRIGHTNESS_RISK_LOW;
    result->led_color =
        is_pad ? pad_registration->color : OrbisVrTrackerLedColor::ORBIS_VR_TRACKER_LED_COLOR_BLUE;
    result->status =
        IsRecalibrating(is_hmd    ? OrbisVrTrackerDeviceType::ORBIS_VR_TRACKER_DEVICE_HMD
                        : is_move ? OrbisVrTrackerDeviceType::ORBIS_VR_TRACKER_DEVICE_MOVE
                        : is_gun  ? OrbisVrTrackerDeviceType::ORBIS_VR_TRACKER_DEVICE_GUN
                                  : OrbisVrTrackerDeviceType::ORBIS_VR_TRACKER_DEVICE_DUALSHOCK4,
                        now, is_move ? static_cast<unsigned>(move_hand) : 0u)
            ? OrbisVrTrackerStatus::ORBIS_VR_TRACKER_STATUS_CALIBRATING
            : OrbisVrTrackerStatus::ORBIS_VR_TRACKER_STATUS_TRACKING;
    static std::array<std::atomic<u32>, 4> tracker_reports{};
    const unsigned report_slot = is_hmd ? 0 : is_move ? move_hand + 1 : 3;
    const auto report_count = tracker_reports[report_slot].fetch_add(1);
    if (report_count < 4 || report_count % 600 == 0 ||
        result->status == OrbisVrTrackerStatus::ORBIS_VR_TRACKER_STATUS_CALIBRATING) {
        LOG_INFO(Lib_VrTracker,
                 "Tracker result handle {:#x}: type {}, status {}, connected {}, "
                 "prediction {}, timestamp {}, position ({:.3f}, {:.3f}, {:.3f})",
                 handle, static_cast<u32>(param->result_type), static_cast<u32>(result->status),
                 result->connected, param->prediction_time, result->timestamp,
                 state.pose.position.x, state.pose.position.y, state.pose.position.z);
    }
    result->position_quality = OrbisVrTrackerQuality::ORBIS_VR_TRACKER_QUALITY_FULL;
    result->orientation_quality = OrbisVrTrackerQuality::ORBIS_VR_TRACKER_QUALITY_FULL;
    result->velocity_x = state.linear_velocity.x;
    result->velocity_y = state.linear_velocity.y;
    result->velocity_z = state.linear_velocity.z;
    result->angular_velocity_x = state.angular_velocity.x;
    result->angular_velocity_y = state.angular_velocity.y;
    result->angular_velocity_z = state.angular_velocity.z;

    if (is_move) {
        WritePose(result->move_info.device_pose, state.pose);
        return ORBIS_OK;
    }
    if (is_gun) {
        WritePose(result->gun_info.device_pose, state.pose);
        return ORBIS_OK;
    }
    if (is_pad) {
        WritePose(result->pad_info.device_pose, state.pose);
        return ORBIS_OK;
    }

    auto& hmd = result->hmd_info;
    WritePose(hmd.device_pose, state.pose);
    WritePose(hmd.head_pose, state.pose);
    // The eyes sit half the interpupillary distance either side of the headset centre.
    const float half_ipd = runtime.GetConfig().ipd * 0.5f;
    const Core::Vr::Vec3 right = Core::Vr::Rotate(state.pose.orientation, {half_ipd, 0.0f, 0.0f});
    Core::Vr::Pose eye = state.pose;
    eye.position = {state.pose.position.x - right.x, state.pose.position.y - right.y,
                    state.pose.position.z - right.z};
    WritePose(hmd.left_eye_pose, eye);
    eye.position = {state.pose.position.x + right.x, state.pose.position.y + right.y,
                    state.pose.position.z + right.z};
    WritePose(hmd.right_eye_pose, eye);
    hmd.rear_tracking_status =
        OrbisVrTrackerHmdRearTrackingStatus::ORBIS_VR_TRACKER_REAR_TRACKING_READY;
    hmd.sensor_read_system_timestamp = now;

    // Blood & Truth's HeadsetPositionInCameraCalibration also requires an image-space
    // marker inside its box; TRACKING and a valid 3D pose alone cannot satisfy it.
    // The two virtual camera images share an optical centre, so report the same
    // projected headset centre in each. Keep off-camera/untracked results empty.
    if (Common::ElfInfo::Instance().GameSerial() == "CUSA11108" && state.tracked &&
        result->status == OrbisVrTrackerStatus::ORBIS_VR_TRACKER_STATUS_TRACKING) {
        const auto& position = state.pose.position;
        if (const auto marker = ProjectVirtualCameraMarker(position.x, position.y, position.z)) {
            WriteVirtualCameraMarker(*result, *marker, now);
            if (report_count < 4 || report_count % 600 == 0) {
                LOG_INFO(Lib_VrTracker, "Virtual camera headset marker: ({:.3f}, {:.3f})",
                         marker->x, marker->y);
            }
        }
    }


    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerGetTime(u64* time) {
    LOG_TRACE(Lib_VrTracker, "called");
    if (!g_library_initialized) {
        return ORBIS_VR_TRACKER_ERROR_NOT_INIT;
    }
    if (time == nullptr) {
        return ORBIS_VR_TRACKER_ERROR_ARGUMENT_INVALID;
    }
    *time = Libraries::Kernel::sceKernelGetProcessTime();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerGpuSubmit(const OrbisVrTrackerGpuSubmitParam* param) {
    LOG_TRACE(Lib_VrTracker, "called");
    if (!g_library_initialized) {
        return ORBIS_VR_TRACKER_ERROR_NOT_INIT;
    }
    if (!HeadsetConnected()) {
        // Impossible to submit valid data here since sceCameraGetFrameData returns an error.
        return ORBIS_VR_TRACKER_ERROR_ARGUMENT_INVALID;
    }
    if (param == nullptr || param->size != sizeof(OrbisVrTrackerGpuSubmitParam)) {
        return ORBIS_VR_TRACKER_ERROR_ARGUMENT_INVALID;
    }

    // The camera frame would be analysed on the GPU here. The host tracks the devices instead.
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerGpuWait(const OrbisVrTrackerGpuWaitParam* param) {
    LOG_TRACE(Lib_VrTracker, "called");
    if (!g_library_initialized) {
        return ORBIS_VR_TRACKER_ERROR_NOT_INIT;
    }
    if (param == nullptr || param->size != sizeof(OrbisVrTrackerGpuWaitParam)) {
        return ORBIS_VR_TRACKER_ERROR_ARGUMENT_INVALID;
    }
    if (HeadsetConnected()) {
        return ORBIS_OK;
    }

    // Impossible to perform GPU submits
    return ORBIS_VR_TRACKER_ERROR_NOT_EXECUTE_GPU_SUBMIT;
}

s32 PS4_SYSV_ABI sceVrTrackerGpuWaitAndCpuProcess() {
    LOG_TRACE(Lib_VrTracker, "Host tracking replaces camera GPU/CPU processing");
    if (!g_library_initialized) {
        return ORBIS_VR_TRACKER_ERROR_NOT_INIT;
    }
    if (HeadsetConnected()) {
        return ORBIS_OK;
    }

    // Impossible to perform GPU submits
    return ORBIS_VR_TRACKER_ERROR_NOT_EXECUTE_GPU_SUBMIT;
}

s32 PS4_SYSV_ABI
sceVrTrackerNotifyEndOfCpuProcess(const OrbisVrTrackerNotifyEndOfCpuProcessParam* param) {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerRecalibrate(const OrbisVrTrackerRecalibrateParam* param) {
    LOG_TRACE(Lib_VrTracker, "called");
    if (!g_library_initialized) {
        return ORBIS_VR_TRACKER_ERROR_NOT_INIT;
    }
    if (param == nullptr || param->size != sizeof(OrbisVrTrackerRecalibrateParam) ||
        param->device_type > OrbisVrTrackerDeviceType::ORBIS_VR_TRACKER_DEVICE_GUN) {
        return ORBIS_VR_TRACKER_ERROR_ARGUMENT_INVALID;
    }

    OrbisVrTrackerDeviceType device_type = param->device_type;
    switch (device_type) {
    case OrbisVrTrackerDeviceType::ORBIS_VR_TRACKER_DEVICE_HMD: {
        // Seems like the lack of a connected hmd results in this?
        if (!HeadsetConnected() || g_hmd_handle == -1) {
            return ORBIS_VR_TRACKER_ERROR_DEVICE_NOT_REGISTERED;
        }
        break;
    }
    case OrbisVrTrackerDeviceType::ORBIS_VR_TRACKER_DEVICE_DUALSHOCK4: {
        std::scoped_lock lock{g_pads_mutex};
        if (g_pads.empty()) {
            return ORBIS_VR_TRACKER_ERROR_DEVICE_NOT_REGISTERED;
        }
        break;
    }
    case OrbisVrTrackerDeviceType::ORBIS_VR_TRACKER_DEVICE_MOVE: {
        std::scoped_lock lock{g_moves_mutex};
        if (g_move_handles[0] == -1 && g_move_handles[1] == -1) {
            return ORBIS_VR_TRACKER_ERROR_DEVICE_NOT_REGISTERED;
        }
        break;
    }
    case OrbisVrTrackerDeviceType::ORBIS_VR_TRACKER_DEVICE_GUN: {
        if (g_gun_handle == -1) {
            return ORBIS_VR_TRACKER_ERROR_DEVICE_NOT_REGISTERED;
        }
        break;
    }
    default: {
        // Shouldn't be possible to hit this.
        UNREACHABLE();
    }
    }

    // The host tracks the devices and has nothing to find anew; what the title gets is the
    // status a console's tracker shows while it does.
    LOG_INFO(Lib_VrTracker, "called, device_type = {}, calibration_type = {}",
             static_cast<u32>(device_type), static_cast<u32>(param->calibration_type));
    BeginRecalibration(device_type);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerResetAll() {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerResetOrientationRelative(const OrbisVrTrackerDeviceType device_type,
                                                      const s32 handle) {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerSaveInternalBuffers() {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerSetDurationUntilStatusNotTracking(
    const OrbisVrTrackerDeviceType device_type, const u32 duration_camera_frames) {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    if (!g_library_initialized) {
        return ORBIS_VR_TRACKER_ERROR_NOT_INIT;
    }
    if (device_type > OrbisVrTrackerDeviceType::ORBIS_VR_TRACKER_DEVICE_GUN) {
        return ORBIS_VR_TRACKER_ERROR_ARGUMENT_INVALID;
    }

    // Seems to unconditionally return 0 when parameters are valid.
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerSetExtendedMode() {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerSetLEDBrightness() {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerSetRestingMode() {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI
sceVrTrackerUpdateMotionSensorData(const OrbisVrTrackerUpdateMotionSensorDataParam* param) {
    LOG_TRACE(Lib_VrTracker, "Motion data supplied by host tracking");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_0FA4C949F8D3024E() {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_285C6AFC09C42F7E() {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_9A6CDB2103664F8A() {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_B4D26B7D8B18DF06(const OrbisVrTrackerDeviceType device_type, const s32 handle,
                                       const s32 led_color) {
    // Undocumented registration variant: the third argument picks the light bar colour the
    // tracker should assign to the device (0..4), instead of leaving the choice to the system.
    LOG_INFO(Lib_VrTracker, "called, device_type = {}, handle = {}, led_color = {}",
             static_cast<u32>(device_type), handle, led_color);
    return sceVrTrackerRegisterDeviceInternal(device_type, handle, led_color, 1);
}

s32 PS4_SYSV_ABI sceVrTrackerSetDeviceRejection() {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_1119B0BE399F37E7() {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_4928B43816BC440D() {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_863EF32EFCB0FA9C() {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_E6E726CBC85C48F9() {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_F6407E46C66DF383() {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerCpuPopMarker() {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerCpuPushMarker() {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerGetLiveCaptureId() {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerStartLiveCapture() {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerStopLiveCapture() {
    LOG_ERROR(Lib_VrTracker, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerUnregisterDevice(const s32 handle) {
    LOG_DEBUG(Lib_VrTracker, "called");
    if (!g_library_initialized) {
        return ORBIS_VR_TRACKER_ERROR_NOT_INIT;
    }
    if (handle < 0) {
        return ORBIS_VR_TRACKER_ERROR_ARGUMENT_INVALID;
    }
    // Since this function only takes a handle, compare the handle to registered handles.
    if (handle == g_hmd_handle) {
        g_hmd_handle = -1;
    } else if (FindPad(handle)) {
        // (The next registered, if any, is the player's from now on.)
        std::scoped_lock lock{g_pads_mutex};
        std::erase_if(g_pads, [&](const PadRegistration& pad) { return pad.handle == handle; });
    } else if (IsRegisteredMove(handle)) {
        std::scoped_lock lock{g_moves_mutex};
        for (auto& registered : g_move_handles)
            if (registered == handle)
                registered = -1;
    } else if (handle == g_gun_handle) {
        g_gun_handle = -1;
    } else {
        // If none of the handles match up, then return an error.
        return ORBIS_VR_TRACKER_ERROR_ARGUMENT_INVALID;
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrTrackerTerm() {
    LOG_DEBUG(Lib_VrTracker, "called");
    if (!g_library_initialized) {
        return ORBIS_VR_TRACKER_ERROR_NOT_INIT;
    }
    g_library_initialized = false;
    {
        std::scoped_lock lock{g_moves_mutex};
        g_move_handles = {-1, -1};
    }
    return ORBIS_OK;
}

void RegisterLib(Core::Loader::SymbolsResolver* sym) {
    LIB_FUNCTION("24kDA+A0Ox0", "libSceVrTrackerFourDeviceAllowed", 1, "libSceVrTracker",
                 sceVrTrackerRegisterDevice2);
    LIB_FUNCTION("5IFOAYv-62g", "libSceVrTracker", 1, "libSceVrTracker", sceVrTrackerCpuProcess);
    LIB_FUNCTION("zvyKP0Z3UvU", "libSceVrTracker", 1, "libSceVrTracker",
                 sceVrTrackerGetPlayAreaWarningInfo);
    LIB_FUNCTION("76OBvrrQXUc", "libSceVrTracker", 1, "libSceVrTracker", sceVrTrackerGetResult);
    LIB_FUNCTION("XoeWzXlrnMw", "libSceVrTracker", 1, "libSceVrTracker", sceVrTrackerGetTime);
    LIB_FUNCTION("TVegDMLaBB8", "libSceVrTracker", 1, "libSceVrTracker", sceVrTrackerGpuSubmit);
    LIB_FUNCTION("gkGuO9dd57M", "libSceVrTracker", 1, "libSceVrTracker", sceVrTrackerGpuWait);
    LIB_FUNCTION("ARhgpXvwoR0", "libSceVrTracker", 1, "libSceVrTracker",
                 sceVrTrackerGpuWaitAndCpuProcess);
    LIB_FUNCTION("QkRl7pART9M", "libSceVrTracker", 1, "libSceVrTracker", sceVrTrackerInit);
    LIB_FUNCTION("VItTwN8DmS8", "libSceVrTracker", 1, "libSceVrTracker",
                 sceVrTrackerNotifyEndOfCpuProcess);
    LIB_FUNCTION("K7yhYrsIBPc", "libSceVrTracker", 1, "libSceVrTracker", sceVrTrackerQueryMemory);
    LIB_FUNCTION("EUCaQtXXYNI", "libSceVrTracker", 1, "libSceVrTracker", sceVrTrackerRecalibrate);
    LIB_FUNCTION("sIh8GwcevaQ", "libSceVrTracker", 1, "libSceVrTracker",
                 sceVrTrackerRegisterDevice);
    LIB_FUNCTION("ufexf4aNiwg", "libSceVrTracker", 1, "libSceVrTracker",
                 sceVrTrackerRegisterDeviceInternal);
    LIB_FUNCTION("CtWUbFgmq+I", "libSceVrTracker", 1, "libSceVrTracker", sceVrTrackerResetAll);
    LIB_FUNCTION("E0P0sN-wy+4", "libSceVrTracker", 1, "libSceVrTracker",
                 sceVrTrackerResetOrientationRelative);
    LIB_FUNCTION("bDGZVTwwZ1A", "libSceVrTracker", 1, "libSceVrTracker",
                 sceVrTrackerSaveInternalBuffers);
    LIB_FUNCTION("qBjnR0HtMYI", "libSceVrTracker", 1, "libSceVrTracker",
                 sceVrTrackerSetDurationUntilStatusNotTracking);
    LIB_FUNCTION("NhPkY3V8E+8", "libSceVrTracker", 1, "libSceVrTracker",
                 sceVrTrackerSetExtendedMode);
    LIB_FUNCTION("vpsLLotiSUg", "libSceVrTracker", 1, "libSceVrTracker",
                 sceVrTrackerSetLEDBrightness);
    LIB_FUNCTION("lgWSHQ8p4i4", "libSceVrTracker", 1, "libSceVrTracker",
                 sceVrTrackerSetRestingMode);
    LIB_FUNCTION("IBv4P3q1pQ0", "libSceVrTracker", 1, "libSceVrTracker", sceVrTrackerTerm);
    LIB_FUNCTION("Q8skQqEwn5c", "libSceVrTracker", 1, "libSceVrTracker",
                 sceVrTrackerUnregisterDevice);
    LIB_FUNCTION("9fvHMUbsom4", "libSceVrTracker", 1, "libSceVrTracker",
                 sceVrTrackerUpdateMotionSensorData);
    LIB_FUNCTION("D6TJSfjTAk4", "libSceVrTracker", 1, "libSceVrTracker", Func_0FA4C949F8D3024E);
    LIB_FUNCTION("KFxq-AnEL34", "libSceVrTracker", 1, "libSceVrTracker", Func_285C6AFC09C42F7E);
    LIB_FUNCTION("mmzbIQNmT4o", "libSceVrTracker", 1, "libSceVrTracker", Func_9A6CDB2103664F8A);
    LIB_FUNCTION("tNJrfYsY3wY", "libSceVrTracker", 1, "libSceVrTracker", Func_B4D26B7D8B18DF06);
    LIB_FUNCTION("jGqEkPy0iLU", "libSceVrTrackerDeviceRejection", 1, "libSceVrTracker",
                 sceVrTrackerSetDeviceRejection);
    LIB_FUNCTION("ERmwvjmfN+c", "libSceVrTrackerGpuTest", 1, "libSceVrTracker",
                 Func_1119B0BE399F37E7);
    LIB_FUNCTION("SSi0OBa8RA0", "libSceVrTrackerGpuTest", 1, "libSceVrTracker",
                 Func_4928B43816BC440D);
    LIB_FUNCTION("hj7zLvyw+pw", "libSceVrTrackerGpuTest", 1, "libSceVrTracker",
                 Func_863EF32EFCB0FA9C);
    LIB_FUNCTION("5ucmy8hcSPk", "libSceVrTrackerGpuTest", 1, "libSceVrTracker",
                 Func_E6E726CBC85C48F9);
    LIB_FUNCTION("9kB+RsZt84M", "libSceVrTrackerGpuTest", 1, "libSceVrTracker",
                 Func_F6407E46C66DF383);
    LIB_FUNCTION("sBkAqyF5Gns", "libSceVrTrackerLiveCapture", 1, "libSceVrTracker",
                 sceVrTrackerCpuPopMarker);
    LIB_FUNCTION("rvCywCbc7Pk", "libSceVrTrackerLiveCapture", 1, "libSceVrTracker",
                 sceVrTrackerCpuPushMarker);
    LIB_FUNCTION("lm6T1Ur6JRk", "libSceVrTrackerLiveCapture", 1, "libSceVrTracker",
                 sceVrTrackerGetLiveCaptureId);
    LIB_FUNCTION("qa1+CeXKDPc", "libSceVrTrackerLiveCapture", 1, "libSceVrTracker",
                 sceVrTrackerStartLiveCapture);
    LIB_FUNCTION("3YCwwpHkHIg", "libSceVrTrackerLiveCapture", 1, "libSceVrTracker",
                 sceVrTrackerStopLiveCapture);
};

} // namespace Libraries::VrTracker
