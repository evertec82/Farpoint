// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>

#include "common/assert.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/polyfill_thread.h"
#include "common/thread.h"
#include "video_core/host_shaders/farpoint_cas_comp.h"
#include "video_core/host_shaders/farpoint_motion_comp.h"
#include "video_core/host_shaders/farpoint_picture_comp.h"
#include "video_core/renderer_vulkan/farpoint_dlss_protocol.h"
#include "video_core/renderer_vulkan/vk_farpoint_dlss.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan::FarpointDlss {

namespace Protocol = FarpointDlssProtocol;

namespace {

std::atomic<int> g_mode{-1};
std::atomic<bool> g_jitter_wanted{false};
std::atomic<int> g_jitter_flip{-1};
std::atomic<float> g_sharpening{0.0f};
std::atomic<u32> g_capture_requests{0};
std::atomic<int> g_quality{0};
std::atomic<bool> g_spatial_control{false};
std::atomic<bool> g_upscale_failed{false};
std::atomic<u32> g_output_width{0};
std::atomic<u32> g_output_height{0};

// By quality (see Quality()): render size / output size, and NVIDIA's perf-quality value.
constexpr float Ratios[] = {1.0f, 2.0f / 3.0f, 0.58f, 0.5f, 1.0f / 3.0f};
constexpr u32 NgxQualities[] = {5, 2, 1, 0, 3};
constexpr const char* QualityNames[] = {"DLAA", "Quality", "Balanced", "Performance",
                                        "Ultra Performance"};

struct SharpenPush {
    s32 size[2];
    float sharpness;
};

struct PicturePush {
    s32 origin[2];
    s32 size[2];
};

// The capture (Ctrl+Shift+Y).
constexpr u32 CaptureFrames = 120;
constexpr u32 CaptureSize = 512;
constexpr u64 CaptureBytes[4] = {u64(CaptureSize) * CaptureSize * 8,  // colour RGBA16F
                                 u64(CaptureSize) * CaptureSize * 4,  // depth R32F
                                 u64(CaptureSize) * CaptureSize * 4,  // motion RG16F
                                 u64(CaptureSize) * CaptureSize * 8}; // output RGBA16F
constexpr u64 CaptureFrameBytes =
    CaptureBytes[0] + CaptureBytes[1] + CaptureBytes[2] + CaptureBytes[3];

struct Push {
    float clip_to_prev[16];
    s32 origin[2];
    s32 size[2];
    s32 mode;
};
static_assert(sizeof(Push) == 84);

#ifdef _WIN32
// Vulkan's Windows handle structures (vulkan_win32.h is not part of this build's Vulkan headers'
// configuration here).
struct MemoryGetWin32HandleInfo {
    VkStructureType sType;
    const void* pNext;
    VkDeviceMemory memory;
    VkExternalMemoryHandleTypeFlagBits handleType;
};
struct SemaphoreGetWin32HandleInfo {
    VkStructureType sType;
    const void* pNext;
    VkSemaphore semaphore;
    VkExternalSemaphoreHandleTypeFlagBits handleType;
};
using GetMemoryWin32HandleFn = VkResult(VKAPI_PTR*)(VkDevice, const MemoryGetWin32HandleInfo*,
                                                    HANDLE*);
using GetSemaphoreWin32HandleFn = VkResult(VKAPI_PTR*)(VkDevice,
                                                       const SemaphoreGetWin32HandleInfo*,
                                                       HANDLE*);
#endif

constexpr vk::Format Formats[] = {vk::Format::eR16G16B16A16Sfloat, vk::Format::eR32Sfloat,
                                  vk::Format::eR16G16Sfloat, vk::Format::eR16G16B16A16Sfloat};
constexpr const char* Names[] = {"colour", "depth", "motion", "output"};

} // namespace

int Mode() {
    int mode = g_mode.load(std::memory_order_relaxed);
    if (mode < 0) {
        const char* value = std::getenv("SHADPS4_FARPOINT_DLAA");
        mode = value != nullptr && value[0] >= '0' && value[0] <= '2' ? value[0] - '0' : 0;
        int expected = -1;
        g_mode.compare_exchange_strong(expected, mode, std::memory_order_relaxed);
        mode = g_mode.load(std::memory_order_relaxed);
    }
    return mode;
}

void SetMode(int mode) {
    g_mode.store(std::clamp(mode, 0, 2), std::memory_order_relaxed);
}

bool JitterWanted() {
    return g_jitter_wanted.load(std::memory_order_relaxed);
}

int JitterFlip() {
    int flip = g_jitter_flip.load(std::memory_order_relaxed);
    if (flip < 0) {
        // SHADPS4_FARPOINT_DLAA_JITTER_FLIP=0-3 (bit 0: x, bit 1: y); y turned round unless
        // set (the steadiest in the headset).
        const char* value = std::getenv("SHADPS4_FARPOINT_DLAA_JITTER_FLIP");
        flip = value != nullptr && value[0] >= '0' && value[0] <= '3' ? value[0] - '0' : 2;
        int expected = -1;
        g_jitter_flip.compare_exchange_strong(expected, flip, std::memory_order_relaxed);
        flip = g_jitter_flip.load(std::memory_order_relaxed);
    }
    return flip;
}

void SetJitterFlip(int flip) {
    g_jitter_flip.store(flip & 3, std::memory_order_relaxed);
}

bool SpatialControl() {
    return g_spatial_control.load(std::memory_order_relaxed);
}

void ToggleSpatialControl() {
    const bool on = !g_spatial_control.load(std::memory_order_relaxed);
    g_spatial_control.store(on, std::memory_order_relaxed);
    LOG_INFO(Render_Vulkan, "Farpoint DLSS: {}",
             on ? "control on: the smaller picture scaled up instead of DLSS"
                : "control off: DLSS");
}

int Quality() {
    return g_quality.load(std::memory_order_relaxed);
}

void SetQuality(int quality) {
    g_quality.store(std::clamp(quality, 0, 4), std::memory_order_relaxed);
    g_upscale_failed.store(false, std::memory_order_relaxed);
}

float UpscaleRatio() {
    const int quality = Quality();
    if (Mode() != 1 || quality <= 0 || g_upscale_failed.load(std::memory_order_relaxed)) {
        return 0.0f;
    }
    return Ratios[quality];
}

void SetOutputSize(u32 width, u32 height) {
    g_output_width.store(width, std::memory_order_relaxed);
    g_output_height.store(height, std::memory_order_relaxed);
}

std::pair<u32, u32> OutputSize() {
    return {g_output_width.load(std::memory_order_relaxed),
            g_output_height.load(std::memory_order_relaxed)};
}

float Sharpening() {
    return g_sharpening.load(std::memory_order_relaxed);
}

void SetSharpening(float amount) {
    g_sharpening.store(std::clamp(amount, 0.0f, 1.0f), std::memory_order_relaxed);
}

void RequestCapture() {
    g_capture_requests.fetch_add(1, std::memory_order_relaxed);
}

std::vector<std::string> InstanceExtensions() {
    return {};
}

std::vector<std::string> DeviceExtensions() {
    return {};
}

// --- the helper process ------------------------------------------------------------------------

struct Pass::Helper {
    enum class State { Starting, Ready, Failed };
    std::atomic<State> state{State::Starting};
#ifdef _WIN32
    HANDLE process{};
    HANDLE pipe{INVALID_HANDLE_VALUE};
#endif
    std::atomic<u64> sent{0};            ///< the latest job handed to the helper
    std::atomic<s64> sent_at{0};         ///< when (steady clock, ms)
    std::mutex fail_mutex;
    std::jthread thread;

    ~Helper() {
        if (thread.joinable()) {
            thread.request_stop();
            thread.join();
        }
#ifdef _WIN32
        // (Without its pipe the helper ends by itself; a new one cannot make the pipe of the
        // same name while it is still there.)
        if (pipe != INVALID_HANDLE_VALUE) {
            CloseHandle(pipe);
        }
        if (process != nullptr) {
            if (WaitForSingleObject(process, 3000) != WAIT_OBJECT_0) {
                TerminateProcess(process, 1);
                WaitForSingleObject(process, 1000);
            }
            CloseHandle(process);
        }
#endif
    }
};

struct Pass::Capture {
    vk::Buffer buffer;
    vk::DeviceMemory memory;
    u8* mapped{};
    u32 frames{};
    u32 crop_x{};
    u32 crop_y{};
    u32 eye_width{};
    u32 eye_height{};
    std::vector<u8> views;         ///< 0xE00 bytes a frame
    std::vector<std::string> rows; ///< frames.csv
    std::filesystem::path folder;
    std::atomic<bool> writing{false};
    std::jthread writer;
};

// The upscaling capture (Ctrl+Shift+Y while upscaling): both eyes, `Frames` frames in a row.
struct Pass::UpCapture {
    static constexpr u32 Frames = 96;
    static constexpr u32 Crop = 256; ///< of the render size, at the eye's centre
    enum Part : u32 { Colour, Depth, Motion, Shown, InputSmall, ShownSmall, Parts };
    vk::Buffer buffer;
    vk::DeviceMemory memory;
    u8* mapped{};
    u32 frames{};   ///< frames with both eyes in
    bool left_in{}; ///< this frame's left eye is in
    u32 in_width{}; ///< an eye, rendered
    u32 in_height{};
    u32 out_width{}; ///< an eye, shown
    u32 out_height{};
    u32 out_crop{}; ///< the same part of the eye at the shown size
    std::array<u32, Parts> part_width{};
    std::array<u32, Parts> part_height{};
    std::array<u32, Parts> part_texel{};
    std::array<u64, Parts> part_offset{};
    u64 eye_bytes{};
    /// Quarter-size copies of the whole eye (RGBA8), on the way to the buffer.
    std::array<std::unique_ptr<VideoCore::UniqueImage>, 2> input_small;
    std::array<std::unique_ptr<VideoCore::UniqueImage>, 2> shown_small;
    std::vector<std::string> rows;    ///< eyes.csv
    std::vector<std::string> lookups; ///< headset.csv
    std::filesystem::path folder;
    std::atomic<bool> writing{false};
    std::jthread writer;
};

namespace {

s64 NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

} // namespace

Pass::Pass(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_},
      device{instance_.GetDevice()}, family{instance_.GetGraphicsQueueFamilyIndex()} {
    CreatePipeline();
    CreateSharpenPipeline();
    CreatePicturePipeline();
}

// (Images and semaphores go with the device at the end; nothing still queued may be waited for
// safely from here. The helper ends when its pipe is closed.)
Pass::~Pass() = default;

