#pragma once
// Interface between farpoint_dlss_host.exe and Farpoint_DLSS.dll, the small module that holds every call into NVIDIA's NGX / DLSS SDK.
// The emulator and its helper are built without NVIDIA's SDK; the helper loads this dll at run time, and without it there is no DLSS.
// Plain C, plain data: nothing from NVIDIA's headers appears here.
#include <stdint.h>

#define FARPOINT_NGX_ABI_VERSION 1

// bits for FarpointNgx_CreateFeature flags
#define FARPOINT_NGX_FLAG_MV_JITTERED 1u    // the motion vectors include the projection jitter
#define FARPOINT_NGX_FLAG_DEPTH_INVERTED 2u // near = 1, far = 0
#define FARPOINT_NGX_FLAG_HDR 4u            // colour is linear HDR (Farpoint's DLAA path; the upscaling path is display-referred)

// perfQuality values (same numbers as NVIDIA's NVSDK_NGX_PerfQuality_Value)
#define FARPOINT_NGX_QUALITY_PERFORMANCE 0
#define FARPOINT_NGX_QUALITY_BALANCED 1
#define FARPOINT_NGX_QUALITY_QUALITY 2
#define FARPOINT_NGX_QUALITY_ULTRA_PERFORMANCE 3
#define FARPOINT_NGX_QUALITY_DLAA 5

#pragma pack(push, 8)
typedef struct FarpointNgxImage {
    uint64_t view;   // VkImageView
    uint64_t image;  // VkImage
    uint32_t format; // VkFormat
    uint32_t aspect; // VkImageAspectFlags of the view
    uint32_t width;
    uint32_t height;
} FarpointNgxImage;

typedef struct FarpointNgxEval {
    uint32_t structSize; // sizeof(FarpointNgxEval), so a newer helper can talk to an older bridge
    uint32_t reset;      // 1 = drop the history (camera cut, resize)
    FarpointNgxImage color;   // render size, sampled
    FarpointNgxImage depth;   // render size, sampled
    FarpointNgxImage motion;  // render size, sampled, RG = previous position - current position
    FarpointNgxImage output;  // output size, storage
    FarpointNgxImage mask;    // optional (view == 0: none): render size, R = trust the current frame this much
    float jitterX;       // in render pixels, as NVIDIA defines it
    float jitterY;
    float mvScaleX;      // multiplies the motion vectors into render pixels
    float mvScaleY;
    uint32_t renderWidth;
    uint32_t renderHeight;
    float sharpness;     // unused by current DLSS versions
    uint32_t reserved;
} FarpointNgxEval;
#pragma pack(pop)

#ifdef __cplusplus
extern "C" {
#endif
// All functions return 1 on success and 0 or a negative NVIDIA result code on failure; FarpointNgx_LastError() has the text.
typedef int (*FarpointNgx_AbiVersion_t)(void);
// Extension names NGX wants enabled. Valid before any Vulkan object exists. The arrays belong to the bridge.
typedef int (*FarpointNgx_RequiredExtensions_t)(uint32_t* instanceCount, const char*** instanceExtensions, uint32_t* deviceCount, const char*** deviceExtensions);
typedef int (*FarpointNgx_Init_t)(void* vkInstance, void* vkPhysicalDevice, void* vkDevice, void* getInstanceProcAddr, void* getDeviceProcAddr, const wchar_t* dataPath);
typedef int (*FarpointNgx_GetOptimalSettings_t)(uint32_t outW, uint32_t outH, int perfQuality, uint32_t* renderW, uint32_t* renderH, uint32_t* minW, uint32_t* minH, uint32_t* maxW, uint32_t* maxH);
typedef int (*FarpointNgx_CreateFeature_t)(void* vkDevice, void* vkCommandBuffer, int slot, uint32_t renderW, uint32_t renderH, uint32_t outW, uint32_t outH, int perfQuality, int preset, uint32_t flags);
typedef int (*FarpointNgx_Evaluate_t)(void* vkCommandBuffer, int slot, const FarpointNgxEval* eval);
typedef int (*FarpointNgx_ReleaseFeature_t)(int slot);
typedef void (*FarpointNgx_Shutdown_t)(void* vkDevice);
typedef const char* (*FarpointNgx_LastError_t)(void);
#ifdef __cplusplus
}
#endif
