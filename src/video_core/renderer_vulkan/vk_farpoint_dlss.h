// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/image.h"

namespace Vulkan {

class Instance;
class Scheduler;
class Runtime;

// Farpoint, DLAA (stage 2 of DLSS). Before each eye's tone mapper, that eye's half of the HDR
// scene colour is replaced by NVIDIA DLAA's picture of it. DLAA is given the eye's colour, its
// depth, and camera motion vectors made from the depth and the eye's ClipToPrevClip (UE4's View
// buffer; see DlssProbe in vk_rasterizer.cpp). Every call into NVIDIA's SDK is in a separate
// module, BetterVR_DLSS.dll (the BetterVR mod's NGX bridge), loaded from the emulator's folder
// at run time: the emulator is built without anything from NVIDIA, and without that module (or
// nvngx_dlss.dll, or an RTX card) there is simply no DLAA.
//
// Modes (Ctrl+Shift+G steps through them; SHADPS4_FARPOINT_DLAA sets the first):
//   0 off, the game's own picture;
//   1 DLAA;
//   2 the motion vectors shown: the picture tinted by them, to check them by eye.
namespace FarpointDlss {

/// The mode now (see above). Set by the key.
int Mode();
void SetMode(int mode);

/// Vulkan extensions NVIDIA's DLSS wants, to be enabled when the instance and the device are
/// made. Empty when the bridge is not there.
std::vector<std::string> InstanceExtensions();
std::vector<std::string> DeviceExtensions();

class Pass {
public:
    Pass(const Instance& instance, Scheduler& scheduler, Runtime& runtime);
    ~Pass();

    struct Camera {
        std::array<float, 16> clip_to_prev; ///< ClipToPrevClip as the View buffer has it
        float jitter_x;                     ///< pixels, as DLSS defines them
        float jitter_y;
        bool reset; ///< no usable history (first frame, a cut)
    };

    /// Replaces eye `eye`'s half of `scene` (R16G16B16A16 float, both eyes side by side) before
    /// the tone mapper reads it. `depth` is the scene depth (both eyes). Outside rendering.
    /// Whether the eye's picture was replaced.
    bool Apply(int eye, u32 eye_width, u32 eye_height, VideoCore::Image& scene,
               VideoCore::Image& depth, vk::ImageView depth_view, const Camera& camera);

    /// Mode 0 this frame: said once, and the history is started anew when it comes back on.
    void Off();

private:
    struct EyeImages {
        VideoCore::UniqueImage color;
        VideoCore::UniqueImage motion;
        VideoCore::UniqueImage depth;
        VideoCore::UniqueImage output;
        vk::UniqueImageView color_view;
        vk::UniqueImageView motion_view;
        vk::UniqueImageView depth_view;
        vk::UniqueImageView output_view;
        bool feature{};
        bool reset{true};
    };

    void CreatePipeline();
    void CreateImages(u32 width, u32 height);
    bool StartDlss(vk::CommandBuffer cmdbuf, int eye);
    void Barrier(vk::CommandBuffer cmdbuf, vk::Image image, vk::ImageLayout from,
                 vk::ImageLayout to, vk::PipelineStageFlags2 src_stage,
                 vk::AccessFlags2 src_access, vk::PipelineStageFlags2 dst_stage,
                 vk::AccessFlags2 dst_access);

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    vk::Device device;

    vk::UniqueSampler sampler;
    vk::UniqueDescriptorSetLayout set_layout;
    vk::UniquePipelineLayout pipeline_layout;
    vk::UniquePipeline pipeline;

    u32 width{};
    u32 height{};
    std::array<EyeImages, 2> eyes;
    std::vector<EyeImages> retired;
    bool dlss_ready{};
    bool dlss_failed{};
    int last_mode{};
};

} // namespace FarpointDlss
} // namespace Vulkan
