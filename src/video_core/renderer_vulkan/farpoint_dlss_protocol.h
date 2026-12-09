// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Farpoint DLAA: what the emulator and its DLSS helper (farpoint_dlss_host.exe) say to each
// other over the helper's named pipe. The pictures themselves are in Vulkan images the
// emulator made and shares with the helper (Windows handles, duplicated into the helper's
// process); two timeline semaphores order the work: the emulator signals `to_helper` = job when
// an eye's inputs are written, the helper signals `from_helper` = job when its output is.
// Plain data only, the same in both programs.

#include <cstdint>

namespace FarpointDlssProtocol {

constexpr uint32_t Magic = 0x4c445046; // "FPDL"
/// 2: the depth and motion images are transfer sources too.
/// 3: upscaling: the output image has a size of its own, and the colour may be display-referred.
constexpr uint32_t Version = 3;

/// \\.\pipe\farpoint-dlss.<emulator process id>; the helper makes it, the emulator connects.
constexpr const wchar_t* PipePrefix = L"\\\\.\\pipe\\farpoint-dlss.";

enum class Type : uint32_t {
    Hello = 1, ///< emulator -> helper, once
    Ready = 2, ///< helper -> emulator, the answer to Hello
    Job = 3,   ///< emulator -> helper, one an eye a frame
};

/// The images of one eye, in this order. Colour, depth and motion are of the render size,
/// the output of the output size.
enum Image : uint32_t {
    Color = 0,  ///< R16G16B16A16 float, sampled | storage | transfer src | transfer dst
    Depth = 1,  ///< R32 float, sampled | storage | transfer src
    Motion = 2, ///< R16G16 float, sampled | storage | transfer src
    Output = 3, ///< R16G16B16A16 float, sampled | storage | transfer src
    ImagesPerEye = 4,
};

#pragma pack(push, 8)
struct Hello {
    uint32_t magic;
    uint32_t version;
    Type type;
    uint32_t width; ///< an eye, as rendered
    uint32_t height;
    uint32_t output_width; ///< an eye, as DLSS makes it (the same as rendered for DLAA)
    uint32_t output_height;
    uint32_t hdr; ///< 1: the colour is linear HDR; 0: tone mapped, as shown
    uint8_t adapter_luid[8];
    /// Windows handles, already in the helper's process: eye * ImagesPerEye + Image.
    uint64_t images[2 * ImagesPerEye];
    uint64_t image_sizes[2 * ImagesPerEye]; ///< bytes of each image's memory
    uint64_t to_helper;
    uint64_t from_helper;
    uint32_t quality; ///< NVIDIA's perf-quality value: 5 DLAA, 2 Quality, 1 Balanced,
                      ///< 0 Performance, 3 Ultra Performance
    uint32_t preset;  ///< 0 = NVIDIA's choice
};

struct Ready {
    uint32_t magic;
    uint32_t version;
    Type type;
    uint32_t ok;
    char text[256]; ///< what went wrong, or what is running
};

struct Job {
    uint32_t magic;
    Type type;
    uint64_t job; ///< the timeline value both semaphores reach for it
    uint32_t eye;
    uint32_t reset;
    float jitter_x; ///< pixels, as DLSS defines them
    float jitter_y;
};
#pragma pack(pop)

} // namespace FarpointDlssProtocol
