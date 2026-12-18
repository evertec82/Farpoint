// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// farpoint_dlss_host.exe: NVIDIA DLAA for the emulator's Farpoint VR, in a process of its own.
//
// NVIDIA's driver cannot make a Vulkan device with the extension DLSS needs
// (VK_NVX_binary_import) in a process that has already reserved the address space the emulator
// reserves for the console's memory. This program has a device of its own on the same graphics
// card, imports the eye images the emulator shares with it, and runs DLSS on them through
// the Farpoint NGX bridge (Farpoint_DLSS.dll, next to this program; source in
// tools/farpoint-dlss-bridge), so that nothing from NVIDIA is built into either program. See farpoint_dlss_protocol.h for what the two say to each other.
//
// Usage: farpoint_dlss_host.exe <emulator process id> <log file>

#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include "video_core/renderer_vulkan/farpoint_dlss_protocol.h"

namespace P = FarpointDlssProtocol;

// --- Windows, declared here so that nothing else of it is needed -----------------------------

using Handle = void*;
extern "C" {
__declspec(dllimport) void* __stdcall LoadLibraryW(const wchar_t* name);
__declspec(dllimport) void* __stdcall GetProcAddress(void* module, const char* name);
__declspec(dllimport) Handle __stdcall CreateNamedPipeW(const wchar_t* name, unsigned long open,
                                                        unsigned long mode, unsigned long max,
                                                        unsigned long out_size,
                                                        unsigned long in_size,
                                                        unsigned long timeout, void* security);
__declspec(dllimport) int __stdcall ConnectNamedPipe(Handle pipe, void* overlapped);
__declspec(dllimport) int __stdcall ReadFile(Handle file, void* buffer, unsigned long size,
                                             unsigned long* read, void* overlapped);
__declspec(dllimport) int __stdcall WriteFile(Handle file, const void* buffer, unsigned long size,
                                              unsigned long* written, void* overlapped);
__declspec(dllimport) int __stdcall CloseHandle(Handle handle);
__declspec(dllimport) unsigned long __stdcall GetLastError();
}
constexpr unsigned long PipeAccessDuplex = 0x00000003;
constexpr unsigned long PipeTypeByte = 0x00000000;
constexpr unsigned long PipeWait = 0x00000000;
constexpr unsigned long ErrorPipeConnected = 535;
const Handle InvalidHandle = reinterpret_cast<Handle>(static_cast<intptr_t>(-1));

// --- Vulkan's Windows handle structures (vulkan_win32.h), declared here as well ---------------

struct ImportMemoryWin32HandleInfo {
    VkStructureType sType;
    const void* pNext;
    VkExternalMemoryHandleTypeFlagBits handleType;
    Handle handle;
    const wchar_t* name;
};
struct ImportSemaphoreWin32HandleInfo {
    VkStructureType sType;
    const void* pNext;
    VkSemaphore semaphore;
    VkSemaphoreImportFlags flags;
    VkExternalSemaphoreHandleTypeFlagBits handleType;
    Handle handle;
    const wchar_t* name;
};
using PFN_ImportSemaphoreWin32Handle = VkResult(VKAPI_PTR*)(VkDevice,
                                                            const ImportSemaphoreWin32HandleInfo*);

// --- the Farpoint NGX bridge (tools/farpoint-dlss-bridge/farpoint_ngx_bridge.h, ABI 1) ---------

#pragma pack(push, 8)
struct BridgeImage {
    uint64_t view;
    uint64_t image;
    uint32_t format;
    uint32_t aspect;
    uint32_t width;
    uint32_t height;
};
struct BridgeEval {
    uint32_t structSize;
    uint32_t reset;
    BridgeImage color;
    BridgeImage depth;
    BridgeImage motion;
    BridgeImage output;
    BridgeImage mask;
    float jitterX;
    float jitterY;
    float mvScaleX;
    float mvScaleY;
    uint32_t renderWidth;
    uint32_t renderHeight;
    float sharpness;
    uint32_t reserved;
};
#pragma pack(pop)
constexpr uint32_t BridgeFlagDepthInverted = 2;
constexpr uint32_t BridgeFlagHdr = 4;

