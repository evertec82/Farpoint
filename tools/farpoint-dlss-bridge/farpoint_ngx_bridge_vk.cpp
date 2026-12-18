// Farpoint_DLSS.dll - every call into NVIDIA's NGX / DLSS SDK (Vulkan) lives here. See farpoint_ngx_bridge.h.
// Built separately from the emulator, against NVIDIA's DLSS SDK (https://github.com/NVIDIA/DLSS): see README.md here.
// The SDK is NOT part of this repository and nvngx_dlss.dll is only ever shipped in a release archive.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include "nvsdk_ngx_vk.h"
#include "nvsdk_ngx_helpers.h"
#include "nvsdk_ngx_helpers_vk.h"
#include "farpoint_ngx_bridge.h"

#define FARPOINT_EXPORT extern "C" __declspec(dllexport)

static char g_err[512] = "";
static NVSDK_NGX_Parameter* g_params = nullptr;
static bool g_inited = false;
static VkDevice g_device = VK_NULL_HANDLE;
static const int kSlots = 4;
static NVSDK_NGX_Handle* g_feature[kSlots] = {};

static int Fail(const char* what, NVSDK_NGX_Result r) {
    snprintf(g_err, sizeof g_err, "%s: NGX result 0x%08x", what, (unsigned)r);
    return NVSDK_NGX_FAILED(r) ? -(int)(r & 0xfffff) - 1 : 0;
}

FARPOINT_EXPORT int FarpointNgx_AbiVersion(void) { return FARPOINT_NGX_ABI_VERSION; }
FARPOINT_EXPORT const char* FarpointNgx_LastError(void) { return g_err; }

FARPOINT_EXPORT int FarpointNgx_RequiredExtensions(uint32_t* instanceCount, const char*** instanceExtensions, uint32_t* deviceCount, const char*** deviceExtensions) {
    unsigned int ni = 0, nd = 0; const char** ie = nullptr; const char** de = nullptr;
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_RequiredExtensions(&ni, &ie, &nd, &de);
    if (NVSDK_NGX_FAILED(r)) return Fail("RequiredExtensions", r);
    if (instanceCount) *instanceCount = ni;
    if (instanceExtensions) *instanceExtensions = ie;
    if (deviceCount) *deviceCount = nd;
    if (deviceExtensions) *deviceExtensions = de;
    return 1;
}

FARPOINT_EXPORT int FarpointNgx_Init(void* vkInstance, void* vkPhysicalDevice, void* vkDevice, void* getInstanceProcAddr, void* getDeviceProcAddr, const wchar_t* dataPath) {
    if (g_inited) return 1;
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_Init_with_ProjectID("2b7b7de3-de63-41fd-ad59-8f7a66081bd9", NVSDK_NGX_ENGINE_TYPE_CUSTOM, "FarpointPCVR", dataPath,
                                                              (VkInstance)vkInstance, (VkPhysicalDevice)vkPhysicalDevice, (VkDevice)vkDevice,
                                                              (PFN_vkGetInstanceProcAddr)getInstanceProcAddr, (PFN_vkGetDeviceProcAddr)getDeviceProcAddr, nullptr, NVSDK_NGX_Version_API);
    if (NVSDK_NGX_FAILED(r)) return Fail("Init", r);
    r = NVSDK_NGX_VULKAN_GetCapabilityParameters(&g_params);
    if (NVSDK_NGX_FAILED(r) || !g_params) { NVSDK_NGX_VULKAN_Shutdown1((VkDevice)vkDevice); return Fail("GetCapabilityParameters", r); }
    int avail = 0, needDriver = 0, initResult = 0;
    g_params->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &avail);
    g_params->Get(NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needDriver);
    g_params->Get(NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &initResult);
    if (!avail) {
        snprintf(g_err, sizeof g_err, "DLSS is not available on this system (needs updated driver: %d, feature init result 0x%08x)", needDriver, (unsigned)initResult);
        NVSDK_NGX_VULKAN_DestroyParameters(g_params); g_params = nullptr;
        NVSDK_NGX_VULKAN_Shutdown1((VkDevice)vkDevice);
        return 0;
    }
    g_device = (VkDevice)vkDevice; g_inited = true; g_err[0] = 0;
    return 1;
}

FARPOINT_EXPORT int FarpointNgx_GetOptimalSettings(uint32_t outW, uint32_t outH, int perfQuality, uint32_t* renderW, uint32_t* renderH, uint32_t* minW, uint32_t* minH, uint32_t* maxW, uint32_t* maxH) {
    if (!g_inited) { snprintf(g_err, sizeof g_err, "GetOptimalSettings: not initialised"); return 0; }
    unsigned int rw = 0, rh = 0, xw = 0, xh = 0, nw = 0, nh = 0; float sharp = 0;
    NVSDK_NGX_Result r = NGX_DLSS_GET_OPTIMAL_SETTINGS(g_params, outW, outH, (NVSDK_NGX_PerfQuality_Value)perfQuality, &rw, &rh, &xw, &xh, &nw, &nh, &sharp);
    if (NVSDK_NGX_FAILED(r)) return Fail("GetOptimalSettings", r);
    if (renderW) *renderW = rw; if (renderH) *renderH = rh;
    if (minW) *minW = nw; if (minH) *minH = nh; if (maxW) *maxW = xw; if (maxH) *maxH = xh;
    return rw != 0 && rh != 0;
}

