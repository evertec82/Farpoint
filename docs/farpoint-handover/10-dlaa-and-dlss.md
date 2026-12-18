# 10: NVIDIA DLAA and DLSS upscaling for Farpoint

**Status:**
- DLAA was verified in play and by measurement on 9 Dec 2026 (build 74).
- DLSS Quality, Balanced, Performance and Ultra Performance were verified on build 78 (9 Dec 2026), with the mode chosen at start.
- Live FXAA ↔ DLAA switching works. A live switch into an upscaling mode does not; see "Restart requirement".

**Result:** RTX 5090, canyon, 72.0 game fps in every mode, sharpening off:

| Mode | Eye render size | GPU load |
|---|---|---|
| Native DLAA (2688×3024 an eye) | 2688×3024 | 70% |
| DLSS Quality | 1792×2016 | 62% |
| DLSS Performance | 1344×1512 | 56% |

The tester found Performance as sharp and steady as Quality at the canyon.

**Commits:**
- 253e903–06a4e96: patches 67–69, groundwork probes.
- 6a0184c, 1fbb0d7, ba88cb2: patches 70–71.
- e755a07: 72, the helper.
- 1ae2fd1: 73, jitter.
- 5e4ed1a: 74, capture, CAS and menu.
- 7437c30, 3012362, 1655345: 75–76, upscaling.
- a1f0a3f, d8b59ea: 77, colour.
- 899861d: 78, mode at start.
- 13d838f: the launcher.

## Files
| File | Role |
|---|---|
| `src/video_core/renderer_vulkan/vk_farpoint_dlss.cpp/.h` | `Vulkan::FarpointDlss::Pass`: images, helper start-up, per-eye jobs, upscale present slots, CAS, captures |
| `src/video_core/renderer_vulkan/farpoint_dlss_protocol.h` | pipe protocol v3 (Hello / Ready / Job) |
| `tools/farpoint-dlss-host/farpoint_dlss_host.cpp` | the helper (CMake target `farpoint_dlss_host`); no windows.h, no NVIDIA headers |
| `src/video_core/host_shaders/farpoint_motion.comp` | motion vectors and an R32F depth copy from depth + ClipToPrevClip |
| `src/video_core/host_shaders/farpoint_picture.comp` | reads the eye's tone-mapped picture through FXAA's own view (upscaling) |
| `src/video_core/host_shaders/farpoint_cas.comp` | contrast-adaptive sharpening |
| `src/video_core/renderer_vulkan/vk_rasterizer.cpp` | `DlssProbe` (finds the View buffer), `ApplyFarpointDlss` at the tone mapper, `FinishUpscale` at FXAA |
| `src/video_core/renderer_vulkan/vk_presenter.cpp` | substitutes the DLSS pictures in `PrepareHmdFrame` |
| `src/core/libraries/vr_tracker/vr_tracker.cpp` | `Cvars::Upscale` (render size, jitter samples, mip bias) and the jitter byte |
| `src/core/vr/openxr_host.cpp`, `menu_panel.h` | VR SETTINGS rows, `vr_settings.json`, restart notice |
| `src/video_core/texture_cache/sampler.cpp` | `Common::g_upscale_lod_bias` on anisotropic samplers |