struct Bridge {
    int (*abi)() = nullptr;
    int (*required_extensions)(uint32_t*, const char***, uint32_t*, const char***) = nullptr;
    int (*init)(void*, void*, void*, void*, void*, const wchar_t*) = nullptr;
    int (*create_feature)(void*, void*, int, uint32_t, uint32_t, uint32_t, uint32_t, int, int,
                          uint32_t) = nullptr;
    int (*evaluate)(void*, int, const BridgeEval*) = nullptr;
    void (*shutdown)(void*) = nullptr;
    const char* (*last_error)() = nullptr;
};

// --- the program -------------------------------------------------------------------------------

static FILE* g_log = nullptr;

static void Log(const char* format, ...) {
    if (g_log == nullptr) {
        return;
    }
    va_list args;
    va_start(args, format);
    std::vfprintf(g_log, format, args);
    va_end(args);
    std::fputc('\n', g_log);
    std::fflush(g_log);
}

namespace {

struct Vk {
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr{};
    PFN_vkCreateInstance CreateInstance{};
    PFN_vkEnumeratePhysicalDevices EnumeratePhysicalDevices{};
    PFN_vkGetPhysicalDeviceProperties2 GetPhysicalDeviceProperties2{};
    PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties{};
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties{};
    PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties{};
    PFN_vkCreateDevice CreateDevice{};
    PFN_vkGetDeviceProcAddr GetDeviceProcAddr{};
    PFN_vkGetDeviceQueue GetDeviceQueue{};
    PFN_vkCreateImage CreateImage{};
    PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements{};
    PFN_vkAllocateMemory AllocateMemory{};
    PFN_vkBindImageMemory BindImageMemory{};
    PFN_vkCreateImageView CreateImageView{};
    PFN_vkCreateSemaphore CreateSemaphore{};
    PFN_ImportSemaphoreWin32Handle ImportSemaphoreWin32Handle{};
    PFN_vkCreateCommandPool CreateCommandPool{};
    PFN_vkAllocateCommandBuffers AllocateCommandBuffers{};
    PFN_vkBeginCommandBuffer BeginCommandBuffer{};
    PFN_vkEndCommandBuffer EndCommandBuffer{};
    PFN_vkResetCommandBuffer ResetCommandBuffer{};
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier{};
    PFN_vkQueueSubmit QueueSubmit{};
    PFN_vkCreateFence CreateFence{};
    PFN_vkWaitForFences WaitForFences{};
    PFN_vkResetFences ResetFences{};
    PFN_vkDeviceWaitIdle DeviceWaitIdle{};
};

constexpr int Ring = 4;

struct Host {
    Vk vk;
    Bridge bridge;
    VkInstance instance{};
    VkPhysicalDevice physical{};
    VkDevice device{};
    uint32_t family{};
    VkQueue queue{};
    uint32_t width{}; ///< an eye, as rendered
    uint32_t height{};
    uint32_t output_width{}; ///< an eye, as DLSS makes it
    uint32_t output_height{};
    std::array<VkImage, 2 * P::ImagesPerEye> images{};
    std::array<VkImageView, 2 * P::ImagesPerEye> views{};
    VkSemaphore to_helper{};
    VkSemaphore from_helper{};
    VkCommandPool pool{};
    std::array<VkCommandBuffer, Ring> buffers{};
    std::array<VkFence, Ring> fences{};
    uint32_t next{};
};

constexpr VkFormat Formats[P::ImagesPerEye] = {
    VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R16G16_SFLOAT,
    VK_FORMAT_R16G16B16A16_SFLOAT};

constexpr VkImageUsageFlags Usages[P::ImagesPerEye] = {
    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT};

std::string BridgeError(const Host& host) {
    const char* text = host.bridge.last_error != nullptr ? host.bridge.last_error() : nullptr;
    return text != nullptr ? text : "";
}

bool LoadVulkan(Vk& vk) {
    void* module = LoadLibraryW(L"vulkan-1.dll");
    if (module == nullptr) {
        Log("vulkan-1.dll could not be loaded");
        return false;
    }
    vk.GetInstanceProcAddr =
        reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(module, "vkGetInstanceProcAddr"));
    if (vk.GetInstanceProcAddr == nullptr) {
        return false;
    }
    vk.CreateInstance = reinterpret_cast<PFN_vkCreateInstance>(
        vk.GetInstanceProcAddr(nullptr, "vkCreateInstance"));
    return vk.CreateInstance != nullptr;
}