FARPOINT_EXPORT int FarpointNgx_ReleaseFeature(int slot) {
    if (slot < 0 || slot >= kSlots || !g_feature[slot]) return 1;
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_ReleaseFeature(g_feature[slot]);
    g_feature[slot] = nullptr;
    return NVSDK_NGX_FAILED(r) ? Fail("ReleaseFeature", r) : 1;
}

FARPOINT_EXPORT int FarpointNgx_CreateFeature(void* vkDevice, void* vkCommandBuffer, int slot, uint32_t renderW, uint32_t renderH, uint32_t outW, uint32_t outH, int perfQuality, int preset, uint32_t flags) {
    if (!g_inited || slot < 0 || slot >= kSlots) { snprintf(g_err, sizeof g_err, "CreateFeature: not initialised or bad slot %d", slot); return 0; }
    FarpointNgx_ReleaseFeature(slot);
    // the model ("render preset") for every quality mode; 0 = NVIDIA's own choice
    static const char* const kPresetKeys[] = { NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality,
        NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,
        NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance };
    for (const char* k : kPresetKeys) g_params->Set(k, (unsigned int)(preset > 0 ? preset : (int)NVSDK_NGX_DLSS_Hint_Render_Preset_Default));

    NVSDK_NGX_DLSS_Create_Params cp = {};
    cp.Feature.InWidth = renderW; cp.Feature.InHeight = renderH;
    cp.Feature.InTargetWidth = outW; cp.Feature.InTargetHeight = outH;
    cp.Feature.InPerfQualityValue = (NVSDK_NGX_PerfQuality_Value)perfQuality;
    int f = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
    if (flags & FARPOINT_NGX_FLAG_MV_JITTERED) f |= NVSDK_NGX_DLSS_Feature_Flags_MVJittered;
    if (flags & FARPOINT_NGX_FLAG_DEPTH_INVERTED) f |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
    if (flags & FARPOINT_NGX_FLAG_HDR) f |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
    cp.InFeatureCreateFlags = f;
    NVSDK_NGX_Result r = NGX_VULKAN_CREATE_DLSS_EXT1((VkDevice)vkDevice, (VkCommandBuffer)vkCommandBuffer, 1, 1, &g_feature[slot], g_params, &cp);
    if (NVSDK_NGX_FAILED(r)) { g_feature[slot] = nullptr; return Fail("CreateFeature", r); }
    return 1;
}

static NVSDK_NGX_Resource_VK Wrap(const FarpointNgxImage& i, bool readWrite) {
    VkImageSubresourceRange range = { (VkImageAspectFlags)i.aspect, 0, 1, 0, 1 };
    return NVSDK_NGX_Create_ImageView_Resource_VK((VkImageView)i.view, (VkImage)i.image, range, (VkFormat)i.format, i.width, i.height, readWrite);
}

FARPOINT_EXPORT int FarpointNgx_Evaluate(void* vkCommandBuffer, int slot, const FarpointNgxEval* e) {
    if (!g_inited || slot < 0 || slot >= kSlots || !g_feature[slot] || !e || e->structSize < sizeof(FarpointNgxEval)) { snprintf(g_err, sizeof g_err, "Evaluate: no feature in slot %d or bad arguments", slot); return 0; }
    NVSDK_NGX_Resource_VK color = Wrap(e->color, false), depth = Wrap(e->depth, false), motion = Wrap(e->motion, false), output = Wrap(e->output, true), mask = {};
    NVSDK_NGX_VK_DLSS_Eval_Params p = {};
    p.Feature.pInColor = &color; p.Feature.pInOutput = &output; p.Feature.InSharpness = 0.0f;
    p.pInDepth = &depth; p.pInMotionVectors = &motion;
    p.InJitterOffsetX = e->jitterX; p.InJitterOffsetY = e->jitterY;
    p.InRenderSubrectDimensions.Width = e->renderWidth; p.InRenderSubrectDimensions.Height = e->renderHeight;
    p.InReset = e->reset ? 1 : 0;
    p.InMVScaleX = e->mvScaleX; p.InMVScaleY = e->mvScaleY;
    if (e->mask.view) { mask = Wrap(e->mask, false); p.pInBiasCurrentColorMask = &mask; }
    NVSDK_NGX_Result r = NGX_VULKAN_EVALUATE_DLSS_EXT((VkCommandBuffer)vkCommandBuffer, g_feature[slot], g_params, &p);
    if (NVSDK_NGX_FAILED(r)) return Fail("Evaluate", r);
    return 1;
}

FARPOINT_EXPORT void FarpointNgx_Shutdown(void* vkDevice) {
    if (!g_inited) return;
    for (int i = 0; i < kSlots; i++) FarpointNgx_ReleaseFeature(i);
    if (g_params) { NVSDK_NGX_VULKAN_DestroyParameters(g_params); g_params = nullptr; }
    NVSDK_NGX_VULKAN_Shutdown1((VkDevice)(vkDevice ? vkDevice : (void*)g_device));
    g_inited = false; g_device = VK_NULL_HANDLE;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }
