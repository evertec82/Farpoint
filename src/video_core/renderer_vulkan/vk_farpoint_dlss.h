// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <utility>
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
// work (see farpoint_dlss_protocol.h). The helper calls NVIDIA through the Farpoint NGX bridge,
// Farpoint_DLSS.dll (tools/farpoint-dlss-bridge); nothing from NVIDIA is built into the emulator.
//
// Upscaling (Quality() above 0): the game is made to draw each eye smaller (r.ScreenPercentage,
// set from vr_tracker.cpp), everything after the scene included, and DLSS makes each eye's
// picture at the full size from the game's tone-mapped picture (taken at its FXAA draw, before
// FXAA), with the depth and motion of the smaller scene (taken at the tone mapper, as for DLAA).
// The headset is then given these full-size pictures in place of the game's (see Presented).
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

/// With DLAA on (mode 1): 0 DLAA, 1 Quality, 2 Balanced, 3 Performance, 4 Ultra Performance
/// (the VR menu).
int Quality();
void SetQuality(int quality);
/// Render size / output size of an eye while upscaling is wanted (mode 1, a quality above 0,
/// and upscaling not given up); 0 otherwise.
float UpscaleRatio();
/// An eye's full size, the game's own (as its screen percentage made it at start); set by
/// vr_tracker.cpp once it has read that percentage. OutputSize: 0x0 until then.
void SetOutputSize(u32 width, u32 height);
std::pair<u32, u32> OutputSize();

/// Ctrl+Shift+S, a control for upscaling: the game's smaller picture is scaled up (bilinear)
/// through the same path to the headset instead of DLSS, and the camera offsets are off.
bool SpatialControl();
void ToggleSpatialControl();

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
        u32 origin;        ///< where the eye starts in the two-eye images (ViewRectMin.x)
    };

    /// Replaces eye `eye`'s half of `scene` (R16G16B16A16 float, both eyes side by side) before
    /// the tone mapper reads it. `depth` is the scene depth (both eyes). Outside rendering.
    /// Whether the eye's picture was replaced. While upscaling, only the eye's depth and motion
    /// are made here (the scene is left as it is); FinishUpscale does the rest.
    bool Apply(int eye, u32 eye_width, u32 eye_height, VideoCore::Image& scene,
               VideoCore::Image& depth, vk::ImageView depth_view, const Camera& camera);

    /// While upscaling, at the FXAA draw after eye `eye`'s tone mapper: DLSS on the eye's part of
    /// `picture` (the tone-mapped picture of both eyes, side by side), into a full-size picture
    /// kept for the frame whose final picture is at `frame_address` (FXAA's target). Outside
    /// rendering. Whether it was done.
    /// `picture_view`: the view the FXAA draw reads the picture through.
    bool FinishUpscale(int eye, VideoCore::Image& picture, vk::ImageView picture_view,
                       VAddr frame_address);
    /// Presenter lookups since the last call: how many found a pair of the newest frame, of
    /// one frame before, of two or more before, and how many found none.
    std::array<u32, 4> TakeLookupCounts();

    /// The full-size pictures made for the frame whose final picture is at `frame_address`,
    /// when both eyes of that frame have one: for the headset in place of the game's picture.
    struct Presented {
        std::array<vk::ImageView, 2> views; ///< sampled, ShaderReadOnlyOptimal
        u32 width;
        u32 height;
    };
    std::optional<Presented> FindPresented(VAddr frame_address) const;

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
        // Upscaling: made ready at the tone mapper, finished at the FXAA draw.
        bool prepared{};
        s32 origin{};
        float jitter_x{};
        float jitter_y{};
        bool camera_reset{};
        std::array<float, 16> clip_to_prev{}; ///< for an upscaling capture
        float taa_index{};
        float taa_count{};
    };
    /// What the images and the helper are made for.
    struct Setup {
        u32 width{};
        u32 height{};
        u32 output_width{};
        u32 output_height{};
        u32 quality{5};
        bool operator==(const Setup&) const = default;
    };
    /// A full-size picture of each eye for one frame (upscaling).
    struct PresentSlot {
        std::array<std::unique_ptr<VideoCore::UniqueImage>, 2> images;
        std::array<vk::ImageView, 2> views;         ///< for the headset (alpha as 1)
        std::array<vk::ImageView, 2> storage_views; ///< for writing
        std::array<bool, 2> initialized{};
        std::array<u64, 2> frame{}; ///< which frame each eye's picture is of
        VAddr address{};
    };
    struct Helper;
    struct Capture;
    struct UpCapture;

    void CreatePipeline();
    void CreateSharpenPipeline();
    void CreatePicturePipeline();
    bool StartCapture(u32 eye_width, u32 eye_height);
    void CaptureInputs(vk::CommandBuffer cmdbuf, const EyeImages& e, const Camera& camera);
    void CaptureOutput(vk::CommandBuffer cmdbuf, const SharedImage& output, vk::ImageLayout layout);
    bool MakeHostBuffer(vk::DeviceSize size, vk::Buffer& buffer, vk::DeviceMemory& memory,
                        u8*& mapped);
    bool StartUpCapture();
    void UpCaptureInputs(vk::CommandBuffer cmdbuf, int eye, const EyeImages& e,
                         vk::ImageLayout color_layout);
    void UpCapturePresent(vk::CommandBuffer cmdbuf, int eye, vk::Image target, u32 slot_index,
                          VAddr frame_address);
    bool CreateImages(const Setup& wanted);
    void DestroyImages();
    bool CreatePresentSlots(u32 width, u32 height);
    void DestroyPresentSlots();
    /// The images and the helper made anew for `wanted` (the GPU is waited for first).
    bool Reconfigure(const Setup& wanted);
    /// The eye's inputs to the helper and the job sent; false if the helper cannot be reached.
    bool SendJob(vk::CommandBuffer cmdbuf, int eye, float jitter_x, float jitter_y, bool reset);
    void Sharpen(vk::CommandBuffer cmdbuf, vk::ImageView source, vk::ImageView target, u32 width,
                 u32 height, float sharpness);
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
    vk::UniqueDescriptorSetLayout picture_set_layout;
    vk::UniquePipelineLayout picture_layout;
    vk::UniquePipeline picture_pipeline;
    mutable std::array<u32, 4> lookup_counts{};

    Setup setup{}; ///< what the images now are for (width 0: none)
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
    std::unique_ptr<UpCapture> up_capture;
    u32 capture_requests_seen{};
    u32 captures_made{};
    std::array<PresentSlot, 2> present_slots;
    u32 present_width{};
    u32 present_height{};
    u64 present_frame{};
    u32 next_slot{};
};

} // namespace FarpointDlss
} // namespace Vulkan
