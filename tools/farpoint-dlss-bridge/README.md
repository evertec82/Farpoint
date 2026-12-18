# Farpoint_DLSS.dll (the NVIDIA bridge)

The emulator and `farpoint_dlss_host.exe` are built without anything from NVIDIA. Every call into NVIDIA's
NGX / DLSS SDK lives in this small separate module, which the helper loads at run time (Windows only). When
`Farpoint_DLSS.dll` or `nvngx_dlss.dll` is missing next to `farpoint_dlss_host.exe`, or the GPU isn't an
NVIDIA RTX one, the helper reports it in its log and Farpoint simply runs without DLAA/DLSS.

* `farpoint_ngx_bridge.h` - the plain C interface both sides share. No NVIDIA types appear in it.
* `farpoint_ngx_bridge_vk.cpp` - the implementation, using NGX's Vulkan API.

The helper declares the same structures itself (`tools/farpoint-dlss-host/farpoint_dlss_host.cpp`), so it
doesn't include this header; keep the two in step.

## What is and isn't in this repository

* NVIDIA's DLSS SDK (headers, `nvsdk_ngx_s.lib`) is **not** part of this repository and must not be added.
  Get it from https://github.com/NVIDIA/DLSS (this was written against SDK 310.x).
* `Farpoint_DLSS.dll` and `nvngx_dlss.dll` are **never** committed. They are only shipped inside a release
  archive, with NVIDIA's license text, as NVIDIA's SDK license requires.
* The bridge isn't built by CMake or by any workflow, so the normal build needs no NVIDIA files.

## Building the bridge

With MSVC, from an "x64 Native Tools" prompt, `DLSS` being the SDK folder and `<Vulkan headers>` for example
the emulator's `externals/vulkan-headers/include`:

    cl /LD /O2 /MT /EHsc /std:c++17 /DVK_USE_PLATFORM_WIN32_KHR ^
       /I DLSS\include /I <Vulkan headers> farpoint_ngx_bridge_vk.cpp ^
       /Fe:Farpoint_DLSS.dll /link DLSS\lib\Windows_x86_64\x64\nvsdk_ngx_s.lib Advapi32.lib User32.lib

NVIDIA's static library needs `Advapi32.lib` and `User32.lib` as well (registry and window functions). This is
how the released dll was built: Visual Studio 2026 (MSVC 19.51), SDK 310.x, no warnings.

The result goes next to `shadps4.exe` and `farpoint_dlss_host.exe` (in `pc-vr`), together with `nvngx_dlss.dll`.

## Changing the interface

Raise `FARPOINT_NGX_ABI_VERSION` whenever a function or structure in `farpoint_ngx_bridge.h` changes, and the
number the helper expects in `LoadBridge`. The helper refuses a bridge with a different number, so an old dll
can't be mixed with a new helper by accident.