void Pass::CreatePipeline() {
    sampler = Check<"Farpoint DLAA sampler">(device.createSamplerUnique(vk::SamplerCreateInfo{
        .magFilter = vk::Filter::eNearest,
        .minFilter = vk::Filter::eNearest,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .maxAnisotropy = 1.0f,
    }));
    const std::array bindings{
        vk::DescriptorSetLayoutBinding{
            .binding = 0,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .pImmutableSamplers = &sampler.get(),
        },
        vk::DescriptorSetLayoutBinding{
            .binding = 1,
            .descriptorType = vk::DescriptorType::eStorageImage,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        },
        vk::DescriptorSetLayoutBinding{
            .binding = 2,
            .descriptorType = vk::DescriptorType::eStorageImage,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        },
        vk::DescriptorSetLayoutBinding{
            .binding = 3,
            .descriptorType = vk::DescriptorType::eStorageImage,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        },
    };
    set_layout = Check<"Farpoint DLAA descriptor set layout">(
        device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptor,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        }));
    const vk::PushConstantRange push_range{
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0,
        .size = sizeof(Push),
    };
    pipeline_layout = Check<"Farpoint DLAA pipeline layout">(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &set_layout.get(),
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_range,
    }));
    const auto module = CompileSPV(FARPOINT_MOTION_COMP, device);
    ASSERT(module);
    SetObjectName(device, module, "farpoint_motion.comp");
    pipeline = Check<"Farpoint DLAA motion pipeline">(device.createComputePipelineUnique(
        {}, vk::ComputePipelineCreateInfo{
                .stage{
                    .stage = vk::ShaderStageFlagBits::eCompute,
                    .module = module,
                    .pName = "main",
                },
                .layout = pipeline_layout.get(),
            }));
    device.destroyShaderModule(module);
}

void Pass::CreateSharpenPipeline() {
    const std::array bindings{
        vk::DescriptorSetLayoutBinding{
            .binding = 0,
            .descriptorType = vk::DescriptorType::eStorageImage,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        },
        vk::DescriptorSetLayoutBinding{
            .binding = 1,
            .descriptorType = vk::DescriptorType::eStorageImage,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        },
    };
    sharpen_set_layout =
        Check<"Farpoint DLAA sharpening set layout">(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptor,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        }));
    const vk::PushConstantRange push_range{
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0,
        .size = sizeof(SharpenPush),
    };
    sharpen_layout = Check<"Farpoint DLAA sharpening layout">(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &sharpen_set_layout.get(),
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_range,
    }));
    const auto module = CompileSPV(FARPOINT_CAS_COMP, device);
    ASSERT(module);
    SetObjectName(device, module, "farpoint_cas.comp");
    sharpen_pipeline = Check<"Farpoint DLAA sharpening pipeline">(
        device.createComputePipelineUnique({}, vk::ComputePipelineCreateInfo{
                                                   .stage{
                                                       .stage = vk::ShaderStageFlagBits::eCompute,
                                                       .module = module,
                                                       .pName = "main",
                                                   },
                                                   .layout = sharpen_layout.get(),
                                               }));
    device.destroyShaderModule(module);
}

void Pass::CreatePicturePipeline() {
    const std::array bindings{
        vk::DescriptorSetLayoutBinding{
            .binding = 0,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .pImmutableSamplers = &sampler.get(),
        },
        vk::DescriptorSetLayoutBinding{
            .binding = 1,
            .descriptorType = vk::DescriptorType::eStorageImage,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        },
    };
    picture_set_layout =
        Check<"Farpoint DLSS picture set layout">(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptor,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        }));
    const vk::PushConstantRange push_range{
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0,
        .size = sizeof(PicturePush),
    };
    picture_layout = Check<"Farpoint DLSS picture layout">(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &picture_set_layout.get(),
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_range,
    }));
    const auto module = CompileSPV(FARPOINT_PICTURE_COMP, device);
    ASSERT(module);
    SetObjectName(device, module, "farpoint_picture.comp");
    picture_pipeline = Check<"Farpoint DLSS picture pipeline">(
        device.createComputePipelineUnique({}, vk::ComputePipelineCreateInfo{
                                                   .stage{
                                                       .stage = vk::ShaderStageFlagBits::eCompute,
                                                       .module = module,
                                                       .pName = "main",
                                                   },
                                                   .layout = picture_layout.get(),
                                               }));
    device.destroyShaderModule(module);
}

bool Pass::MakeHostBuffer(vk::DeviceSize size, vk::Buffer& out_buffer, vk::DeviceMemory& out_memory,
                          u8*& out_mapped) {
    const auto [buffer_result, buffer] = device.createBuffer(vk::BufferCreateInfo{
        .size = size,
        .usage = vk::BufferUsageFlagBits::eTransferDst,
        .sharingMode = vk::SharingMode::eExclusive,
    });
    if (buffer_result != vk::Result::eSuccess) {
        return false;
    }
    const vk::MemoryRequirements needs = device.getBufferMemoryRequirements(buffer);
    const vk::PhysicalDeviceMemoryProperties properties =
        instance.GetPhysicalDevice().getMemoryProperties();
    constexpr vk::MemoryPropertyFlags Visible =
        vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
    u32 type = properties.memoryTypeCount;
    for (const bool cached : {true, false}) {
        for (u32 i = 0; i < properties.memoryTypeCount && type == properties.memoryTypeCount; ++i) {
            const auto flags = properties.memoryTypes[i].propertyFlags;
            if ((needs.memoryTypeBits & (1u << i)) != 0 && (flags & Visible) == Visible &&
                (!cached || (flags & vk::MemoryPropertyFlagBits::eHostCached))) {
                type = i;
            }
        }
    }
    vk::DeviceMemory memory;
    void* mapped = nullptr;
    bool ok = type < properties.memoryTypeCount;
    if (ok) {
        const auto [memory_result, allocated] = device.allocateMemory(
            vk::MemoryAllocateInfo{.allocationSize = needs.size, .memoryTypeIndex = type});
        ok = memory_result == vk::Result::eSuccess;
        memory = allocated;
    }
    ok = ok && device.bindBufferMemory(buffer, memory, 0) == vk::Result::eSuccess;
    if (ok) {
        const auto [map_result, pointer] = device.mapMemory(memory, 0, size);
        ok = map_result == vk::Result::eSuccess;
        mapped = pointer;
    }
    if (!ok) {
        device.destroyBuffer(buffer);
        if (memory) {
            device.freeMemory(memory);
        }
        return false;
    }
    out_buffer = buffer;
    out_memory = memory;
    out_mapped = static_cast<u8*>(mapped);
    return true;
}

bool Pass::StartCapture(u32 eye_width, u32 eye_height) {
    if (eye_width < CaptureSize || eye_height < CaptureSize) {
        return false;
    }
    auto c = std::make_unique<Capture>();
    const vk::DeviceSize size = vk::DeviceSize(CaptureFrames) * CaptureFrameBytes;
    vk::Buffer buffer;
    vk::DeviceMemory memory;
    u8* mapped = nullptr;
    if (!MakeHostBuffer(size, buffer, memory, mapped)) {
        return false;
    }
    c->buffer = buffer;
    c->memory = memory;
    c->mapped = mapped;
    c->eye_width = eye_width;
    c->eye_height = eye_height;
    c->crop_x = (eye_width - CaptureSize) / 2;
    c->crop_y = (eye_height - CaptureSize) / 2;
    c->views.resize(size_t(CaptureFrames) * 0xE00);
    c->folder = Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "captures" /
                fmt::format("dlaa-{}-{}", ++captures_made, NowMs());
    capture = std::move(c);
    LOG_INFO(Render_Vulkan,
             "Farpoint DLAA: capture started: the left eye's centre {}x{}, {} frames ({} MB)",
             CaptureSize, CaptureSize, CaptureFrames, size >> 20);
    return true;
}

/// The left eye's colour, depth and motion patch for this frame of a capture (all three in the
/// General layout, just written by the motion pass).
void Pass::CaptureInputs(vk::CommandBuffer cmdbuf, const EyeImages& e, const Camera& camera) {
    Capture& c = *capture;
    const u64 base = u64(c.frames) * CaptureFrameBytes;
    const vk::MemoryBarrier2 written{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
    };
    cmdbuf.pipelineBarrier2(
        vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &written});
    const Kind kinds[3] = {Color, Depth, Motion};
    u64 offset = base;
    for (const Kind kind : kinds) {
        cmdbuf.copyImageToBuffer(
            e.images[kind].image, vk::ImageLayout::eGeneral, c.buffer,
            vk::BufferImageCopy{
                .bufferOffset = offset,
                .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
                .imageOffset = {static_cast<s32>(c.crop_x), static_cast<s32>(c.crop_y), 0},
                .imageExtent = {CaptureSize, CaptureSize, 1},
            });
        offset += CaptureBytes[kind == Color ? 0 : kind == Depth ? 1 : 2];
    }
    if (camera.view != nullptr) {
        const u8* view = reinterpret_cast<const u8*>(camera.view);
        std::copy(view, view + 0xE00, c.views.begin() + c.frames * 0xE00);
    }
    std::string row =
        fmt::format("{},{},{},{:.6f},{:.6f},{},{:.3f}", c.frames, NowMs(), camera.reset ? 1 : 0,
                    camera.jitter_x, camera.jitter_y, JitterFlip(), Sharpening());
    for (const float value : camera.clip_to_prev) {
        row += fmt::format(",{:.9g}", value);
    }
    c.rows.push_back(std::move(row));
}