**Runtime files (not in the repository; release zip only):**
- `Farpoint_DLSS.dll`: the NGX bridge, ABI 1. Source in `tools/farpoint-dlss-bridge/` (built separately against NVIDIA's SDK; see its README).
- `nvngx_dlss.dll`: 310.9.16 was used.
- Both go next to `shadps4.exe` and `farpoint_dlss_host.exe` in `pc-vr`.
- Nothing from NVIDIA is compiled into either program.

## What the game gives us
- **No temporal AA:** Farpoint uses FXAA. Each eye ends LUT → tone map → FXAA, drawn into one packed two-eye target (5376×3024 at eye width 2688; allocation 5376×3072).
- **Shader hashes:**
  - tone mapper PS `9dc4c239158febc1` (PS8, bloom and vignette) or `7b148ac6ac511901` (PS14, gamma only);
  - FXAA PS `e1028ad4c71cdd15`.
- **Scene colour:** RGBA16F HDR (the PC profile's `r.SceneColorFormat=4`).
- **Depth:**
  - D32S8, two-eye, reversed-Z with an infinite far plane.
  - The tone mapper's draw has **no** depth target set. The largest depth-writing target of the frame is remembered by descriptor in `Rasterizer::Draw` and looked up again at the tone mapper (patch 71).
- **UE4's View uniform buffer:** an ordinary guest buffer of **0xE00 bytes**, one per eye, at a new address every frame. It is bound as tone mapper PS8 slot 0, and to the shadow projection.
  - It is found by its contents in `BindBuffers`: the eye size at 0x770 is half of BufferSize.x (0x780), and the height equals BufferSize.y.
  - Fields used:
    - ViewRectMin 0x760 (which eye, and the crop origin);
    - ViewSizeAndInvSize 0x770;
    - BufferSizeAndInvSize 0x780;
    - PrevViewProj 0x3F0 / PrevTranslatedWorldToClip 0x4F0 (history checks);
    - **ClipToPrevClip 0x6E0** (motion vectors);
    - **TemporalAAParams 0x890** (index, count, jitter x, jitter y in render pixels).
  - ClipToPrevClip is built from unjittered projections (FUN_01F89700), in row-vector convention. History was continuous on every frame, except at cuts and loads (patch 69: 12,692 frames per eye).
- **Motion vectors:** the game writes none. `farpoint_motion.comp` makes them from depth and ClipToPrevClip, as previous − current in pixels.
  - Measured against vectors rebuilt from depth: median error 0.0016 px.
  - A scale sweep found the minimum at 1.00.

## Why a helper process
- **The problem:**
  - NGX needs `VK_NVX_binary_import`.
  - With that extension, NVIDIA's driver (RTX 5090) fails `vkCreateDevice` with ErrorInitializationFailed **inside the emulator's process**. The driver reserves large VA ranges for it, and the emulator's guest address-space reservation already holds them. This matches NVIDIA forum reports.
  - Moving the guest reservation didn't help.
- **The fix:** DLSS runs in `farpoint_dlss_host.exe`, which has its own Vulkan 1.3 device on the same adapter (matched by LUID).
- **Start-up:**
  1. The emulator makes each eye's colour, depth, motion and output images with exportable `OPAQUE_WIN32` memory, plus two exportable **timeline semaphores**, `to_helper` and `from_helper`.
  2. It starts the helper next to itself and opens the pipe `\\.\pipe\farpoint-dlss.<pid>`.
  3. It duplicates the handles into the helper and sends **Hello**: version 3, render size, output size, hdr flag, LUID, 8 image handles and sizes, 2 semaphores.
  4. The helper imports everything, creates the DLSS features through `Farpoint_DLSS.dll`, and answers **Ready**.
- **Per eye, per frame:**
  1. The emulator writes the inputs.
  2. It releases them to `VK_QUEUE_FAMILY_EXTERNAL` and submits with a signal of `to_helper = job`.
  3. It sends **Job** (job number, eye, reset, jitter x/y).
  4. The helper waits for `to_helper`, acquires, evaluates, releases, and signals `from_helper = job`.
  5. On the emulator side, every later submit waits for `from_helper = job` (`Pass::OnSubmit`, through the rasterizer's submit callback). The output is then acquired and copied, or sharpened, into place.
- **Watchdog:** if the helper exits, or a job is more than 2 s late, the emulator host-signals `from_helper`, ends the helper and turns DLSS off. A helper failure while upscaling gives the game its full render size back (`g_upscale_failed`).
- **Feature flags:** HDR (DLAA) and depth inverted, MVLowRes, preset 0. Quality 5 is DLAA. Upscaling uses the NGX quality of the chosen mode.
- **Cost:** none measurable. Build 72 ran 72.0 fps with DLAA on and off at the same spot, with 25,380 jobs and no failures.

## Camera jitter
- **Where it lives:** UE4's TAA jitter block at 0x00FE6C30 still exists, but runs only for AA method 2. Farpoint uses 1 (FXAA).
- **The gate:** a single compare, `cmp [rbx+r14+0x11F0], 2` at 0x00FE6DA6 (`42 83 BC 33 F0 11 00 00 02`).
- **The patch:**
  - The 15 bytes there are checked once.
  - While DLSS runs with the helper ready (`FarpointDlss::JitterWanted()`), the immediate byte **0x00FE6DAE is set from 02 to 01** (eboot file offset 0x01009B9E). Otherwise it is put back to 02.
  - The other conditions (view+0x9B8 permission, view state at +0x1228) are already met.
- **The offsets:** they reach TemporalAAParams and are passed to DLSS with **y negated ("flip 2")**.
  - This was measured with the capture: corrected input slopes +1.021 x / −1.028 y; DLAA output slopes about 0, so the jitter is removed.
  - It is also the tester's "rock solid" choice. Flip 0 had a little edge shake.
- **Sample count:** `r.TemporalAASamples` = 8 / (render/output)², which gives 18, 24, 32 or 72 for Quality, Balanced, Performance and Ultra Performance.

## DLAA path (anti-aliasing "DLAA", DLSS mode "DLAA")
At each eye's tone-map draw (`Rasterizer::ApplyFarpointDlss`):
1. The eye's half of the RGBA16F scene colour (captured in `BindTextures`) and the scene depth are copied into the shared images.
2. Motion vectors are made.
3. The job runs.
4. DLAA's output (optionally CAS-sharpened) is copied back into the scene colour.
5. The tone mapper then runs as shipped.

**Measured (patch 74 capture):** residual after motion compensation is −48% when still and −73% when strafing. At disocclusions, |output − input| is 1.08× the rest; no trailing.

## DLSS upscaling path (route B: on the tone-mapped picture)
- **Render size:**
  - The PCVR pak sets `r.ScreenPercentage` 280 of the emulated 1920×1080 HMD, which gives eye width W_full = 2688.
  - In a DLSS mode, `Cvars::Upscale` holds `r.ScreenPercentage = (W − 0.75) · 100 / 960`. UE4's `FIntRect::Scale` floors the start and ceils the end, so this makes both eyes exactly W wide, with the right eye starting at W − 1 (buffer 2W − 1).
  - With the naive percentage, the right eye was a column wider and never matched (build 75).
  - Percentages:
    | Mode | r.ScreenPercentage | Eye size |
    |---|---|---|
    | Quality | 186.589 | 1792×2016 |
    | Balanced | 162.318 | |
    | Performance | 139.922 | 1344×1512 |
    | Ultra Performance | 93.255 | |
  - The View matcher accepts a right eye within 1.5 px, and crops each eye at its own ViewRectMin.x.
- **Everything after the scene shrinks with it:** tone mapper, FXAA, the guest eye texture. The game has no upscale pass of its own.
- **Texture sharpness:** anisotropic samplers get LOD bias log2(render/output), for example −1.0 at Performance (`Common::g_upscale_lod_bias`; it is part of the sampler cache key).
- **At the tone mapper:** only the depth and motion are made, at render size, as for DLAA.
- **At the FXAA draw (`FinishUpscale`):**
  1. The eye's tone-mapped picture is read **through the view FXAA reads it through** (`farpoint_picture.comp`, texelFetch). That view's mapping is BGRA-swizzled (r=6 g=5 b=4 a=7), and a raw blit gave cyan colours (build 76).
  2. The job runs with hdr = 0 and output size = the full eye.
  3. The output, optionally sharpened, goes into one of **two RGBA16F present slots keyed by FXAA's target address**.
- **Headset:**
  - `Presenter::PrepareHmdFrame` asks `rasterizer->FarpointUpscaled(address)` and substitutes the pair.
  - When no pair exists (start-up, helper restart), it scales the game's smaller picture up to the full size, so the OpenXR swapchain keeps one size (5376×3024).
  - A 10 s log line counts headset frames from DLSS against scaled-up frames, and pair ages.

## Restart requirement (why the mode is chosen at start)
- **The symptom:** after a live switch from DLAA into an upscaling mode, DLSS's output followed **the previous frame's** input in both eyes (displacement 0.9–1.07 of a frame's motion), which shook while turning.
- **How it differed from a cold start:**
  - With the same mode active from launch, the output follows the current frame (0.02–0.03).
  - The bilinear control through the same path (Ctrl+Shift+S) stays current after a switch.
  - So the path and the semaphores are not at fault.
- **Cause:** not found. The likeliest difference is that the game's view state is resized mid-play.
- **The decision:**
  - The render size is fixed at start (`running_quality`).
  - The DLSS row, and the AA row while upscaling, save for the next start, and the panel shows **"CHANGE SAVED: RESTART FARPOINT TO APPLY IT"** in amber.
  - FXAA ↔ DLAA without upscaling still switches at once.
  - The launcher has an Anti-aliasing drop box (FXAA, DLAA, the four DLSS modes) that writes `user/vr_settings.json`.
- **A lead for whoever picks this up:** make a live switch look like a start by resetting more of the game's view state. Unexplored.

## Settings and keys
- **`user/vr_settings.json`:** `{"turn_percent", "anti_aliasing": "fxaa"|"dlaa", "dlss_mode": "dlaa"|"quality"|"balanced"|"performance"|"ultra_performance", "sharpen_percent"}`.
- **`SHADPS4_FARPOINT_DLAA=<0|1|2>`:** overrides the saved AA at start (2 = motion-vector tint view). The launcher clears it.
- **`SHADPS4_FARPOINT_DLAA_JITTER_FLIP`:** default 2.
- **Probe switches:** `SHADPS4_DLSS_PROBE=0` turns the View-buffer probe off (DLSS needs it, so leave it on); `SHADPS4_DLSS_TRACE=1` turns on the binding trace.
- **Debug keys (all optional in a release):**
  | Key | Action |
  |---|---|
  | Ctrl+Shift+G | cycle off / DLAA / motion view |
  | Ctrl+Shift+H | jitter flip |
  | Ctrl+Shift+S | bilinear control while upscaling |
  | Ctrl+Shift+Y | capture: DLAA 120 frames left-eye crop; upscaling 96 frames both eyes, to `user/captures/dlaa-*` or `dlss-*` |
  | Ctrl+Shift+W | dump View buffer |

## Build notes
- **Compiler fixes:** the build's vulkan-hpp makes `= {}` ambiguous for handles, so use `= nullptr` (commits 3012362, d8b59ea).
- **Device-creation fallback:** commit 1fbb0d7's fallback (retry device creation without the DLSS extensions) is harmless now. Since patch 72 the emulator doesn't ask for them.
- **What to ship:** `farpoint_dlss_host.exe` must ship with `shadps4.exe`, and rebuilds whenever the protocol version changes (now 3).
