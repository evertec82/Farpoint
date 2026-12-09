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
#include <cstdlib>
#include <filesystem>
#include <string_view>

#include "common/assert.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "video_core/host_shaders/farpoint_motion_comp.h"
#include "video_core/renderer_vulkan/vk_farpoint_dlss.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan::FarpointDlss {

namespace {

// The bridge's plain C interface (BetterVR's bvr_ngx_bridge.h, ABI 1): nothing from NVIDIA.
constexpr int BridgeAbi = 1;
constexpr u32 FlagDepthInverted = 2;
constexpr u32 FlagHdr = 4;
constexpr int QualityDlaa = 5;

#pragma pack(push, 8)
struct BridgeImage {
    u64 view;
    u64 image;
    u32 format;
    u32 aspect;
    u32 width;
    u32 height;
};
struct BridgeEval {
    u32 struct_size;
    u32 reset;
    BridgeImage color;
    BridgeImage depth;
    BridgeImage motion;
    BridgeImage output;
    BridgeImage mask;
    float jitter_x;
    float jitter_y;
    float mv_scale_x;
    float mv_scale_y;
    u32 render_width;
    u32 render_height;
    float sharpness;
    u32 reserved;
};
#pragma pack(pop)

using AbiVersionFn = int (*)();
using RequiredExtensionsFn = int (*)(u32*, const char***, u32*, const char***);
using InitFn = int (*)(void*, void*, void*, void*, void*, const wchar_t*);
using CreateFeatureFn = int (*)(void*, void*, int, u32, u32, u32, u32, int, int, u32);
using EvaluateFn = int (*)(void*, int, const BridgeEval*);
using ReleaseFeatureFn = int (*)(int);
using ShutdownFn = void (*)(void*);
using LastErrorFn = const char* (*)();

struct Bridge {
    bool loaded{};
    RequiredExtensionsFn required_extensions{};
    InitFn init{};
    CreateFeatureFn create_feature{};
    EvaluateFn evaluate{};
    ReleaseFeatureFn release_feature{};
    ShutdownFn shutdown{};
    LastErrorFn last_error{};

    std::string Error() const {
        const char* text = last_error != nullptr ? last_error() : nullptr;
        return text != nullptr ? text : "";
    }
};

constexpr const wchar_t* BridgeName = L"BetterVR_DLSS.dll";

const Bridge& GetBridge() {
    static const Bridge bridge = [] {
        Bridge result;
#ifdef _WIN32
        HMODULE module = LoadLibraryW(BridgeName);
        if (module == nullptr) {
            LOG_INFO(Render_Vulkan,
                     "Farpoint DLAA: BetterVR_DLSS.dll is not next to the emulator: no DLAA");
            return result;
        }
        const auto get = [&](const char* name) {
            return reinterpret_cast<void*>(GetProcAddress(module, name));
        };
        const auto abi = reinterpret_cast<AbiVersionFn>(get("BvrNgx_AbiVersion"));
        result.required_extensions =
            reinterpret_cast<RequiredExtensionsFn>(get("BvrNgx_RequiredExtensions"));
        result.init = reinterpret_cast<InitFn>(get("BvrNgx_Init"));
        result.create_feature = reinterpret_cast<CreateFeatureFn>(get("BvrNgx_CreateFeature"));
        result.evaluate = reinterpret_cast<EvaluateFn>(get("BvrNgx_Evaluate"));
        result.release_feature = reinterpret_cast<ReleaseFeatureFn>(get("BvrNgx_ReleaseFeature"));
        result.shutdown = reinterpret_cast<ShutdownFn>(get("BvrNgx_Shutdown"));
        result.last_error = reinterpret_cast<LastErrorFn>(get("BvrNgx_LastError"));
        const bool complete = abi != nullptr && result.required_extensions != nullptr &&
                              result.init != nullptr && result.create_feature != nullptr &&
                              result.evaluate != nullptr && result.release_feature != nullptr &&
                              result.shutdown != nullptr && result.last_error != nullptr;
        if (!complete || abi() != BridgeAbi) {
            LOG_ERROR(Render_Vulkan,
                      "Farpoint DLAA: BetterVR_DLSS.dll is not the expected version (interface "
                      "{}, wanted {}): no DLAA",
                      complete ? abi() : -1, BridgeAbi);
            return Bridge{};
        }
        result.loaded = true;
        LOG_INFO(Render_Vulkan, "Farpoint DLAA: BetterVR_DLSS.dll loaded");
#endif
        return result;
    }();
    return bridge;
}

struct Extensions {
    std::vector<std::string> instance;
    std::vector<std::string> device;
};

const Extensions& GetExtensions() {
    static const Extensions extensions = [] {
        Extensions result;
        const Bridge& bridge = GetBridge();
        if (!bridge.loaded) {
            return result;
        }
        u32 instance_count = 0;
        u32 device_count = 0;
        const char** instance_names = nullptr;
        const char** device_names = nullptr;
        if (bridge.required_extensions(&instance_count, &instance_names, &device_count,
                                       &device_names) != 1) {
            LOG_ERROR(Render_Vulkan, "Farpoint DLAA: the extensions DLSS needs are unknown: {}",
                      bridge.Error());
            return result;
        }
        for (u32 i = 0; i < instance_count && instance_names != nullptr; ++i) {
            result.instance.emplace_back(instance_names[i]);
        }
        for (u32 i = 0; i < device_count && device_names != nullptr; ++i) {
            result.device.emplace_back(device_names[i]);
        }
        LOG_INFO(Render_Vulkan, "Farpoint DLAA: DLSS asks for {} instance and {} device extensions",
                 result.instance.size(), result.device.size());
        return result;
    }();
    return extensions;
}

std::atomic<int> g_mode{-1};

struct Push {
    float clip_to_prev[16];
    s32 origin[2];
    s32 size[2];
    s32 mode;
};
static_assert(sizeof(Push) == 84);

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

std::vector<std::string> InstanceExtensions() {
    return GetExtensions().instance;
}

std::vector<std::string> DeviceExtensions() {
    return GetExtensions().device;
}

Pass::Pass(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_},
      device{instance_.GetDevice()} {
    CreatePipeline();
}

// (DLSS is not shut down: this goes with the device at the end, when nothing that is still
// queued may be waited for safely from here.)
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

void Pass::CreateImages(u32 new_width, u32 new_height) {
    // Images of another size may still be in use by work queued for the GPU: they are kept
    // (an eye's size changes only with the launcher's setting, so this is at most once).
    if (width != 0) {
        for (EyeImages& e : eyes) {
            retired.push_back(std::move(e));
        }
    }
    for (int eye = 0; eye < 2; ++eye) {
        EyeImages& e = eyes[eye];
        e.feature = false;
        e.reset = true;
        const auto make = [&](VideoCore::UniqueImage& image, vk::UniqueImageView& view,
                              vk::Format format, vk::ImageUsageFlags usage, const char* name) {
            view.reset();
            image = VideoCore::UniqueImage(device, instance.GetAllocator());
            image.Create(vk::ImageCreateInfo{
                .imageType = vk::ImageType::e2D,
                .format = format,
                .extent{.width = new_width, .height = new_height, .depth = 1},
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = vk::SampleCountFlagBits::e1,
                .usage = usage,
                .initialLayout = vk::ImageLayout::eUndefined,
            });
            SetObjectName(device, static_cast<vk::Image>(image), "Farpoint DLAA {} #{}", name,
                          eye);
            view = Check<"Farpoint DLAA image view">(device.createImageViewUnique({
                .image = image,
                .viewType = vk::ImageViewType::e2D,
                .format = format,
                .subresourceRange{
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .levelCount = 1,
                    .layerCount = 1,
                },
            }));
        };
        const auto storage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled;
        make(e.color, e.color_view, vk::Format::eR16G16B16A16Sfloat,
             storage | vk::ImageUsageFlagBits::eTransferDst |
                 vk::ImageUsageFlagBits::eTransferSrc,
             "colour");
        make(e.motion, e.motion_view, vk::Format::eR16G16Sfloat, storage, "motion");
        make(e.depth, e.depth_view, vk::Format::eR32Sfloat, storage, "depth");
        make(e.output, e.output_view, vk::Format::eR16G16B16A16Sfloat,
             storage | vk::ImageUsageFlagBits::eTransferSrc, "output");
    }
    width = new_width;
    height = new_height;
    LOG_INFO(Render_Vulkan, "Farpoint DLAA: images for eyes of {}x{} made", width, height);
}

void Pass::Barrier(vk::CommandBuffer cmdbuf, vk::Image image, vk::ImageLayout from,
                   vk::ImageLayout to, vk::PipelineStageFlags2 src_stage,
                   vk::AccessFlags2 src_access, vk::PipelineStageFlags2 dst_stage,
                   vk::AccessFlags2 dst_access) {
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
        .oldLayout = from,
        .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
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

bool Pass::StartDlss(vk::CommandBuffer cmdbuf, int eye) {
    if (dlss_failed) {
        return false;
    }
    const Bridge& bridge = GetBridge();
    if (!bridge.loaded) {
        LOG_WARNING(Render_Vulkan, "Farpoint DLAA: no BetterVR_DLSS.dll, so no DLAA");
        dlss_failed = true;
        return false;
    }
    if (!dlss_ready) {
        const std::wstring data_path =
            Common::FS::GetUserPath(Common::FS::PathType::LogDir).wstring();
        const auto get_instance_proc = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr;
        const auto get_device_proc = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
        if (bridge.init(static_cast<VkInstance>(instance.GetInstance()),
                        static_cast<VkPhysicalDevice>(instance.GetPhysicalDevice()),
                        static_cast<VkDevice>(device), reinterpret_cast<void*>(get_instance_proc),
                        reinterpret_cast<void*>(get_device_proc), data_path.c_str()) != 1) {
            LOG_ERROR(Render_Vulkan, "Farpoint DLAA: DLSS could not be started: {}",
                      bridge.Error());
            dlss_failed = true;
            return false;
        }
        dlss_ready = true;
        LOG_INFO(Render_Vulkan, "Farpoint DLAA: DLSS started");
    }
    EyeImages& e = eyes[eye];
    if (!e.feature) {
        if (bridge.create_feature(static_cast<VkDevice>(device),
                                  static_cast<VkCommandBuffer>(cmdbuf), eye, width, height, width,
                                  height, QualityDlaa, 0, FlagHdr | FlagDepthInverted) != 1) {
            LOG_ERROR(Render_Vulkan, "Farpoint DLAA: DLAA for the {} eye could not be made: {}",
                      eye == 0 ? "left" : "right", bridge.Error());
            dlss_failed = true;
            return false;
        }
        e.feature = true;
        e.reset = true;
        LOG_INFO(Render_Vulkan, "Farpoint DLAA: DLAA for the {} eye made ({}x{})",
                 eye == 0 ? "left" : "right", width, height);
    }
    return true;
}

void Pass::Off() {
    if (last_mode != 0) {
        LOG_INFO(Render_Vulkan, "Farpoint DLAA: mode 0 (off)");
        last_mode = 0;
    }
}

bool Pass::Apply(int eye, u32 eye_width, u32 eye_height, VideoCore::Image& scene,
                 VideoCore::Image& depth, vk::ImageView depth_view, const Camera& camera) {
    int mode = Mode();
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
    if (mode == 1 && (dlss_failed || !instance.HasFarpointDlssExtensions())) {
        return false;
    }
    if (scene.info.pixel_format != vk::Format::eR16G16B16A16Sfloat ||
        scene.info.size.width < eye_width * 2 || scene.info.size.height < eye_height ||
        depth.info.size.width < eye_width * 2 || depth.info.size.height < eye_height ||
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
    if (eye_width != width || eye_height != height) {
        CreateImages(eye_width, eye_height);
    }

    scheduler.EndRendering();
    runtime.Transit(&scene, vk::ImageLayout::eTransferSrcOptimal,
                    vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
    runtime.Transit(&depth, vk::ImageLayout::eDepthStencilReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eComputeShader,
                    vk::AccessFlagBits2::eShaderRead);
    runtime.FlushBarriers();

    const vk::CommandBuffer cmdbuf = scheduler.CommandBuffer();
    EyeImages& e = eyes[eye];
    const s32 origin = static_cast<s32>(eye_width) * eye;
    const vk::ImageSubresourceLayers color_layer{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .layerCount = 1,
    };
    constexpr auto Transfer = vk::PipelineStageFlagBits2::eTransfer;
    constexpr auto Compute = vk::PipelineStageFlagBits2::eComputeShader;
    constexpr auto All = vk::PipelineStageFlagBits2::eAllCommands;

    // The eye's colour, on its own.
    Barrier(cmdbuf, e.color, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
            All, vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite, Transfer,
            vk::AccessFlagBits2::eTransferWrite);
    cmdbuf.copyImage(scene.GetImage(), vk::ImageLayout::eTransferSrcOptimal, e.color,
                     vk::ImageLayout::eTransferDstOptimal,
                     vk::ImageCopy{
                         .srcSubresource = color_layer,
                         .srcOffset = {origin, 0, 0},
                         .dstSubresource = color_layer,
                         .extent = {eye_width, eye_height, 1},
                     });
    Barrier(cmdbuf, e.color, vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eGeneral,
            Transfer, vk::AccessFlagBits2::eTransferWrite, Compute,
            vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
    Barrier(cmdbuf, e.motion, vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral, All,
            vk::AccessFlagBits2::eMemoryRead, Compute, vk::AccessFlagBits2::eShaderWrite);
    Barrier(cmdbuf, e.depth, vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral, All,
            vk::AccessFlagBits2::eMemoryRead, Compute, vk::AccessFlagBits2::eShaderWrite);

    // Motion vectors and depth (and, in mode 2, the tint).
    const std::array image_infos{
        vk::DescriptorImageInfo{
            .imageView = depth_view,
            .imageLayout = vk::ImageLayout::eDepthStencilReadOnlyOptimal,
        },
        vk::DescriptorImageInfo{
            .imageView = e.motion_view.get(),
            .imageLayout = vk::ImageLayout::eGeneral,
        },
        vk::DescriptorImageInfo{
            .imageView = e.depth_view.get(),
            .imageLayout = vk::ImageLayout::eGeneral,
        },
        vk::DescriptorImageInfo{
            .imageView = e.color_view.get(),
            .imageLayout = vk::ImageLayout::eGeneral,
        },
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

    vk::Image result = e.color;
    bool have_result = mode == 2;
    if (mode == 1 && StartDlss(cmdbuf, eye)) {
        // NGX reads its inputs as shader resources and writes its output as a storage image.
        const auto written = vk::AccessFlagBits2::eShaderWrite;
        const auto read = vk::AccessFlagBits2::eShaderRead;
        Barrier(cmdbuf, e.motion, vk::ImageLayout::eGeneral,
                vk::ImageLayout::eShaderReadOnlyOptimal, Compute, written, All, read);
        Barrier(cmdbuf, e.depth, vk::ImageLayout::eGeneral,
                vk::ImageLayout::eShaderReadOnlyOptimal, Compute, written, All, read);
        Barrier(cmdbuf, e.color, vk::ImageLayout::eGeneral,
                vk::ImageLayout::eShaderReadOnlyOptimal, Compute, written | read, All, read);
        Barrier(cmdbuf, e.output, vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral, All,
                vk::AccessFlagBits2::eMemoryRead, All, written);
        const auto describe = [](vk::ImageView view, vk::Image image, vk::Format format,
                                 u32 w, u32 h) {
            return BridgeImage{
                .view = reinterpret_cast<u64>(static_cast<VkImageView>(view)),
                .image = reinterpret_cast<u64>(static_cast<VkImage>(image)),
                .format = static_cast<u32>(format),
                .aspect = static_cast<u32>(VK_IMAGE_ASPECT_COLOR_BIT),
                .width = w,
                .height = h,
            };
        };
        BridgeEval eval{};
        eval.struct_size = sizeof(eval);
        eval.reset = e.reset || camera.reset ? 1 : 0;
        eval.color = describe(e.color_view.get(), e.color, vk::Format::eR16G16B16A16Sfloat,
                              eye_width, eye_height);
        eval.depth = describe(e.depth_view.get(), e.depth, vk::Format::eR32Sfloat, eye_width,
                              eye_height);
        eval.motion = describe(e.motion_view.get(), e.motion, vk::Format::eR16G16Sfloat,
                               eye_width, eye_height);
        eval.output = describe(e.output_view.get(), e.output, vk::Format::eR16G16B16A16Sfloat,
                               eye_width, eye_height);
        eval.jitter_x = camera.jitter_x;
        eval.jitter_y = camera.jitter_y;
        eval.mv_scale_x = 1.0f;
        eval.mv_scale_y = 1.0f;
        eval.render_width = eye_width;
        eval.render_height = eye_height;
        const Bridge& bridge = GetBridge();
        if (bridge.evaluate(static_cast<VkCommandBuffer>(cmdbuf), eye, &eval) == 1) {
            e.reset = false;
            result = e.output;
            have_result = true;
            // NGX leaves its writes behind without saying so: everything is waited for.
            Barrier(cmdbuf, e.output, vk::ImageLayout::eGeneral,
                    vk::ImageLayout::eTransferSrcOptimal, All,
                    vk::AccessFlagBits2::eMemoryWrite, Transfer,
                    vk::AccessFlagBits2::eTransferRead);
        } else {
            LOG_ERROR(Render_Vulkan, "Farpoint DLAA: DLSS could not process a frame: {}",
                      bridge.Error());
            dlss_failed = true;
        }
    }

    if (have_result) {
        if (result == static_cast<vk::Image>(e.color)) {
            Barrier(cmdbuf, e.color, vk::ImageLayout::eGeneral,
                    vk::ImageLayout::eTransferSrcOptimal, Compute,
                    vk::AccessFlagBits2::eShaderWrite, Transfer,
                    vk::AccessFlagBits2::eTransferRead);
        }
        runtime.Transit(&scene, vk::ImageLayout::eTransferDstOptimal, Transfer,
                        vk::AccessFlagBits2::eTransferWrite);
        runtime.FlushBarriers();
        cmdbuf.copyImage(result, vk::ImageLayout::eTransferSrcOptimal, scene.GetImage(),
                         vk::ImageLayout::eTransferDstOptimal,
                         vk::ImageCopy{
                             .srcSubresource = color_layer,
                             .dstSubresource = color_layer,
                             .dstOffset = {origin, 0, 0},
                             .extent = {eye_width, eye_height, 1},
                         });
    }
    // Back to what the tone mapper's draw had asked for.
    runtime.Transit(&scene, vk::ImageLayout::eShaderReadOnlyOptimal, All,
                    vk::AccessFlagBits2::eShaderRead);
    runtime.FlushBarriers();
    return have_result;
}

} // namespace Vulkan::FarpointDlss