/// The left eye's DLAA output patch for this frame of a capture; the capture ends (and is
/// written out on a thread of its own) after its last frame.
void Pass::CaptureOutput(vk::CommandBuffer cmdbuf, const SharedImage& output,
                         vk::ImageLayout layout) {
    Capture& c = *capture;
    const u64 offset =
        u64(c.frames) * CaptureFrameBytes + CaptureBytes[0] + CaptureBytes[1] + CaptureBytes[2];
    cmdbuf.copyImageToBuffer(
        output.image, layout, c.buffer,
        vk::BufferImageCopy{
            .bufferOffset = offset,
            .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
            .imageOffset = {static_cast<s32>(c.crop_x), static_cast<s32>(c.crop_y), 0},
            .imageExtent = {CaptureSize, CaptureSize, 1},
        });
    if (++c.frames < CaptureFrames) {
        return;
    }
    const vk::MemoryBarrier2 to_host{
        .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = vk::AccessFlagBits2::eHostRead,
    };
    cmdbuf.pipelineBarrier2(
        vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &to_host});
    LOG_INFO(Render_Vulkan, "Farpoint DLAA: capture of {} frames taken; writing it to {}",
             CaptureFrames, c.folder.string());
    // (One wait for the GPU, once: the frames are in the buffer when it is done.)
    scheduler.Finish();
    c.writing.store(true);
    const vk::Device dev = device;
    c.writer = std::jthread([&c, dev] {
        Common::SetCurrentThreadName("shadPS4:FarpointDlssCapture");
        std::error_code error;
        std::filesystem::create_directories(c.folder, error);
        static constexpr const char* Files[4] = {"colour.bin", "depth.bin", "motion.bin",
                                                 "output.bin"};
        u64 within = 0;
        for (u32 kind = 0; kind < 4; ++kind) {
            std::ofstream file{c.folder / Files[kind], std::ios::binary};
            for (u32 frame = 0; frame < CaptureFrames; ++frame) {
                file.write(reinterpret_cast<const char*>(c.mapped + u64(frame) * CaptureFrameBytes +
                                                         within),
                           static_cast<std::streamsize>(CaptureBytes[kind]));
            }
            within += CaptureBytes[kind];
        }
        {
            std::ofstream file{c.folder / "view.bin", std::ios::binary};
            file.write(reinterpret_cast<const char*>(c.views.data()),
                       static_cast<std::streamsize>(c.views.size()));
        }
        {
            std::ofstream file{c.folder / "frames.csv"};
            file << "frame,time_ms,reset,jitter_x,jitter_y,jitter_flip,sharpening";
            for (int i = 0; i < 16; ++i) {
                file << ",clip_to_prev_" << i;
            }
            file << "\n";
            for (const std::string& row : c.rows) {
                file << row << "\n";
            }
        }
        {
            std::ofstream file{c.folder / "info.txt"};
            file << "Farpoint DLAA capture: the left eye, " << CaptureFrames
                 << " consecutive frames\n"
                 << "eye " << c.eye_width << "x" << c.eye_height << ", patch " << CaptureSize << "x"
                 << CaptureSize << " at " << c.crop_x << "," << c.crop_y << " (eye pixels)\n"
                 << "colour.bin: RGBA16F, the HDR scene colour given to DLAA\n"
                 << "depth.bin: R32F, the scene depth (reversed: 1 near, 0 far)\n"
                 << "motion.bin: RG16F, previous minus current position, eye pixels\n"
                 << "output.bin: RGBA16F, DLAA's picture (before sharpening)\n"
                 << "view.bin: UE4's View buffer of each frame, 0xE00 bytes each\n"
                 << "motion: x to the right, y down (image rows)\n"
                 << "frames.csv: jitter in pixels as the game set it (TemporalAAParams.zw); "
                    "DLAA is told it with jitter_flip applied (bit 0: x negated, bit 1: y "
                    "negated); ClipToPrevClip row-major (row vector times matrix)\n";
        }
        dev.unmapMemory(c.memory);
        dev.destroyBuffer(c.buffer);
        dev.freeMemory(c.memory);
        LOG_INFO(Render_Vulkan, "Farpoint DLAA: capture written to {}", c.folder.string());
        c.writing.store(false);
    });
}

bool Pass::StartUpCapture() {
    auto c = std::make_unique<UpCapture>();
    c->in_width = setup.width;
    c->in_height = setup.height;
    c->out_width = setup.output_width;
    c->out_height = setup.output_height;
    const u32 crop = std::min({UpCapture::Crop, setup.width, setup.height});
    c->out_crop = std::min(
        {crop * setup.output_width / setup.width, setup.output_width, setup.output_height});
    using P = UpCapture::Part;
    const auto set = [&](P part, u32 w, u32 h, u32 texel) {
        c->part_width[part] = w;
        c->part_height[part] = h;
        c->part_texel[part] = texel;
    };
    set(P::Colour, crop, crop, 8);
    set(P::Depth, crop, crop, 4);
    set(P::Motion, crop, crop, 4);
    set(P::Shown, c->out_crop, c->out_crop, 8);
    set(P::InputSmall, std::max(setup.width / 4, 1u), std::max(setup.height / 4, 1u), 4);
    set(P::ShownSmall, std::max(setup.output_width / 4, 1u), std::max(setup.output_height / 4, 1u),
        4);
    u64 offset = 0;
    for (u32 part = 0; part < P::Parts; ++part) {
        c->part_offset[part] = offset;
        offset += (u64(c->part_width[part]) * c->part_height[part] * c->part_texel[part] + 255) &
                  ~u64{255};
    }
    c->eye_bytes = offset;
    const vk::DeviceSize size = vk::DeviceSize(UpCapture::Frames) * 2 * c->eye_bytes;
    if (!MakeHostBuffer(size, c->buffer, c->memory, c->mapped)) {
        return false;
    }
    const auto small = [&](u32 w, u32 h) {
        auto image = std::make_unique<VideoCore::UniqueImage>(device, instance.GetAllocator());
        image->Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = vk::Format::eR8G8B8A8Unorm,
            .extent{.width = w, .height = h, .depth = 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc,
            .sharingMode = vk::SharingMode::eExclusive,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        return image;
    };
    for (u32 eye = 0; eye < 2; ++eye) {
        c->input_small[eye] = small(c->part_width[P::InputSmall], c->part_height[P::InputSmall]);
        c->shown_small[eye] = small(c->part_width[P::ShownSmall], c->part_height[P::ShownSmall]);
    }
    c->folder = Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "captures" /
                fmt::format("dlss-{}-{}", ++captures_made, NowMs());
    LOG_INFO(Render_Vulkan,
             "Farpoint DLSS: capture started: both eyes, {} frames, eyes {}x{} shown at {}x{} "
             "({} MB)",
             UpCapture::Frames, c->in_width, c->in_height, c->out_width, c->out_height, size >> 20);
    up_capture = std::move(c);
    return true;
}

/// One eye's render-size inputs for this frame of an upscaling capture: the centre of the
/// colour (as given to DLSS), depth and motion, and the whole colour at a quarter of its size.
void Pass::UpCaptureInputs(vk::CommandBuffer cmdbuf, int eye, const EyeImages& e,
                           vk::ImageLayout color_layout) {
    UpCapture& c = *up_capture;
    using P = UpCapture::Part;
    const u64 base = (u64(c.frames) * 2 + eye) * c.eye_bytes;
    const vk::MemoryBarrier2 written{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
    };
    cmdbuf.pipelineBarrier2(
        vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &written});
    const vk::ImageSubresourceLayers layer{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                           .layerCount = 1};
    const u32 crop = c.part_width[P::Colour];
    const s32 x = static_cast<s32>((c.in_width - crop) / 2);
    const s32 y = static_cast<s32>((c.in_height - crop) / 2);
    const std::pair<Kind, P> crops[3] = {
        {Color, P::Colour}, {Depth, P::Depth}, {Motion, P::Motion}};
    for (const auto& [kind, part] : crops) {
        cmdbuf.copyImageToBuffer(e.images[kind].image,
                                 kind == Color ? color_layout : vk::ImageLayout::eGeneral, c.buffer,
                                 vk::BufferImageCopy{
                                     .bufferOffset = base + c.part_offset[part],
                                     .imageSubresource = layer,
                                     .imageOffset = {x, y, 0},
                                     .imageExtent = {crop, crop, 1},
                                 });
    }
    const vk::Image small = *c.input_small[eye];
    const s32 sw = static_cast<s32>(c.part_width[P::InputSmall]);
    const s32 sh = static_cast<s32>(c.part_height[P::InputSmall]);
    Barrier(cmdbuf, small, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead,
            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
    cmdbuf.blitImage(e.images[Color].image, color_layout, small,
                     vk::ImageLayout::eTransferDstOptimal,
                     vk::ImageBlit{
                         .srcSubresource = layer,
                         .srcOffsets = std::array{vk::Offset3D{0, 0, 0},
                                                  vk::Offset3D{static_cast<s32>(c.in_width),
                                                               static_cast<s32>(c.in_height), 1}},
                         .dstSubresource = layer,
                         .dstOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{sw, sh, 1}},
                     },
                     vk::Filter::eLinear);
    Barrier(cmdbuf, small, vk::ImageLayout::eTransferDstOptimal,
            vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eTransfer,
            vk::AccessFlagBits2::eTransferWrite, vk::PipelineStageFlagBits2::eTransfer,
            vk::AccessFlagBits2::eTransferRead);
    cmdbuf.copyImageToBuffer(small, vk::ImageLayout::eTransferSrcOptimal, c.buffer,
                             vk::BufferImageCopy{
                                 .bufferOffset = base + c.part_offset[P::InputSmall],
                                 .imageSubresource = layer,
                                 .imageExtent = {static_cast<u32>(sw), static_cast<u32>(sh), 1},
                             });
    if (eye == 0) {
        c.left_in = true;
    }
}