bool LoadBridge(Bridge& bridge) {
    void* module = LoadLibraryW(L"Farpoint_DLSS.dll");
    if (module == nullptr) {
        Log("Farpoint_DLSS.dll could not be loaded (it belongs next to this program)");
        return false;
    }
    const auto get = [&](const char* name) { return GetProcAddress(module, name); };
    bridge.abi = reinterpret_cast<int (*)()>(get("FarpointNgx_AbiVersion"));
    bridge.required_extensions =
        reinterpret_cast<int (*)(uint32_t*, const char***, uint32_t*, const char***)>(
            get("FarpointNgx_RequiredExtensions"));
    bridge.init = reinterpret_cast<int (*)(void*, void*, void*, void*, void*, const wchar_t*)>(
        get("FarpointNgx_Init"));
    bridge.create_feature = reinterpret_cast<int (*)(void*, void*, int, uint32_t, uint32_t,
                                                     uint32_t, uint32_t, int, int, uint32_t)>(
        get("FarpointNgx_CreateFeature"));
    bridge.evaluate =
        reinterpret_cast<int (*)(void*, int, const BridgeEval*)>(get("FarpointNgx_Evaluate"));
    bridge.shutdown = reinterpret_cast<void (*)(void*)>(get("FarpointNgx_Shutdown"));
    bridge.last_error = reinterpret_cast<const char* (*)()>(get("FarpointNgx_LastError"));
    if (bridge.abi == nullptr || bridge.required_extensions == nullptr ||
        bridge.init == nullptr || bridge.create_feature == nullptr ||
        bridge.evaluate == nullptr || bridge.shutdown == nullptr ||
        bridge.last_error == nullptr || bridge.abi() != 1) {
        Log("Farpoint_DLSS.dll is not the expected version");
        return false;
    }
    return true;
}

template <typename T>
T Instance(Host& host, const char* name) {
    return reinterpret_cast<T>(host.vk.GetInstanceProcAddr(host.instance, name));
}

template <typename T>
T Device(Host& host, const char* name) {
    return reinterpret_cast<T>(host.vk.GetDeviceProcAddr(host.device, name));
}

