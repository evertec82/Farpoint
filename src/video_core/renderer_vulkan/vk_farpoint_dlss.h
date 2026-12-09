// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/image.h"

namespace Vulkan {

class Instance;
class Scheduler;
class Runtime;
struct SubmitInfo;

// Farpoint, DLAA. Before each eye's tone mapper, that eye's half of the HDR scene colour is
// replaced by NVIDIA DLAA's picture of it. DLAA is given the eye's colour, its depth, and camera
// motion vectors made from the depth and the eye's ClipToPrevClip (UE4's View buffer; see
// DlssProbe in vk_rasterizer.cpp).
//
// DLSS runs in a helper process, farpoint_dlss_host.exe, next to the emulator: NVIDIA's driver
// cannot make a device with the extension DLSS needs in a process that has reserved the
// console's address space, as this one has. The four images of each eye are made here with
// memory that can be shared, handed to the helper once, and two timeline semaphores order the
// work (see farpoint_dlss_protocol.h). The helper calls NVIDIA through BetterVR's bridge,
// BetterVR_DLSS.dll; nothing from NVIDIA is built into the emulator.
//
// Modes (Ctrl+Shift+G steps through them; SHADPS4_FARPOINT_DLAA sets the first):
//   0 off, the game's own picture;
//   1 DLAA;
//   2 the motion vectors shown: the picture tinted by them, to check them by eye (no helper).
namespace FarpointDlss {

/// The mode now (see above). Set by the key.
int Mode();
void SetMode(int mode);

/// Whether the game should offset its camera by a sub-pixel amount each frame (UE4's temporal
/// AA jitter; see vr_tracker.cpp): while DLAA runs, and only then.
bool JitterWanted();
/// Which way the offsets are told to DLAA: bit 0 turns x round, bit 1 y (Ctrl+Shift+H). The
/// default, y turned round (2), was found the steadiest in the headset.
int JitterFlip();
void SetJitterFlip(int flip);

/// Contrast adaptive sharpening of the DLAA picture, 0 (none) to 1 (the VR menu).
float Sharpening();
void SetSharpening(float amount);

/// Ctrl+Shift+Y: 120 frames of the left eye's DLAA inputs and output (a 512x512 patch at the
/// centre) and its camera, written to user\captures\dlaa-<n>, to measure the motion vectors.
void RequestCapture();

/// Vulkan extensions to enable for DLSS in the emulator's own instance and device: none, as
/// DLSS has a device of its own in the helper.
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
        const float* view; ///< the eye's View buffer (0xE00 bytes), for a capture
    };

    /// Replaces eye `eye`'s half of `scene` (R16G16B16A16 float, both eyes side by side) before
    /// the tone mapper reads it. `depth` is the scene depth (both eyes). Outside rendering.
    /// Whether the eye's picture was replaced.
    bool Apply(int eye, u32 eye_width, u32 eye_height, VideoCore::Image& scene,
               VideoCore::Image& depth, vk::ImageView depth_view, const Camera& camera);

    /// Mode 0 this frame: said once, and the history is started anew when it comes back on.
    void Off();

    /// Every submission of the emulator's queue: it waits for the helper's latest work.
    void OnSubmit(SubmitInfo& info);

private:
    struct SharedImage {
        vk::Image image;
        vk::DeviceMemory memory;
        vk::ImageView view;
        vk::DeviceSize size{};
        u64 handle{};          ///< Windows handle of the memory, in this process
        bool external{};       ///< released to the helper, not yet taken back
        bool initialized{};    ///< has had a layout
    };
    enum Kind : u32 { Color = 0, Depth = 1, Motion = 2, Output = 3, Kinds = 4 };
    struct EyeImages {
        std::array<SharedImage, Kinds> images;
        bool reset{true};
    };
    struct Helper;
    struct Capture;

    void CreatePipeline();
    void CreateSharpenPipeline();
    bool StartCapture(u32 eye_width, u32 eye_height);
    void CaptureInputs(vk::CommandBuffer cmdbuf, const EyeImages& e, const Camera& camera);
    void CaptureOutput(vk::CommandBuffer cmdbuf, const SharedImage& output, vk::ImageLayout layout);
    bool CreateImages(u32 width, u32 height);
    bool MakeShared(SharedImage& image, vk::Format format, vk::ImageUsageFlags usage, u32 width,
                    u32 height, const char* name);
    bool MakeSemaphores();
    bool StartHelper();
    void Take(vk::CommandBuffer cmdbuf, SharedImage& image, vk::ImageLayout layout,
              vk::PipelineStageFlags2 stage, vk::AccessFlags2 access);
    void Give(vk::CommandBuffer cmdbuf, SharedImage& image, vk::ImageLayout layout,
              vk::PipelineStageFlags2 stage, vk::AccessFlags2 access);
    void Barrier(vk::CommandBuffer cmdbuf, vk::Image image, vk::ImageLayout from,
                 vk::ImageLayout to, vk::PipelineStageFlags2 src_stage,
                 vk::AccessFlags2 src_access, vk::PipelineStageFlags2 dst_stage,
                 vk::AccessFlags2 dst_access, u32 src_family = VK_QUEUE_FAMILY_IGNORED,
                 u32 dst_family = VK_QUEUE_FAMILY_IGNORED);

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    vk::Device device;
    u32 family{};

    vk::UniqueSampler sampler;
    vk::UniqueDescriptorSetLayout set_layout;
    vk::UniquePipelineLayout pipeline_layout;
    vk::UniquePipeline pipeline;
    vk::UniqueDescriptorSetLayout sharpen_set_layout;
    vk::UniquePipelineLayout sharpen_layout;
    vk::UniquePipeline sharpen_pipeline;

    u32 width{};
    u32 height{};
    bool images_failed{};
    std::array<EyeImages, 2> eyes;
    int last_mode{};

    vk::Semaphore to_helper;
    vk::Semaphore from_helper;
    u64 to_helper_handle{};
    u64 from_helper_handle{};
    u64 jobs{};
    std::atomic<u64> wait_for{0}; ///< the latest job; every submission waits for it
    std::unique_ptr<Helper> helper;
    std::unique_ptr<Capture> capture;
    u32 capture_requests_seen{};
    u32 captures_made{};
};

} // namespace FarpointDlss
} // namespace Vulkan