/// One eye's shown picture for this frame of an upscaling capture (`target`, just written, in
/// the ShaderReadOnlyOptimal layout, and left so): the centre and the whole at a quarter of its
/// size. After the right eye of the last frame the capture is written out on a thread.
void Pass::UpCapturePresent(vk::CommandBuffer cmdbuf, int eye, vk::Image target, u32 slot_index,
                            VAddr frame_address) {
    UpCapture& c = *up_capture;
    using P = UpCapture::Part;
    const u64 base = (u64(c.frames) * 2 + eye) * c.eye_bytes;
    const vk::ImageSubresourceLayers layer{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                           .layerCount = 1};
    Barrier(cmdbuf, target, vk::ImageLayout::eShaderReadOnlyOptimal,
            vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eAllCommands,
            vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eTransferWrite,
            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
    const u32 crop = c.out_crop;
    cmdbuf.copyImageToBuffer(target, vk::ImageLayout::eTransferSrcOptimal, c.buffer,
                             vk::BufferImageCopy{
                                 .bufferOffset = base + c.part_offset[P::Shown],
                                 .imageSubresource = layer,
                                 .imageOffset = {static_cast<s32>((c.out_width - crop) / 2),
                                                 static_cast<s32>((c.out_height - crop) / 2), 0},
                                 .imageExtent = {crop, crop, 1},
                             });
    const vk::Image small = *c.shown_small[eye];
    const s32 sw = static_cast<s32>(c.part_width[P::ShownSmall]);
    const s32 sh = static_cast<s32>(c.part_height[P::ShownSmall]);
    Barrier(cmdbuf, small, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead,
            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
    cmdbuf.blitImage(target, vk::ImageLayout::eTransferSrcOptimal, small,
                     vk::ImageLayout::eTransferDstOptimal,
                     vk::ImageBlit{
                         .srcSubresource = layer,
                         .srcOffsets = std::array{vk::Offset3D{0, 0, 0},
                                                  vk::Offset3D{static_cast<s32>(c.out_width),
                                                               static_cast<s32>(c.out_height), 1}},
                         .dstSubresource = layer,
                         .dstOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{sw, sh, 1}},
                     },
                     vk::Filter::eLinear);
    Barrier(cmdbuf, small, vk::ImageLayout::eTransferDstOptimal,
            vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eTransfer,
            vk::AccessFlagBits2::eTransferWrite, vk::PipelineStageFlagBits2::eTransfer,
            vk::AccessFlagBits2::eTransferRead);
    cmdbuf.copyImageToBuffer(small, vk::ImageLayout::eTransferSrcOptimal, c.buffer,
                             vk::BufferImageCopy{
                                 .bufferOffset = base + c.part_offset[P::ShownSmall],
                                 .imageSubresource = layer,
                                 .imageExtent = {static_cast<u32>(sw), static_cast<u32>(sh), 1},
                             });
    Barrier(cmdbuf, target, vk::ImageLayout::eTransferSrcOptimal,
            vk::ImageLayout::eShaderReadOnlyOptimal, vk::PipelineStageFlagBits2::eTransfer,
            vk::AccessFlagBits2::eTransferRead, vk::PipelineStageFlagBits2::eFragmentShader,
            vk::AccessFlagBits2::eShaderRead);

    const EyeImages& e = eyes[eye];
    std::string row = fmt::format("{},{},{},{},{},{:#x},{:.6f},{:.6f},{},{},{},{},{:.3f},{}",
                                  c.frames, eye, NowMs(), present_frame, slot_index, frame_address,
                                  e.jitter_x, e.jitter_y, JitterFlip(), e.taa_index, e.taa_count,
                                  e.camera_reset ? 1 : 0, Sharpening(), SpatialControl() ? 1 : 0);
    for (const float value : e.clip_to_prev) {
        row += fmt::format(",{:.9g}", value);
    }
    c.rows.push_back(std::move(row));
    if (eye == 0) {
        return;
    }
    c.left_in = false;
    if (++c.frames < UpCapture::Frames) {
        return;
    }
    const vk::MemoryBarrier2 to_host{
        .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = vk::AccessFlagBits2::eHostRead,
    };
    cmdbuf.pipelineBarrier2(
        vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &to_host});
    LOG_INFO(Render_Vulkan, "Farpoint DLSS: capture of {} frames taken; writing it to {}",
             UpCapture::Frames, c.folder.string());
    scheduler.Finish();
    c.writing.store(true);
    const vk::Device dev = device;
    c.writer = std::jthread([&c, dev] {
        Common::SetCurrentThreadName("shadPS4:FarpointDlssCapture");
        std::error_code error;
        std::filesystem::create_directories(c.folder, error);
        static constexpr const char* Files[P::Parts] = {"colour", "depth",         "motion",
                                                        "shown",  "input_quarter", "shown_quarter"};
        for (u32 eye = 0; eye < 2; ++eye) {
            for (u32 part = 0; part < P::Parts; ++part) {
                std::ofstream file{
                    c.folder / fmt::format("{}_{}.bin", eye == 0 ? "left" : "right", Files[part]),
                    std::ios::binary};
                const u64 bytes =
                    u64(c.part_width[part]) * c.part_height[part] * c.part_texel[part];
                for (u32 frame = 0; frame < UpCapture::Frames; ++frame) {
                    file.write(reinterpret_cast<const char*>(c.mapped +
                                                             (u64(frame) * 2 + eye) * c.eye_bytes +
                                                             c.part_offset[part]),
                               static_cast<std::streamsize>(bytes));
                }
            }
        }
        {
            std::ofstream file{c.folder / "eyes.csv"};
            file << "frame,eye,time_ms,dlss_frame,slot,frame_address,jitter_x,jitter_y,"
                    "jitter_flip,taa_index,taa_count,reset,sharpening,control";
            for (int i = 0; i < 16; ++i) {
                file << ",clip_to_prev_" << i;
            }
            file << "\n";
            for (const std::string& row : c.rows) {
                file << row << "\n";
            }
        }
        {
            std::ofstream file{c.folder / "headset.csv"};
            file << "time_ms,frame_address,found_dlss_frame,newest_dlss_frame\n";
            for (const std::string& row : c.lookups) {
                file << row << "\n";
            }
        }
        {
            std::ofstream file{c.folder / "info.txt"};
            file << "Farpoint DLSS upscaling capture: both eyes, " << UpCapture::Frames
                 << " consecutive frames\n"
                 << "eyes rendered " << c.in_width << "x" << c.in_height << ", shown "
                 << c.out_width << "x" << c.out_height << "\n";
            for (u32 part = 0; part < P::Parts; ++part) {
                file << Files[part] << ": " << c.part_width[part] << "x" << c.part_height[part]
                     << ", " << c.part_texel[part] << " bytes a texel\n";
            }
            file << "colour: RGBA16F, the eye's centre as given to DLSS (the game's tone-mapped "
                    "picture as its FXAA draw reads it)\n"
                 << "depth: R32F, reversed (1 near); motion: RG16F, previous minus current, "
                    "render pixels, x right, y down\n"
                 << "shown: RGBA16F, the same part of the eye as handed to the headset (DLSS, "
                    "then sharpening; or the control)\n"
                 << "input_quarter / shown_quarter: RGBA8, the whole eye at a quarter of each "
                    "side (bilinear)\n"
                 << "eyes.csv: per frame and eye; dlss_frame = the pair counter, slot = the "
                    "present slot written; jitter in render pixels as the game set it "
                    "(TemporalAAParams.zw), given to DLSS with jitter_flip applied\n"
                 << "headset.csv: each headset frame's lookup: the pair found (-1: none) and the "
                    "newest pair made by then\n";
        }
        dev.unmapMemory(c.memory);
        dev.destroyBuffer(c.buffer);
        dev.freeMemory(c.memory);
        LOG_INFO(Render_Vulkan, "Farpoint DLSS: capture written to {}", c.folder.string());
        c.writing.store(false);
    });
}

bool Pass::MakeShared(SharedImage& image, vk::Format format, vk::ImageUsageFlags usage,
                      u32 new_width, u32 new_height, const char* name) {
#ifdef _WIN32
    const vk::ExternalMemoryImageCreateInfo external{
        .handleTypes = vk::ExternalMemoryHandleTypeFlagBits::eOpaqueWin32,
    };
    const auto [image_result, created] = device.createImage(vk::ImageCreateInfo{
        .pNext = &external,
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent{.width = new_width, .height = new_height, .depth = 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = usage,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    if (image_result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "Farpoint DLAA: the {} image could not be made: {}", name,
                  vk::to_string(image_result));
        return false;
    }
    image.image = created;
    const vk::MemoryRequirements needs = device.getImageMemoryRequirements(created);
    const vk::PhysicalDeviceMemoryProperties properties =
        instance.GetPhysicalDevice().getMemoryProperties();
    u32 type = properties.memoryTypeCount;
    for (u32 i = 0; i < properties.memoryTypeCount; ++i) {
        if ((needs.memoryTypeBits & (1u << i)) != 0 &&
            (properties.memoryTypes[i].propertyFlags & vk::MemoryPropertyFlagBits::eDeviceLocal)) {
            type = i;
            break;
        }
    }
    const vk::MemoryDedicatedAllocateInfo dedicated{.image = created};
    const vk::ExportMemoryAllocateInfo exported{
        .pNext = &dedicated,
        .handleTypes = vk::ExternalMemoryHandleTypeFlagBits::eOpaqueWin32,
    };
    const auto [memory_result, memory] =
        type < properties.memoryTypeCount
            ? device.allocateMemory(vk::MemoryAllocateInfo{
                  .pNext = &exported,
                  .allocationSize = needs.size,
                  .memoryTypeIndex = type,
              })
            : vk::ResultValue<vk::DeviceMemory>{vk::Result::eErrorFeatureNotPresent, {}};
    if (memory_result != vk::Result::eSuccess ||
        device.bindImageMemory(created, memory, 0) != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "Farpoint DLAA: no shareable memory for the {} image: {}", name,
                  vk::to_string(memory_result));
        return false;
    }
    image.memory = memory;
    image.size = needs.size;
    SetObjectName(device, created, "Farpoint DLAA {}", name);
    const auto [view_result, view] = device.createImageView(vk::ImageViewCreateInfo{
        .image = created,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .levelCount = 1,
            .layerCount = 1,
        },
    });
    if (view_result != vk::Result::eSuccess) {
        return false;
    }
    image.view = view;
    const auto get_handle = reinterpret_cast<GetMemoryWin32HandleFn>(
        VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(static_cast<VkDevice>(device),
                                                          "vkGetMemoryWin32HandleKHR"));
    const MemoryGetWin32HandleInfo handle_info{
        .sType = VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR,
        .pNext = nullptr,
        .memory = static_cast<VkDeviceMemory>(memory),
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
    };
    HANDLE handle{};
    if (get_handle == nullptr ||
        get_handle(static_cast<VkDevice>(device), &handle_info, &handle) != VK_SUCCESS) {
        LOG_ERROR(Render_Vulkan, "Farpoint DLAA: the {} image's memory cannot be shared", name);
        return false;
    }
    image.handle = reinterpret_cast<u64>(handle);
    image.external = false;
    image.initialized = false;
    return true;
#else
    (void)image;
    (void)format;
    (void)usage;
    (void)new_width;
    (void)new_height;
    (void)name;
    return false;
#endif
}

bool Pass::CreateImages(const Setup& wanted) {
    if (images_failed) {
        return false;
    }
    const vk::ImageUsageFlags storage =
        vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled;
    // (The helper makes the same images to take these over: farpoint_dlss_protocol.h.)
    // (Transfer source on all of them: a capture copies them out.)
    const vk::ImageUsageFlags usages[Kinds] = {
        storage | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst,
        storage | vk::ImageUsageFlagBits::eTransferSrc,
        storage | vk::ImageUsageFlagBits::eTransferSrc,
        storage | vk::ImageUsageFlagBits::eTransferSrc,
    };
    for (EyeImages& e : eyes) {
        for (u32 kind = 0; kind < Kinds; ++kind) {
            const bool output = kind == Output;
            if (!MakeShared(e.images[kind], Formats[kind], usages[kind],
                            output ? wanted.output_width : wanted.width,
                            output ? wanted.output_height : wanted.height, Names[kind])) {
                images_failed = true;
                return false;
            }
        }
        e.reset = true;
        e.prepared = false;
    }
    setup = wanted;
    LOG_INFO(Render_Vulkan, "Farpoint DLAA: images for eyes of {}x{} made (output {}x{})",
             setup.width, setup.height, setup.output_width, setup.output_height);
    return true;
}

void Pass::DestroyImages() {
    for (EyeImages& e : eyes) {
        for (SharedImage& image : e.images) {
            if (image.view) {
                device.destroyImageView(image.view);
            }
            if (image.image) {
                device.destroyImage(image.image);
            }
            if (image.memory) {
                device.freeMemory(image.memory);
            }
#ifdef _WIN32
            if (image.handle != 0) {
                CloseHandle(reinterpret_cast<HANDLE>(image.handle));
            }
#endif
            image = SharedImage{};
        }
        e.prepared = false;
    }
    setup = Setup{};
}

bool Pass::CreatePresentSlots(u32 new_width, u32 new_height) {
    for (PresentSlot& slot : present_slots) {
        for (u32 eye = 0; eye < 2; ++eye) {
            slot.images[eye] =
                std::make_unique<VideoCore::UniqueImage>(device, instance.GetAllocator());
            slot.images[eye]->Create(vk::ImageCreateInfo{
                .imageType = vk::ImageType::e2D,
                .format = vk::Format::eR16G16B16A16Sfloat,
                .extent{.width = new_width, .height = new_height, .depth = 1},
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = vk::SampleCountFlagBits::e1,
                .tiling = vk::ImageTiling::eOptimal,
                .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                         vk::ImageUsageFlagBits::eTransferDst |
                         vk::ImageUsageFlagBits::eTransferSrc,
                .sharingMode = vk::SharingMode::eExclusive,
                .initialLayout = vk::ImageLayout::eUndefined,
            });
            SetObjectName(device, vk::Image{*slot.images[eye]}, "Farpoint DLSS eye {}", eye);
            const auto make_view = [&](vk::ComponentSwizzle alpha) {
                const auto [result, view] = device.createImageView(vk::ImageViewCreateInfo{
                    .image = *slot.images[eye],
                    .viewType = vk::ImageViewType::e2D,
                    .format = vk::Format::eR16G16B16A16Sfloat,
                    .components{.a = alpha},
                    .subresourceRange{
                        .aspectMask = vk::ImageAspectFlagBits::eColor,
                        .levelCount = 1,
                        .layerCount = 1,
                    },
                });
                return result == vk::Result::eSuccess ? view : vk::ImageView{};
            };
            slot.storage_views[eye] = make_view(vk::ComponentSwizzle::eIdentity);
            // (Alpha left out, as for the game's own picture: see Presenter::PrepareHmdFrame.)
            slot.views[eye] = make_view(vk::ComponentSwizzle::eOne);
            if (!slot.storage_views[eye] || !slot.views[eye]) {
                return false;
            }
            slot.initialized[eye] = false;
            slot.frame[eye] = 0;
        }
        slot.address = 0;
    }
    present_width = new_width;
    present_height = new_height;
    return true;
}

void Pass::DestroyPresentSlots() {
    for (PresentSlot& slot : present_slots) {
        for (u32 eye = 0; eye < 2; ++eye) {
            if (slot.views[eye]) {
                device.destroyImageView(slot.views[eye]);
            }
            if (slot.storage_views[eye]) {
                device.destroyImageView(slot.storage_views[eye]);
            }
            slot.views[eye] = nullptr;
            slot.storage_views[eye] = nullptr;
            slot.images[eye].reset();
            slot.frame[eye] = 0;
        }
        slot.address = 0;
    }
    present_width = 0;
    present_height = 0;
}

bool Pass::Reconfigure(const Setup& wanted) {
    g_jitter_wanted.store(false, std::memory_order_relaxed);
    if (setup.width != 0 || present_width != 0) {
        // Whatever is queued (and the helper's work it waits for) is finished first.
        scheduler.EndRendering();
        scheduler.Finish();
        helper.reset();
        if (capture && !capture->writing.load()) {
            // (A finished capture's buffer was let go by its writer.)
            if (capture->frames < CaptureFrames) {
                device.unmapMemory(capture->memory);
                device.destroyBuffer(capture->buffer);
                device.freeMemory(capture->memory);
            }
            capture.reset();
        }
        if (up_capture && !up_capture->writing.load()) {
            if (up_capture->frames < UpCapture::Frames) {
                device.unmapMemory(up_capture->memory);
                device.destroyBuffer(up_capture->buffer);
                device.freeMemory(up_capture->memory);
            }
            up_capture.reset();
        }
        DestroyImages();
        DestroyPresentSlots();
    }
    if (!CreateImages(wanted)) {
        return false;
    }
    if (wanted.output_width != wanted.width &&
        !CreatePresentSlots(wanted.output_width, wanted.output_height)) {
        LOG_ERROR(Render_Vulkan, "Farpoint DLSS: the full-size pictures could not be made");
        DestroyPresentSlots();
        images_failed = true;
        return false;
    }
    const int quality = std::clamp(Quality(), 0, 4);
    LOG_INFO(Render_Vulkan, "Farpoint DLSS: {} for eyes drawn at {}x{}, shown at {}x{}",
             wanted.output_width != wanted.width ? QualityNames[quality] : "DLAA", wanted.width,
             wanted.height, wanted.output_width, wanted.output_height);
    return true;
}

bool Pass::MakeSemaphores() {
#ifdef _WIN32
    if (to_helper) {
        return true;
    }
    const auto get_handle = reinterpret_cast<GetSemaphoreWin32HandleFn>(
        VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(static_cast<VkDevice>(device),
                                                          "vkGetSemaphoreWin32HandleKHR"));
    const auto make = [&](vk::Semaphore& semaphore, u64& handle_out) {
        const vk::SemaphoreTypeCreateInfo type{
            .semaphoreType = vk::SemaphoreType::eTimeline,
            .initialValue = 0,
        };
        const vk::ExportSemaphoreCreateInfo exported{
            .pNext = &type,
            .handleTypes = vk::ExternalSemaphoreHandleTypeFlagBits::eOpaqueWin32,
        };
        const auto [result, created] = device.createSemaphore({.pNext = &exported});
        if (result != vk::Result::eSuccess) {
            return false;
        }
        semaphore = created;
        const SemaphoreGetWin32HandleInfo info{
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR,
            .pNext = nullptr,
            .semaphore = static_cast<VkSemaphore>(created),
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT,
        };
        HANDLE handle{};
        if (get_handle == nullptr ||
            get_handle(static_cast<VkDevice>(device), &info, &handle) != VK_SUCCESS) {
            return false;
        }
        handle_out = reinterpret_cast<u64>(handle);
        return true;
    };
    if (!make(to_helper, to_helper_handle) || !make(from_helper, from_helper_handle)) {
        LOG_ERROR(Render_Vulkan, "Farpoint DLAA: the semaphores for the helper cannot be made");
        return false;
    }
    return true;
#else
    return false;
#endif
}

bool Pass::StartHelper() {
#ifdef _WIN32
    if (!MakeSemaphores()) {
        return false;
    }
    helper = std::make_unique<Helper>();
    Helper* const h = helper.get();
    Protocol::Hello hello{};
    hello.magic = Protocol::Magic;
    hello.version = Protocol::Version;
    hello.type = Protocol::Type::Hello;
    hello.width = setup.width;
    hello.height = setup.height;
    hello.output_width = setup.output_width;
    hello.output_height = setup.output_height;
    // DLAA works on the HDR scene; upscaling on the tone-mapped picture.
    hello.hdr = setup.output_width == setup.width ? 1 : 0;
    const auto ids = instance.GetPhysicalDevice()
                         .getProperties2<vk::PhysicalDeviceProperties2,
                                         vk::PhysicalDeviceIDProperties>();
    const auto& id = ids.get<vk::PhysicalDeviceIDProperties>();
    std::copy(id.deviceLUID.begin(), id.deviceLUID.end(), hello.adapter_luid);
    hello.quality = setup.quality;
    hello.preset = 0;
    std::array<u64, 2 * Protocol::ImagesPerEye> handles{};
    for (u32 eye = 0; eye < 2; ++eye) {
        for (u32 kind = 0; kind < Kinds; ++kind) {
            handles[eye * Kinds + kind] = eyes[eye].images[kind].handle;
            hello.image_sizes[eye * Kinds + kind] = eyes[eye].images[kind].size;
        }
    }
    const u64 semaphores[2] = {to_helper_handle, from_helper_handle};
    const vk::Device dev = device;
    const vk::Semaphore done = from_helper;

    h->thread = std::jthread([h, hello, handles, semaphores, dev, done](std::stop_token stop) {
        Common::SetCurrentThreadName("shadPS4:FarpointDlssHelper");
        const auto fail = [&](const std::string& why) {
            std::scoped_lock lock{h->fail_mutex};
            if (h->state.load() == Helper::State::Failed) {
                return;
            }
            h->state.store(Helper::State::Failed);
            LOG_ERROR(Render_Vulkan, "Farpoint DLAA: the helper is not usable: {}", why);
            if (h->process != nullptr) {
                TerminateProcess(h->process, 1);
            }
            // Whatever the emulator's queue is waiting for from it is let go.
            const u64 sent = h->sent.load();
            const auto [result, reached] = dev.getSemaphoreCounterValue(done);
            if (result == vk::Result::eSuccess && sent > reached) {
                (void)dev.signalSemaphore(vk::SemaphoreSignalInfo{.semaphore = done, .value = sent});
            }
        };

        // Started next to the emulator, with its log in the emulator's log folder.
        wchar_t module_path[MAX_PATH]{};
        GetModuleFileNameW(nullptr, module_path, MAX_PATH);
        const std::filesystem::path folder = std::filesystem::path{module_path}.parent_path();
        const std::filesystem::path program = folder / L"farpoint_dlss_host.exe";
        const std::filesystem::path log_file =
            Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "farpoint_dlss_host.log";
        const std::wstring pid = std::to_wstring(GetCurrentProcessId());
        std::wstring command = L"\"" + program.wstring() + L"\" " + pid + L" \"" +
                               log_file.wstring() + L"\"";
        STARTUPINFOW startup{.cb = sizeof(STARTUPINFOW)};
        PROCESS_INFORMATION info{};
        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                            nullptr, folder.wstring().c_str(), &startup, &info)) {
            return fail(fmt::format("farpoint_dlss_host.exe could not be started (error {})",
                                    GetLastError()));
        }
        CloseHandle(info.hThread);
        h->process = info.hProcess;
        LOG_INFO(Render_Vulkan, "Farpoint DLAA: helper started (process {})", info.dwProcessId);

        const std::wstring pipe_name = std::wstring{Protocol::PipePrefix} + pid;
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while (h->pipe == INVALID_HANDLE_VALUE) {
            if (stop.stop_requested()) {
                return;
            }
            if (WaitForSingleObject(h->process, 0) == WAIT_OBJECT_0) {
                return fail("it ended before it was ready (see farpoint_dlss_host.log)");
            }
            if (std::chrono::steady_clock::now() > give_up) {
                return fail("it did not open its pipe within 10 s");
            }
            if (WaitNamedPipeW(pipe_name.c_str(), 200)) {
                h->pipe = CreateFileW(pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                      OPEN_EXISTING, 0, nullptr);
            } else {
                Sleep(50);
            }
        }

        Protocol::Hello message = hello;
        const auto share = [&](u64 handle) -> u64 {
            HANDLE theirs{};
            if (!DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(handle),
                                 h->process, &theirs, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
                return 0;
            }
            return reinterpret_cast<u64>(theirs);
        };
        for (size_t i = 0; i < handles.size(); ++i) {
            message.images[i] = share(handles[i]);
        }
        message.to_helper = share(semaphores[0]);
        message.from_helper = share(semaphores[1]);
        DWORD written = 0;
        if (!WriteFile(h->pipe, &message, sizeof(message), &written, nullptr) ||
            written != sizeof(message)) {
            return fail("it could not be told what to do");
        }
        Protocol::Ready ready{};
        DWORD read = 0;
        u8* bytes = reinterpret_cast<u8*>(&ready);
        DWORD remaining = sizeof(ready);
        while (remaining > 0) {
            if (!ReadFile(h->pipe, bytes, remaining, &read, nullptr) || read == 0) {
                return fail("it ended while starting (see farpoint_dlss_host.log)");
            }
            bytes += read;
            remaining -= read;
        }
        ready.text[sizeof(ready.text) - 1] = 0;
        if (ready.magic != Protocol::Magic || ready.type != Protocol::Type::Ready || !ready.ok) {
            return fail(ready.text);
        }
        LOG_INFO(Render_Vulkan, "Farpoint DLAA: helper ready: {}", ready.text);
        h->state.store(Helper::State::Ready);

        // From now on: does it live, and does it keep up?
        while (!stop.stop_requested() && h->state.load() == Helper::State::Ready) {
            Sleep(50);
            if (WaitForSingleObject(h->process, 0) == WAIT_OBJECT_0) {
                DWORD code = 0;
                GetExitCodeProcess(h->process, &code);
                return fail(fmt::format("it ended (code {}; see farpoint_dlss_host.log)", code));
            }
            const u64 sent = h->sent.load();
            const auto [result, reached] = dev.getSemaphoreCounterValue(done);
            if (result == vk::Result::eSuccess && reached < sent &&
                NowMs() - h->sent_at.load() > 2000) {
                return fail(fmt::format("job {} not done after 2 s (done: {})", sent, reached));
            }
        }
    });
    return true;
#else
    return false;
#endif
}

void Pass::OnSubmit(SubmitInfo& info) {
    if (const u64 job = wait_for.load(std::memory_order_acquire); job != 0 && from_helper) {
        info.AddWait(from_helper, job);
    }
}

void Pass::Barrier(vk::CommandBuffer cmdbuf, vk::Image image, vk::ImageLayout from,
                   vk::ImageLayout to, vk::PipelineStageFlags2 src_stage,
                   vk::AccessFlags2 src_access, vk::PipelineStageFlags2 dst_stage,
                   vk::AccessFlags2 dst_access, u32 src_family, u32 dst_family) {
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
        .oldLayout = from,
        .newLayout = to,
        .srcQueueFamilyIndex = src_family,
        .dstQueueFamilyIndex = dst_family,
        .image = image,
        .subresourceRange{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .levelCount = 1,
            .layerCount = 1,
        },
    };
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &barrier,
    });
}

/// The image for use here, in `layout`: taken back from the helper if it has it. (Its
/// contents are not kept unless it comes from the helper.)
void Pass::Take(vk::CommandBuffer cmdbuf, SharedImage& image, vk::ImageLayout layout,
                vk::PipelineStageFlags2 stage, vk::AccessFlags2 access) {
    if (image.external) {
        Barrier(cmdbuf, image.image, vk::ImageLayout::eGeneral, layout,
                vk::PipelineStageFlagBits2::eNone, vk::AccessFlagBits2::eNone, stage, access,
                VK_QUEUE_FAMILY_EXTERNAL, family);
        image.external = false;
    } else {
        Barrier(cmdbuf, image.image, vk::ImageLayout::eUndefined, layout,
                vk::PipelineStageFlagBits2::eAllCommands,
                vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite, stage,
                access);
    }
    image.initialized = true;
}

/// The image to the helper, in the General layout, after what was done to it in `layout`.
void Pass::Give(vk::CommandBuffer cmdbuf, SharedImage& image, vk::ImageLayout layout,
                vk::PipelineStageFlags2 stage, vk::AccessFlags2 access) {
    Barrier(cmdbuf, image.image, image.initialized ? layout : vk::ImageLayout::eUndefined,
            vk::ImageLayout::eGeneral, stage, access, vk::PipelineStageFlagBits2::eNone,
            vk::AccessFlagBits2::eNone, family, VK_QUEUE_FAMILY_EXTERNAL);
    image.external = true;
    image.initialized = true;
}

void Pass::Off() {
    g_jitter_wanted.store(false, std::memory_order_relaxed);
    if (last_mode != 0) {
        LOG_INFO(Render_Vulkan, "Farpoint DLAA: mode 0 (off)");
        last_mode = 0;
    }
}

bool Pass::SendJob(vk::CommandBuffer cmdbuf, int eye, float jitter_x, float jitter_y, bool reset) {
    constexpr auto Transfer = vk::PipelineStageFlagBits2::eTransfer;
    constexpr auto Compute = vk::PipelineStageFlagBits2::eComputeShader;
    constexpr auto ShaderRw = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite;
    constexpr auto Read = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eTransferRead;
    EyeImages& e = eyes[eye];
    // The inputs to the helper; its output image goes to it as well the first time.
    Give(cmdbuf, e.images[Color], vk::ImageLayout::eGeneral, Compute | Transfer, ShaderRw | Read);
    Give(cmdbuf, e.images[Motion], vk::ImageLayout::eGeneral, Compute | Transfer,
         vk::AccessFlagBits2::eShaderWrite | Read);
    Give(cmdbuf, e.images[Depth], vk::ImageLayout::eGeneral, Compute | Transfer,
         vk::AccessFlagBits2::eShaderWrite | Read);
    if (!e.images[Output].external) {
        Give(cmdbuf, e.images[Output], vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eNone,
             vk::AccessFlagBits2::eNone);
    }
    const u64 job = ++jobs;
    SubmitInfo submit{};
    submit.AddSignal(to_helper, job);
    scheduler.Flush(submit);

    Protocol::Job message{};
    message.magic = Protocol::Magic;
    message.type = Protocol::Type::Job;
    message.job = job;
    message.eye = static_cast<u32>(eye);
    message.reset = e.reset || reset ? 1 : 0;
    const int flip = JitterFlip();
    message.jitter_x = (flip & 1) != 0 ? -jitter_x : jitter_x;
    message.jitter_y = (flip & 2) != 0 ? -jitter_y : jitter_y;
    helper->sent_at.store(NowMs());
    helper->sent.store(job);
    // (From here every submission waits for the helper's output of this job.)
    wait_for.store(job, std::memory_order_release);
    e.reset = false;
#ifdef _WIN32
    DWORD written = 0;
    if (!WriteFile(helper->pipe, &message, sizeof(message), &written, nullptr) ||
        written != sizeof(message)) {
        std::scoped_lock lock{helper->fail_mutex};
        if (helper->state.load() != Helper::State::Failed) {
            helper->state.store(Helper::State::Failed);
            LOG_ERROR(Render_Vulkan, "Farpoint DLAA: the helper cannot be reached: off");
            const auto [counter_result, reached] = device.getSemaphoreCounterValue(from_helper);
            if (counter_result == vk::Result::eSuccess && reached < job) {
                (void)device.signalSemaphore(
                    vk::SemaphoreSignalInfo{.semaphore = from_helper, .value = job});
            }
        }
        return false;
    }
#endif
    return true;
}

void Pass::Sharpen(vk::CommandBuffer cmdbuf, vk::ImageView source, vk::ImageView target,
                   u32 sharpen_width, u32 sharpen_height, float sharpness) {
    const std::array sharpen_infos{
        vk::DescriptorImageInfo{.imageView = source, .imageLayout = vk::ImageLayout::eGeneral},
        vk::DescriptorImageInfo{.imageView = target, .imageLayout = vk::ImageLayout::eGeneral},
    };
    const std::array sharpen_writes{
        vk::WriteDescriptorSet{
            .dstBinding = 0,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eStorageImage,
            .pImageInfo = &sharpen_infos[0],
        },
        vk::WriteDescriptorSet{
            .dstBinding = 1,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eStorageImage,
            .pImageInfo = &sharpen_infos[1],
        },
    };
    const SharpenPush sharpen_push{
        .size = {static_cast<s32>(sharpen_width), static_cast<s32>(sharpen_height)},
        .sharpness = sharpness,
    };
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, sharpen_pipeline.get());
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, sharpen_layout.get(), 0,
                                sharpen_writes);
    cmdbuf.pushConstants(sharpen_layout.get(), vk::ShaderStageFlagBits::eCompute, 0,
                         sizeof(SharpenPush), &sharpen_push);
    cmdbuf.dispatch((sharpen_width + 7) / 8, (sharpen_height + 7) / 8, 1);
}

bool Pass::Apply(int eye, u32 eye_width, u32 eye_height, VideoCore::Image& scene,
                 VideoCore::Image& depth, vk::ImageView depth_view, const Camera& camera) {
    const int mode = Mode();
    if (mode != last_mode) {
        LOG_INFO(Render_Vulkan, "Farpoint DLAA: mode {} ({})", mode,
                 mode == 0 ? "off" : mode == 1 ? "DLAA" : "motion vectors shown");
        last_mode = mode;
        for (EyeImages& e : eyes) {
            e.reset = true;
        }
    }
    if (mode == 0 || eye < 0 || eye > 1) {
        return false;
    }
    if (scene.info.pixel_format != vk::Format::eR16G16B16A16Sfloat ||
        scene.info.size.width < camera.origin + eye_width || scene.info.size.height < eye_height ||
        depth.info.size.width < camera.origin + eye_width || depth.info.size.height < eye_height ||
        eye_width == 0 || eye_height == 0) {
        static u32 refusals = 0;
        if (refusals++ < 8) {
            LOG_WARNING(Render_Vulkan,
                        "Farpoint DLAA: left out: scene {}x{} {}, depth {}x{}, eye {}x{}",
                        scene.info.size.width, scene.info.size.height,
                        vk::to_string(scene.info.pixel_format), depth.info.size.width,
                        depth.info.size.height, eye_width, eye_height);
        }
        return false;
    }

    // What the images are to be: DLAA at the eyes' size, or upscaling to the game's full size
    // once the game draws smaller. (While the game changes size, eyes of the size not wanted
    // are left as they are, so the helper is made anew only once.)
    const float ratio = mode == 1 ? UpscaleRatio() : 0.0f;
    const u32 full_width = g_output_width.load(std::memory_order_relaxed);
    const u32 full_height = g_output_height.load(std::memory_order_relaxed);
    Setup wanted{.width = eye_width,
                 .height = eye_height,
                 .output_width = eye_width,
                 .output_height = eye_height,
                 .quality = 5};
    if (ratio > 0.0f) {
        // (The game's render size for the ratio: see Upscale in vr_tracker.cpp.)
        const u32 expected = std::max<u32>(
            64, static_cast<u32>(std::lround(static_cast<double>(full_width) * ratio)));
        if (full_width == 0 || eye_width != expected) {
            return false; // not yet drawn at the size for this quality
        }
        wanted.output_width = full_width;
        wanted.output_height = full_height;
        wanted.quality = NgxQualities[std::clamp(Quality(), 0, 4)];
    } else if (full_width != 0 && eye_width < full_width) {
        return false; // not yet back to the full size
    }
    if (wanted != setup && (images_failed || !Reconfigure(wanted))) {
        return false;
    }
    const bool upscaling = setup.output_width != setup.width;
    if (mode == 1) {
        if (!helper && !StartHelper()) {
            static bool said = false;
            if (!said) {
                said = true;
                LOG_ERROR(Render_Vulkan, "Farpoint DLAA: the helper could not be started");
            }
            return false;
        }
        const auto state = helper ? helper->state.load() : Helper::State::Failed;
        if (state != Helper::State::Ready) {
            g_jitter_wanted.store(false, std::memory_order_relaxed);
            if (state == Helper::State::Failed && upscaling &&
                !g_upscale_failed.exchange(true, std::memory_order_relaxed)) {
                LOG_ERROR(Render_Vulkan,
                          "Farpoint DLSS: upscaling given up (the helper failed); the game "
                          "draws at its full size again");
            }
            return false;
        }
    }
    g_jitter_wanted.store(mode == 1 && !(upscaling && SpatialControl()), std::memory_order_relaxed);
    if (const u32 requests = g_capture_requests.load(std::memory_order_relaxed);
        requests != capture_requests_seen && eye == 0) {
        capture_requests_seen = requests;
        if (mode == 1 && upscaling) {
            if (up_capture && up_capture->writing.load()) {
                LOG_WARNING(Render_Vulkan,
                            "Farpoint DLSS: the last capture is still being written");
            } else {
                if (up_capture && up_capture->frames < UpCapture::Frames) {
                    scheduler.EndRendering();
                    scheduler.Finish();
                    device.unmapMemory(up_capture->memory);
                    device.destroyBuffer(up_capture->buffer);
                    device.freeMemory(up_capture->memory);
                }
                up_capture.reset();
                if (!StartUpCapture()) {
                    LOG_ERROR(Render_Vulkan, "Farpoint DLSS: no memory for a capture");
                }
            }
        } else if (mode != 1) {
            LOG_WARNING(Render_Vulkan, "Farpoint DLAA: a capture needs DLAA on");
        } else if (capture && capture->writing.load()) {
            LOG_WARNING(Render_Vulkan, "Farpoint DLAA: the last capture is still being written");
        } else {
            if (capture && capture->frames < CaptureFrames) {
                // One left unfinished (DLAA was turned off during it): its buffer is let go once
                // the GPU is done with it, and a new one started.
                LOG_INFO(Render_Vulkan, "Farpoint DLAA: unfinished capture ({} frames) dropped",
                         capture->frames);
                scheduler.EndRendering();
                scheduler.Finish();
                device.unmapMemory(capture->memory);
                device.destroyBuffer(capture->buffer);
                device.freeMemory(capture->memory);
            }
            capture.reset();
            if (!StartCapture(eye_width, eye_height)) {
                LOG_ERROR(Render_Vulkan, "Farpoint DLAA: no memory for a capture");
            }
        }
    }
    const bool capturing = mode == 1 && !upscaling && eye == 0 && capture &&
                           !capture->writing.load() && capture->frames < CaptureFrames;

    scheduler.EndRendering();
    if (!upscaling) {
        runtime.Transit(&scene, vk::ImageLayout::eTransferSrcOptimal,
                        vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
    }
    runtime.Transit(&depth, vk::ImageLayout::eDepthStencilReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eComputeShader,
                    vk::AccessFlagBits2::eShaderRead);
    runtime.FlushBarriers();

    vk::CommandBuffer cmdbuf = scheduler.CommandBuffer();
    EyeImages& e = eyes[eye];
    SharedImage& color = e.images[Color];
    SharedImage& motion = e.images[Motion];
    SharedImage& depth_copy = e.images[Depth];
    SharedImage& output = e.images[Output];
    const s32 origin = static_cast<s32>(camera.origin);
    const vk::ImageSubresourceLayers color_layer{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .layerCount = 1,
    };
    constexpr auto Transfer = vk::PipelineStageFlagBits2::eTransfer;
    constexpr auto Compute = vk::PipelineStageFlagBits2::eComputeShader;
    constexpr auto ShaderRw = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite;

    // The eye's colour, on its own (while upscaling it comes at the FXAA draw); then motion
    // vectors and depth (and, in mode 2, the tint).
    if (upscaling) {
        Take(cmdbuf, color, vk::ImageLayout::eGeneral, Compute, ShaderRw);
    } else {
        Take(cmdbuf, color, vk::ImageLayout::eTransferDstOptimal, Transfer,
             vk::AccessFlagBits2::eTransferWrite);
        cmdbuf.copyImage(scene.GetImage(), vk::ImageLayout::eTransferSrcOptimal, color.image,
                         vk::ImageLayout::eTransferDstOptimal,
                         vk::ImageCopy{
                             .srcSubresource = color_layer,
                             .srcOffset = {origin, 0, 0},
                             .dstSubresource = color_layer,
                             .extent = {eye_width, eye_height, 1},
                         });
        Barrier(cmdbuf, color.image, vk::ImageLayout::eTransferDstOptimal,
                vk::ImageLayout::eGeneral, Transfer, vk::AccessFlagBits2::eTransferWrite, Compute,
                ShaderRw);
    }
    Take(cmdbuf, motion, vk::ImageLayout::eGeneral, Compute, vk::AccessFlagBits2::eShaderWrite);
    Take(cmdbuf, depth_copy, vk::ImageLayout::eGeneral, Compute,
         vk::AccessFlagBits2::eShaderWrite);

    const std::array image_infos{
        vk::DescriptorImageInfo{
            .imageView = depth_view,
            .imageLayout = vk::ImageLayout::eDepthStencilReadOnlyOptimal,
        },
        vk::DescriptorImageInfo{.imageView = motion.view, .imageLayout = vk::ImageLayout::eGeneral},
        vk::DescriptorImageInfo{.imageView = depth_copy.view,
                                .imageLayout = vk::ImageLayout::eGeneral},
        vk::DescriptorImageInfo{.imageView = color.view, .imageLayout = vk::ImageLayout::eGeneral},
    };
    const std::array writes{
        vk::WriteDescriptorSet{
            .dstBinding = 0,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            .pImageInfo = &image_infos[0],
        },
        vk::WriteDescriptorSet{
            .dstBinding = 1,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eStorageImage,
            .pImageInfo = &image_infos[1],
        },
        vk::WriteDescriptorSet{
            .dstBinding = 2,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eStorageImage,
            .pImageInfo = &image_infos[2],
        },
        vk::WriteDescriptorSet{
            .dstBinding = 3,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eStorageImage,
            .pImageInfo = &image_infos[3],
        },
    };
    Push push{};
    std::copy(camera.clip_to_prev.begin(), camera.clip_to_prev.end(), push.clip_to_prev);
    push.origin[0] = origin;
    push.origin[1] = 0;
    push.size[0] = static_cast<s32>(eye_width);
    push.size[1] = static_cast<s32>(eye_height);
    push.mode = mode == 2 ? 1 : 0;
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.get());
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, pipeline_layout.get(), 0,
                                writes);
    cmdbuf.pushConstants(pipeline_layout.get(), vk::ShaderStageFlagBits::eCompute, 0,
                         sizeof(Push), &push);
    cmdbuf.dispatch((eye_width + 7) / 8, (eye_height + 7) / 8, 1);

    if (upscaling) {
        // Kept for the FXAA draw (FinishUpscale).
        e.prepared = true;
        e.origin = origin;
        e.jitter_x = camera.jitter_x;
        e.jitter_y = camera.jitter_y;
        e.camera_reset = camera.reset;
        e.clip_to_prev = camera.clip_to_prev;
        e.taa_index = camera.view != nullptr ? camera.view[0x890 / 4] : 0.0f;
        e.taa_count = camera.view != nullptr ? camera.view[0x890 / 4 + 1] : 0.0f;
        runtime.FlushBarriers();
        return true;
    }

    vk::Image result = color.image;
    vk::ImageLayout output_layout = vk::ImageLayout::eTransferSrcOptimal;
    if (mode == 2) {
        Barrier(cmdbuf, color.image, vk::ImageLayout::eGeneral,
                vk::ImageLayout::eTransferSrcOptimal, Compute, vk::AccessFlagBits2::eShaderWrite,
                Transfer, vk::AccessFlagBits2::eTransferRead);
    } else {
        if (capturing) {
            CaptureInputs(cmdbuf, e, camera);
        }
        (void)SendJob(cmdbuf, eye, camera.jitter_x, camera.jitter_y, camera.reset);

        cmdbuf = scheduler.CommandBuffer();
        const float sharpness = Sharpening();
        if (sharpness > 0.0f) {
            // Sharpened into the colour image (the helper is done with it), which is then
            // what goes back into the scene.
            Take(cmdbuf, output, vk::ImageLayout::eGeneral, Compute | Transfer,
                 vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eTransferRead);
            Take(cmdbuf, color, vk::ImageLayout::eGeneral, Compute,
                 vk::AccessFlagBits2::eShaderWrite);
            output_layout = vk::ImageLayout::eGeneral;
            Sharpen(cmdbuf, output.view, color.view, eye_width, eye_height, sharpness);
            Barrier(cmdbuf, color.image, vk::ImageLayout::eGeneral,
                    vk::ImageLayout::eTransferSrcOptimal, Compute,
                    vk::AccessFlagBits2::eShaderWrite, Transfer,
                    vk::AccessFlagBits2::eTransferRead);
            result = color.image;
        } else {
            Take(cmdbuf, output, vk::ImageLayout::eTransferSrcOptimal, Transfer,
                 vk::AccessFlagBits2::eTransferRead);
            output_layout = vk::ImageLayout::eTransferSrcOptimal;
            result = output.image;
        }
        if (capturing) {
            CaptureOutput(cmdbuf, output, output_layout);
            cmdbuf = scheduler.CommandBuffer();
        }
    }

    runtime.Transit(&scene, vk::ImageLayout::eTransferDstOptimal, Transfer,
                    vk::AccessFlagBits2::eTransferWrite);
    runtime.FlushBarriers();
    cmdbuf = scheduler.CommandBuffer();
    cmdbuf.copyImage(result, vk::ImageLayout::eTransferSrcOptimal, scene.GetImage(),
                     vk::ImageLayout::eTransferDstOptimal,
                     vk::ImageCopy{
                         .srcSubresource = color_layer,
                         .dstSubresource = color_layer,
                         .dstOffset = {origin, 0, 0},
                         .extent = {eye_width, eye_height, 1},
                     });
    if (mode == 1) {
        // Back to the helper for the next frame.
        Give(cmdbuf, output, output_layout, Compute | Transfer,
             vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eTransferRead);
    }
    // Back to what the tone mapper's draw had asked for.
    runtime.Transit(&scene, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eShaderRead);
    runtime.FlushBarriers();
    return true;
}

bool Pass::FinishUpscale(int eye, VideoCore::Image& picture, vk::ImageView picture_view,
                         VAddr frame_address) {
    if (eye < 0 || eye > 1) {
        return false;
    }
    EyeImages& e = eyes[eye];
    const bool prepared = std::exchange(e.prepared, false);
    if (!prepared || Mode() != 1 || setup.output_width == setup.width || !helper ||
        helper->state.load() != Helper::State::Ready || present_width == 0) {
        return false;
    }
    if (picture.info.size.width < static_cast<u32>(e.origin) + setup.width ||
        picture.info.size.height < setup.height || picture.info.num_samples != 1) {
        static u32 refusals = 0;
        if (refusals++ < 8) {
            LOG_WARNING(Render_Vulkan,
                        "Farpoint DLSS: the tone-mapped picture {}x{} {} does not hold eye {} "
                        "({}x{} at {})",
                        picture.info.size.width, picture.info.size.height,
                        vk::to_string(picture.info.pixel_format), eye, setup.width, setup.height,
                        e.origin);
        }
        return false;
    }
    constexpr auto Transfer = vk::PipelineStageFlagBits2::eTransfer;
    constexpr auto Compute = vk::PipelineStageFlagBits2::eComputeShader;
    constexpr auto ShaderRw = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite;

    scheduler.EndRendering();
    runtime.Transit(&picture, vk::ImageLayout::eShaderReadOnlyOptimal, Compute,
                    vk::AccessFlagBits2::eShaderRead);
    runtime.FlushBarriers();
    vk::CommandBuffer cmdbuf = scheduler.CommandBuffer();

    // The eye's part of the tone-mapped picture into the colour image, read through the FXAA
    // draw's own view of it (its channel order and sRGB are the game's: build 76 copied the
    // image as stored and showed red and blue swapped).
    SharedImage& color = e.images[Color];
    SharedImage& output = e.images[Output];
    Take(cmdbuf, color, vk::ImageLayout::eGeneral, Compute, vk::AccessFlagBits2::eShaderWrite);
    const vk::ImageSubresourceLayers color_layer{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .layerCount = 1,
    };
    const s32 w = static_cast<s32>(setup.width);
    const s32 h = static_cast<s32>(setup.height);
    {
        const std::array infos{
            vk::DescriptorImageInfo{.imageView = picture_view,
                                    .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
            vk::DescriptorImageInfo{.imageView = color.view,
                                    .imageLayout = vk::ImageLayout::eGeneral},
        };
        const std::array writes{
            vk::WriteDescriptorSet{
                .dstBinding = 0,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                .pImageInfo = &infos[0],
            },
            vk::WriteDescriptorSet{
                .dstBinding = 1,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eStorageImage,
                .pImageInfo = &infos[1],
            },
        };
        const PicturePush push{.origin = {e.origin, 0}, .size = {w, h}};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, picture_pipeline.get());
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, picture_layout.get(), 0,
                                    writes);
        cmdbuf.pushConstants(picture_layout.get(), vk::ShaderStageFlagBits::eCompute, 0,
                             sizeof(PicturePush), &push);
        cmdbuf.dispatch((setup.width + 7) / 8, (setup.height + 7) / 8, 1);
    }
    const bool control = SpatialControl();
    const vk::ImageLayout color_layout =
        control ? vk::ImageLayout::eTransferSrcOptimal : vk::ImageLayout::eGeneral;
    Barrier(cmdbuf, color.image, vk::ImageLayout::eGeneral, color_layout, Compute,
            vk::AccessFlagBits2::eShaderWrite, Compute | Transfer,
            ShaderRw | vk::AccessFlagBits2::eTransferRead);
    const bool capturing = up_capture && !up_capture->writing.load() &&
                           up_capture->frames < UpCapture::Frames &&
                           up_capture->in_width == setup.width && (eye == 0 || up_capture->left_in);
    if (capturing) {
        UpCaptureInputs(cmdbuf, eye, e, color_layout);
    }
    const auto picture_back = [&] {
        // Back to what the FXAA draw had asked for.
        runtime.Transit(&picture, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead);
        runtime.FlushBarriers();
    };
    if (!control && !SendJob(cmdbuf, eye, e.jitter_x, e.jitter_y, e.camera_reset)) {
        picture_back();
        return false;
    }

    // DLSS's picture into this frame's full-size picture of the eye (sharpened on the way).
    cmdbuf = scheduler.CommandBuffer();
    if (eye == 0) {
        ++present_frame;
        next_slot = (next_slot + 1) % static_cast<u32>(present_slots.size());
        PresentSlot& fresh = present_slots[next_slot];
        fresh.address = frame_address;
        fresh.frame = {};
    }
    PresentSlot& slot = present_slots[next_slot];
    const bool same_frame =
        slot.address == frame_address && (eye == 0 || slot.frame[0] == present_frame);
    const vk::Image target = *slot.images[eye];
    const vk::ImageLayout target_from = slot.initialized[eye]
                                            ? vk::ImageLayout::eShaderReadOnlyOptimal
                                            : vk::ImageLayout::eUndefined;
    const float sharpness = Sharpening();
    vk::ImageLayout output_layout = vk::ImageLayout::eGeneral;
    if (control) {
        // The smaller picture scaled up, bilinear, in DLSS's place (the colour image is ours;
        // the helper gets nothing this frame).
        Barrier(cmdbuf, target, target_from, vk::ImageLayout::eTransferDstOptimal,
                vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead,
                Transfer, vk::AccessFlagBits2::eTransferWrite);
        cmdbuf.blitImage(
            color.image, vk::ImageLayout::eTransferSrcOptimal, target,
            vk::ImageLayout::eTransferDstOptimal,
            vk::ImageBlit{
                .srcSubresource = color_layer,
                .srcOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{w, h, 1}},
                .dstSubresource = color_layer,
                .dstOffsets = std::array{vk::Offset3D{0, 0, 0},
                                         vk::Offset3D{static_cast<s32>(setup.output_width),
                                                      static_cast<s32>(setup.output_height), 1}},
            },
            vk::Filter::eLinear);
        Barrier(cmdbuf, target, vk::ImageLayout::eTransferDstOptimal,
                vk::ImageLayout::eShaderReadOnlyOptimal, Transfer,
                vk::AccessFlagBits2::eTransferWrite, vk::PipelineStageFlagBits2::eFragmentShader,
                vk::AccessFlagBits2::eShaderRead);
    } else if (sharpness > 0.0f) {
        Take(cmdbuf, output, vk::ImageLayout::eGeneral, Compute, vk::AccessFlagBits2::eShaderRead);
        Barrier(cmdbuf, target, target_from, vk::ImageLayout::eGeneral,
                vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead,
                Compute, vk::AccessFlagBits2::eShaderWrite);
        Sharpen(cmdbuf, output.view, slot.storage_views[eye], setup.output_width,
                setup.output_height, sharpness);
        Barrier(cmdbuf, target, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                Compute, vk::AccessFlagBits2::eShaderWrite,
                vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead);
        output_layout = vk::ImageLayout::eGeneral;
    } else {
        Take(cmdbuf, output, vk::ImageLayout::eTransferSrcOptimal, Transfer,
             vk::AccessFlagBits2::eTransferRead);
        Barrier(cmdbuf, target, target_from, vk::ImageLayout::eTransferDstOptimal,
                vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead,
                Transfer, vk::AccessFlagBits2::eTransferWrite);
        cmdbuf.copyImage(output.image, vk::ImageLayout::eTransferSrcOptimal, target,
                         vk::ImageLayout::eTransferDstOptimal,
                         vk::ImageCopy{
                             .srcSubresource = color_layer,
                             .dstSubresource = color_layer,
                             .extent = {setup.output_width, setup.output_height, 1},
                         });
        Barrier(cmdbuf, target, vk::ImageLayout::eTransferDstOptimal,
                vk::ImageLayout::eShaderReadOnlyOptimal, Transfer,
                vk::AccessFlagBits2::eTransferWrite, vk::PipelineStageFlagBits2::eFragmentShader,
                vk::AccessFlagBits2::eShaderRead);
        output_layout = vk::ImageLayout::eTransferSrcOptimal;
    }
    slot.initialized[eye] = true;
    slot.frame[eye] = same_frame ? present_frame : 0;
    if (capturing) {
        UpCapturePresent(cmdbuf, eye, target, next_slot, frame_address);
        cmdbuf = scheduler.CommandBuffer();
    }
    if (!control) {
        // Back to the helper for the next frame.
        Give(cmdbuf, output, output_layout, Compute | Transfer,
             vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eTransferRead);
    }
    picture_back();
    return true;
}

std::optional<Pass::Presented> Pass::FindPresented(VAddr frame_address) const {
    if (Mode() != 1 || setup.output_width == setup.width || present_width == 0) {
        return std::nullopt;
    }
    for (const PresentSlot& slot : present_slots) {
        if (slot.address == frame_address && slot.frame[0] != 0 && slot.frame[0] == slot.frame[1]) {
            ++lookup_counts[std::min<u64>(present_frame - slot.frame[0], 2)];
            if (up_capture && !up_capture->writing.load() &&
                up_capture->frames < UpCapture::Frames) {
                up_capture->lookups.push_back(fmt::format("{},{:#x},{},{}", NowMs(), frame_address,
                                                          slot.frame[0], present_frame));
            }
            return Presented{.views = slot.views, .width = present_width, .height = present_height};
        }
    }
    ++lookup_counts[3];
    if (up_capture && !up_capture->writing.load() && up_capture->frames < UpCapture::Frames) {
        up_capture->lookups.push_back(
            fmt::format("{},{:#x},-1,{}", NowMs(), frame_address, present_frame));
    }
    return std::nullopt;
}

std::array<u32, 4> Pass::TakeLookupCounts() {
    return std::exchange(lookup_counts, {});
}

} // namespace Vulkan::FarpointDlss