bool MakeDevice(Host& host, const P::Hello& hello) {
    uint32_t instance_count = 0;
    uint32_t device_count = 0;
    const char** instance_names = nullptr;
    const char** device_names = nullptr;
    if (host.bridge.required_extensions(&instance_count, &instance_names, &device_count,
                                        &device_names) != 1) {
        Log("the extensions DLSS needs are unknown: %s", BridgeError(host).c_str());
        return false;
    }
    const VkApplicationInfo app{
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "farpoint_dlss_host",
        .apiVersion = VK_API_VERSION_1_3,
    };
    std::vector<const char*> instance_extensions(instance_names, instance_names + instance_count);
    const VkInstanceCreateInfo instance_info{
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
        .enabledExtensionCount = static_cast<uint32_t>(instance_extensions.size()),
        .ppEnabledExtensionNames = instance_extensions.data(),
    };
    if (host.vk.CreateInstance(&instance_info, nullptr, &host.instance) != VK_SUCCESS) {
        Log("no Vulkan instance");
        return false;
    }
    host.vk.EnumeratePhysicalDevices =
        Instance<PFN_vkEnumeratePhysicalDevices>(host, "vkEnumeratePhysicalDevices");
    host.vk.GetPhysicalDeviceProperties2 =
        Instance<PFN_vkGetPhysicalDeviceProperties2>(host, "vkGetPhysicalDeviceProperties2");
    host.vk.GetPhysicalDeviceQueueFamilyProperties =
        Instance<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
            host, "vkGetPhysicalDeviceQueueFamilyProperties");
    host.vk.GetPhysicalDeviceMemoryProperties = Instance<PFN_vkGetPhysicalDeviceMemoryProperties>(
        host, "vkGetPhysicalDeviceMemoryProperties");
    host.vk.EnumerateDeviceExtensionProperties =
        Instance<PFN_vkEnumerateDeviceExtensionProperties>(host,
                                                           "vkEnumerateDeviceExtensionProperties");
    host.vk.CreateDevice = Instance<PFN_vkCreateDevice>(host, "vkCreateDevice");
    host.vk.GetDeviceProcAddr = Instance<PFN_vkGetDeviceProcAddr>(host, "vkGetDeviceProcAddr");

    // The emulator's graphics card, by its LUID.
    uint32_t count = 0;
    host.vk.EnumeratePhysicalDevices(host.instance, &count, nullptr);
    std::vector<VkPhysicalDevice> physicals(count);
    host.vk.EnumeratePhysicalDevices(host.instance, &count, physicals.data());
    for (VkPhysicalDevice physical : physicals) {
        VkPhysicalDeviceIDProperties id{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 properties{.sType =
                                                   VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                               .pNext = &id};
        host.vk.GetPhysicalDeviceProperties2(physical, &properties);
        if (id.deviceLUIDValid && std::memcmp(id.deviceLUID, hello.adapter_luid, 8) == 0) {
            host.physical = physical;
            Log("graphics card: %s", properties.properties.deviceName);
            break;
        }
    }
    if (host.physical == nullptr) {
        Log("the emulator's graphics card was not found");
        return false;
    }

    host.vk.GetPhysicalDeviceQueueFamilyProperties(host.physical, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    host.vk.GetPhysicalDeviceQueueFamilyProperties(host.physical, &count, families.data());
    host.family = count;
    for (uint32_t i = 0; i < count; ++i) {
        if ((families[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
            (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
            host.family = i;
            break;
        }
    }
    if (host.family == count) {
        Log("no graphics queue");
        return false;
    }

    host.vk.EnumerateDeviceExtensionProperties(host.physical, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> offered(count);
    host.vk.EnumerateDeviceExtensionProperties(host.physical, nullptr, &count, offered.data());
    const auto has = [&](const char* name) {
        for (const auto& extension : offered) {
            if (std::strcmp(extension.extensionName, name) == 0) {
                return true;
            }
        }
        return false;
    };
    std::vector<const char*> extensions;
    const auto add = [&](const char* name) {
        for (const char* present : extensions) {
            if (std::strcmp(present, name) == 0) {
                return true;
            }
        }
        if (!has(name)) {
            Log("the graphics card does not offer %s", name);
            return false;
        }
        extensions.push_back(name);
        return true;
    };
    bool complete = add("VK_KHR_external_memory_win32") && add("VK_KHR_external_semaphore_win32");
    for (uint32_t i = 0; i < device_count; ++i) {
        // (Buffer addresses are core in Vulkan 1.2, and on here: the extension may not be
        // asked for besides.)
        if (std::strcmp(device_names[i], "VK_EXT_buffer_device_address") == 0) {
            continue;
        }
        complete = add(device_names[i]) && complete;
    }
    if (!complete) {
        return false;
    }
    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo queue_info{
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = host.family,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    VkPhysicalDeviceVulkan12Features features12{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .timelineSemaphore = VK_TRUE,
        .bufferDeviceAddress = VK_TRUE,
    };
    const VkDeviceCreateInfo device_info{
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &features12,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = static_cast<uint32_t>(extensions.size()),
        .ppEnabledExtensionNames = extensions.data(),
    };
    const VkResult made = host.vk.CreateDevice(host.physical, &device_info, nullptr, &host.device);
    if (made != VK_SUCCESS) {
        Log("no Vulkan device with DLSS's extensions: %d", static_cast<int>(made));
        return false;
    }
    Log("device made with %u extensions", static_cast<unsigned>(extensions.size()));

    Vk& vk = host.vk;
    vk.GetDeviceQueue = Device<PFN_vkGetDeviceQueue>(host, "vkGetDeviceQueue");
    vk.CreateImage = Device<PFN_vkCreateImage>(host, "vkCreateImage");
    vk.GetImageMemoryRequirements =
        Device<PFN_vkGetImageMemoryRequirements>(host, "vkGetImageMemoryRequirements");
    vk.AllocateMemory = Device<PFN_vkAllocateMemory>(host, "vkAllocateMemory");
    vk.BindImageMemory = Device<PFN_vkBindImageMemory>(host, "vkBindImageMemory");
    vk.CreateImageView = Device<PFN_vkCreateImageView>(host, "vkCreateImageView");
    vk.CreateSemaphore = Device<PFN_vkCreateSemaphore>(host, "vkCreateSemaphore");
    vk.ImportSemaphoreWin32Handle =
        Device<PFN_ImportSemaphoreWin32Handle>(host, "vkImportSemaphoreWin32HandleKHR");
    vk.CreateCommandPool = Device<PFN_vkCreateCommandPool>(host, "vkCreateCommandPool");
    vk.AllocateCommandBuffers = Device<PFN_vkAllocateCommandBuffers>(host, "vkAllocateCommandBuffers");
    vk.BeginCommandBuffer = Device<PFN_vkBeginCommandBuffer>(host, "vkBeginCommandBuffer");
    vk.EndCommandBuffer = Device<PFN_vkEndCommandBuffer>(host, "vkEndCommandBuffer");
    vk.ResetCommandBuffer = Device<PFN_vkResetCommandBuffer>(host, "vkResetCommandBuffer");
    vk.CmdPipelineBarrier = Device<PFN_vkCmdPipelineBarrier>(host, "vkCmdPipelineBarrier");
    vk.QueueSubmit = Device<PFN_vkQueueSubmit>(host, "vkQueueSubmit");
    vk.CreateFence = Device<PFN_vkCreateFence>(host, "vkCreateFence");
    vk.WaitForFences = Device<PFN_vkWaitForFences>(host, "vkWaitForFences");
    vk.ResetFences = Device<PFN_vkResetFences>(host, "vkResetFences");
    vk.DeviceWaitIdle = Device<PFN_vkDeviceWaitIdle>(host, "vkDeviceWaitIdle");
    if (vk.ImportSemaphoreWin32Handle == nullptr || vk.CmdPipelineBarrier == nullptr) {
        Log("device functions missing");
        return false;
    }
    vk.GetDeviceQueue(host.device, host.family, 0, &host.queue);
    return true;
}

bool ImportShared(Host& host, const P::Hello& hello) {
    Vk& vk = host.vk;
    VkPhysicalDeviceMemoryProperties memory{};
    vk.GetPhysicalDeviceMemoryProperties(host.physical, &memory);
    for (uint32_t i = 0; i < 2 * P::ImagesPerEye; ++i) {
        const uint32_t kind = i % P::ImagesPerEye;
        const VkExternalMemoryImageCreateInfo external{
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
        };
        const VkImageCreateInfo image_info{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = &external,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = Formats[kind],
            .extent = kind == P::Output
                          ? VkExtent3D{host.output_width, host.output_height, 1}
                          : VkExtent3D{host.width, host.height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = Usages[kind],
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        if (vk.CreateImage(host.device, &image_info, nullptr, &host.images[i]) != VK_SUCCESS) {
            Log("image %u could not be made", i);
            return false;
        }
        VkMemoryRequirements needs{};
        vk.GetImageMemoryRequirements(host.device, host.images[i], &needs);
        uint32_t type = memory.memoryTypeCount;
        for (uint32_t t = 0; t < memory.memoryTypeCount; ++t) {
            if ((needs.memoryTypeBits & (1u << t)) != 0 &&
                (memory.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) {
                type = t;
                break;
            }
        }
        const VkMemoryDedicatedAllocateInfo dedicated{
            .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
            .image = host.images[i],
        };
        const ImportMemoryWin32HandleInfo import{
            .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
            .pNext = &dedicated,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
            .handle = reinterpret_cast<Handle>(hello.images[i]),
            .name = nullptr,
        };
        const VkMemoryAllocateInfo allocate{
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = &import,
            .allocationSize = hello.image_sizes[i],
            .memoryTypeIndex = type,
        };
        VkDeviceMemory imported{};
        if (type == memory.memoryTypeCount ||
            vk.AllocateMemory(host.device, &allocate, nullptr, &imported) != VK_SUCCESS ||
            vk.BindImageMemory(host.device, host.images[i], imported, 0) != VK_SUCCESS) {
            Log("image %u could not be taken over from the emulator", i);
            return false;
        }
        const VkImageViewCreateInfo view_info{
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = host.images[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = Formats[kind],
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        if (vk.CreateImageView(host.device, &view_info, nullptr, &host.views[i]) != VK_SUCCESS) {
            return false;
        }
    }
    const auto timeline = [&](uint64_t handle, VkSemaphore& semaphore) {
        const VkSemaphoreTypeCreateInfo type{
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
            .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
            .initialValue = 0,
        };
        const VkSemaphoreCreateInfo info{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                                         .pNext = &type};
        if (vk.CreateSemaphore(host.device, &info, nullptr, &semaphore) != VK_SUCCESS) {
            return false;
        }
        const ImportSemaphoreWin32HandleInfo import{
            .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR,
            .pNext = nullptr,
            .semaphore = semaphore,
            .flags = 0,
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT,
            .handle = reinterpret_cast<Handle>(handle),
            .name = nullptr,
        };
        return vk.ImportSemaphoreWin32Handle(host.device, &import) == VK_SUCCESS;
    };
    if (!timeline(hello.to_helper, host.to_helper) ||
        !timeline(hello.from_helper, host.from_helper)) {
        Log("the emulator's semaphores could not be taken over");
        return false;
    }
    const VkCommandPoolCreateInfo pool_info{
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = host.family,
    };
    if (vk.CreateCommandPool(host.device, &pool_info, nullptr, &host.pool) != VK_SUCCESS) {
        return false;
    }
    const VkCommandBufferAllocateInfo buffers_info{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = host.pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = Ring,
    };
    if (vk.AllocateCommandBuffers(host.device, &buffers_info, host.buffers.data()) != VK_SUCCESS) {
        return false;
    }
    for (VkFence& fence : host.fences) {
        const VkFenceCreateInfo fence_info{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
                                           .flags = VK_FENCE_CREATE_SIGNALED_BIT};
        if (vk.CreateFence(host.device, &fence_info, nullptr, &fence) != VK_SUCCESS) {
            return false;
        }
    }
    return true;
}

VkCommandBuffer Begin(Host& host) {
    const uint32_t slot = host.next;
    host.next = (host.next + 1) % Ring;
    host.vk.WaitForFences(host.device, 1, &host.fences[slot], VK_TRUE, UINT64_MAX);
    host.vk.ResetFences(host.device, 1, &host.fences[slot]);
    VkCommandBuffer cmd = host.buffers[slot];
    host.vk.ResetCommandBuffer(cmd, 0);
    const VkCommandBufferBeginInfo begin{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                         .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    host.vk.BeginCommandBuffer(cmd, &begin);
    return cmd;
}

bool Submit(Host& host, VkCommandBuffer cmd, uint64_t wait_value, uint64_t signal_value) {
    host.vk.EndCommandBuffer(cmd);
    const uint32_t slot = (host.next + Ring - 1) % Ring;
    const VkTimelineSemaphoreSubmitInfo values{
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = wait_value != 0 ? 1u : 0u,
        .pWaitSemaphoreValues = &wait_value,
        .signalSemaphoreValueCount = signal_value != 0 ? 1u : 0u,
        .pSignalSemaphoreValues = &signal_value,
    };
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkSubmitInfo submit{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &values,
        .waitSemaphoreCount = wait_value != 0 ? 1u : 0u,
        .pWaitSemaphores = &host.to_helper,
        .pWaitDstStageMask = &stage,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = signal_value != 0 ? 1u : 0u,
        .pSignalSemaphores = &host.from_helper,
    };
    return host.vk.QueueSubmit(host.queue, 1, &submit, host.fences[slot]) == VK_SUCCESS;
}

/// The eye's images between the emulator (released to "external") and this device.
void Transfer(Host& host, VkCommandBuffer cmd, uint32_t eye, bool acquire) {
    std::array<VkImageMemoryBarrier, P::ImagesPerEye> barriers{};
    for (uint32_t kind = 0; kind < P::ImagesPerEye; ++kind) {
        const bool output = kind == P::Output;
        const VkImageLayout used =
            output ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barriers[kind] = VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = acquire ? 0u
                                     : (output ? VK_ACCESS_SHADER_WRITE_BIT
                                               : VK_ACCESS_SHADER_READ_BIT),
            .dstAccessMask = acquire ? (output ? VK_ACCESS_SHADER_WRITE_BIT
                                               : VK_ACCESS_SHADER_READ_BIT)
                                     : 0u,
            .oldLayout = acquire ? VK_IMAGE_LAYOUT_GENERAL : used,
            .newLayout = acquire ? used : VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = acquire ? VK_QUEUE_FAMILY_EXTERNAL : host.family,
            .dstQueueFamilyIndex = acquire ? host.family : VK_QUEUE_FAMILY_EXTERNAL,
            .image = host.images[eye * P::ImagesPerEye + kind],
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
    }
    host.vk.CmdPipelineBarrier(
        cmd, acquire ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        acquire ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
        0, nullptr, 0, nullptr, static_cast<uint32_t>(barriers.size()), barriers.data());
}

BridgeImage Describe(const Host& host, uint32_t eye, uint32_t kind) {
    const uint32_t i = eye * P::ImagesPerEye + kind;
    return BridgeImage{
        .view = reinterpret_cast<uint64_t>(host.views[i]),
        .image = reinterpret_cast<uint64_t>(host.images[i]),
        .format = static_cast<uint32_t>(Formats[kind]),
        .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
        .width = kind == P::Output ? host.output_width : host.width,
        .height = kind == P::Output ? host.output_height : host.height,
    };
}

bool ReadAll(Handle pipe, void* data, unsigned long size) {
    auto* bytes = static_cast<uint8_t*>(data);
    while (size > 0) {
        unsigned long read = 0;
        if (!ReadFile(pipe, bytes, size, &read, nullptr) || read == 0) {
            return false;
        }
        bytes += read;
        size -= read;
    }
    return true;
}

bool WriteAll(Handle pipe, const void* data, unsigned long size) {
    unsigned long written = 0;
    return WriteFile(pipe, data, size, &written, nullptr) && written == size;
}

void Answer(Handle pipe, bool ok, const std::string& text) {
    P::Ready ready{};
    ready.magic = P::Magic;
    ready.version = P::Version;
    ready.type = P::Type::Ready;
    ready.ok = ok ? 1 : 0;
    std::snprintf(ready.text, sizeof(ready.text), "%s", text.c_str());
    WriteAll(pipe, &ready, sizeof(ready));
    Log("%s: %s", ok ? "ready" : "not ready", text.c_str());
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        return 1;
    }
    g_log = _wfopen(argv[2], L"w");
    const std::wstring pipe_name = std::wstring{P::PipePrefix} + argv[1];
    Handle pipe = CreateNamedPipeW(pipe_name.c_str(), PipeAccessDuplex, PipeTypeByte | PipeWait,
                                   1, 4096, 4096, 0, nullptr);
    if (pipe == InvalidHandle) {
        Log("the pipe could not be made: %lu", GetLastError());
        return 2;
    }
    if (!ConnectNamedPipe(pipe, nullptr) && GetLastError() != ErrorPipeConnected) {
        Log("the emulator did not connect: %lu", GetLastError());
        return 2;
    }
    P::Hello hello{};
    if (!ReadAll(pipe, &hello, sizeof(hello)) || hello.magic != P::Magic ||
        hello.version != P::Version || hello.type != P::Type::Hello) {
        Log("no greeting from the emulator");
        return 2;
    }
    Host host;
    host.width = hello.width;
    host.height = hello.height;
    host.output_width = hello.output_width;
    host.output_height = hello.output_height;
    Log("eyes of %ux%u to %ux%u, %s colour, quality %u, preset %u", hello.width,
        hello.height, hello.output_width, hello.output_height,
        hello.hdr ? "HDR" : "tone mapped", hello.quality, hello.preset);
    if (!LoadVulkan(host.vk) || !LoadBridge(host.bridge) || !MakeDevice(host, hello) ||
        !ImportShared(host, hello)) {
        Answer(pipe, false, "setup failed (see farpoint_dlss_host.log)");
        return 3;
    }
    if (host.bridge.init(host.instance, host.physical, host.device,
                         reinterpret_cast<void*>(host.vk.GetInstanceProcAddr),
                         reinterpret_cast<void*>(host.vk.GetDeviceProcAddr), L".") != 1) {
        Answer(pipe, false, "DLSS could not be started: " + BridgeError(host));
        return 3;
    }
    {
        VkCommandBuffer cmd = Begin(host);
        for (int eye = 0; eye < 2; ++eye) {
            if (host.bridge.create_feature(host.device, cmd, eye, host.width, host.height,
                                           host.output_width, host.output_height,
                                           static_cast<int>(hello.quality),
                                           static_cast<int>(hello.preset),
                                           (hello.hdr ? BridgeFlagHdr : 0u) |
                                               BridgeFlagDepthInverted) != 1) {
                Answer(pipe, false, "DLSS could not be made: " + BridgeError(host));
                return 3;
            }
        }
        if (!Submit(host, cmd, 0, 0)) {
            Answer(pipe, false, "the first submission failed");
            return 3;
        }
        host.vk.DeviceWaitIdle(host.device);
    }
    Answer(pipe, true,
           host.output_width == host.width
               ? "DLAA running for both eyes"
               : "DLSS upscaling running for both eyes");

    uint64_t jobs = 0;
    bool failed = false;
    for (;;) {
        P::Job job{};
        if (!ReadAll(pipe, &job, sizeof(job))) {
            Log("the emulator is gone after %llu jobs", static_cast<unsigned long long>(jobs));
            break;
        }
        if (job.magic != P::Magic || job.type != P::Type::Job || job.eye > 1) {
            Log("a message that is not a job");
            break;
        }
        VkCommandBuffer cmd = Begin(host);
        Transfer(host, cmd, job.eye, true);
        if (!failed) {
            BridgeEval eval{};
            eval.structSize = sizeof(eval);
            eval.reset = job.reset;
            eval.color = Describe(host, job.eye, P::Color);
            eval.depth = Describe(host, job.eye, P::Depth);
            eval.motion = Describe(host, job.eye, P::Motion);
            eval.output = Describe(host, job.eye, P::Output);
            eval.jitterX = job.jitter_x;
            eval.jitterY = job.jitter_y;
            eval.mvScaleX = 1.0f;
            eval.mvScaleY = 1.0f;
            eval.renderWidth = host.width;
            eval.renderHeight = host.height;
            if (host.bridge.evaluate(cmd, static_cast<int>(job.eye), &eval) != 1) {
                Log("DLSS could not process job %llu: %s",
                    static_cast<unsigned long long>(job.job), BridgeError(host).c_str());
                failed = true;
            }
        }
        Transfer(host, cmd, job.eye, false);
        // (The emulator's queue waits for this value: it is signalled even when DLSS failed.)
        if (!Submit(host, cmd, job.job, job.job)) {
            Log("submission of job %llu failed", static_cast<unsigned long long>(job.job));
            break;
        }
        ++jobs;
        if (failed) {
            // The emulator sees this program end and stops sending work.
            host.vk.DeviceWaitIdle(host.device);
            break;
        }
        if (jobs % 7200 == 0) {
            Log("%llu jobs done", static_cast<unsigned long long>(jobs));
        }
    }
    host.vk.DeviceWaitIdle(host.device);
    CloseHandle(pipe);
    return failed ? 4 : 0;
}
