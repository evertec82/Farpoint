# 03: Open-world pacing. Two accidental waits, both removed

**Status: fixed in the user's test build (patches 16 and 19 on top of the diagnostic probe); verified in play on 4 Dec 2026. A clean patch without the probe has not been cut yet.**

Build: v0.9.6 (`farpoint-upstream-preview` @ edf8399) with fixes 01 and 02. Hardware: RTX 5090, Ryzen 9 9950X3D, Virtual Desktop at 72 Hz.

## Symptom

In the open world, world movement and the gun moved unevenly, even though Virtual Desktop reported 72 fps. The title delivered about 58 frames a second, alternating between about 14 ms and about 21 ms per frame.

## Result

Same spot, looking at the open world (about 2,300–2,600 draws per frame):

| Build | Eye width | Title delivers | Headset shows | Frame-to-headset copy |
|---|---|---|---|---|
| Before | 3840 | about 58 /s, uneven (p95 21.5 ms) | about 58 | about 1 ms |
| Fix A only | 3840 | 67–70 /s | 17–23 | 30–48 ms |
| Fix A + B | 3840 | 62–64 /s | 56–59 | about 3 ms |
| Fix A + B | 3072 | 72.0 /s (p95 14.9 ms, no frame over 25 ms) | 72 | about 1 ms |

Looking at lighter scenes (about 470 draws per frame), fix A + B holds a locked 72 at eye width 3840 as well. The remaining shortfall at 3840 in heavy views is GPU load: dropping to 3072 removes it with the draw count unchanged.

## Cause 1: a 1×1 render target read back every frame

- **What happens.** `TextureCache::ProcessDownloadImages` (reached from `Rasterizer::OnSubmit` / `OnFence`) reads back every GPU-modified linear or narrow image. Farpoint renders a 1×1, 64-bit, tiled render target (most likely UE4 eye adaptation, usually at 0x26a1d0000) every frame. Each readback calls `scheduler.Finish()`, so the GPU command processor waits for the GPU to drain: 3–27 ms each, 18–47% of that thread's time.
- **Its data is never used.** Nothing reads the per-frame pixel:
  - a hardware data breakpoint on its 8 bytes (all threads, 2 minutes, with a self-test) saw no access;
  - its physical memory has no second mapping;
  - none of the three buffer-cache paths that copy guest RAM to the GPU ever covered it.
- **Other 1×1 targets do matter.** A few other 1×1 render targets (0x217780000, 0x213190000 in these sessions) are read back once or twice at load, and their memory is later uploaded by the buffer cache. Skipping those breaks exposure (washed-out picture).

**Fix A** (`16-repeat-readbacks.patch`, mode `repeat`): the first 8 readbacks of each 1×1 render target are made as before. After that, a target that keeps being read back is no longer copied, unless the buffer cache is seen uploading its memory, in which case copying resumes for it permanently.

## Cause 2: the headset copy starves when nothing throttles the title

- **What happens.** With the per-frame wait gone, the title submits GPU work continuously. The OpenXR host's copy of each frame (`OpenXrHost::CopyFrame`) runs on a second Vulkan queue and blocks the host's frame loop on `waitForFences`. On a saturated GPU that copy queues behind the title's next frame: 30–48 ms per copy, and the headset loop drops to about 20 Hz. The old readback wait had been hiding this.
- **A coarser brake costs too much.** Holding the GPU thread until the host has copied a frame (level 2) fixed the headset rate but held the title to 36–45 /s in heavy views.

**Fix B** (`19-gate-submits-during-copy.patch`, brake level 3): a flag is set around `CopyFrame`; `Scheduler::SubmitExecution` holds new submissions while it is set (5 ms at most). Copies take 1–3 ms and the title keeps processing commands.

## What did not work (so it isn't repeated)

| Attempt | Result |
|---|---|
| Deferring the 1×1 readback to the scheduler's priority thread, or skipping all 1×1 readbacks | Washed-out picture (the load-time readbacks were lost too) and a stalled headset loop |
| Copying the pixel GPU-side into buffers that bind its memory | No buffer ever binds the per-frame pixel; the bindings seen belonged to recycled memory of other targets |
| Signalling `EventWriteEop` fences only when the GPU reaches them | Farpoint issues about 70 per frame; a submit per fence halved the frame rate and changed nothing visually |
| Keeping only the GPU wait, or the copy without the memory write | Washed-out picture: the written data of the load-time targets is what matters |
| Pinning shadPS4 to CPUs 0–15 (the V-Cache CCD) | No change in pacing. Applied from launch, it reordered the game's threads enough to bring back the 0x3FC000 crash during loading |

## Switches in the test build

- `SHADPS4_PIXEL_READBACKS`: `repeat` (default), `wait` (original behaviour), plus test modes.
- `SHADPS4_HMD_FRAME_BRAKE`: `3` (default), `2`, `1`, `0`.
- `SHADPS4_FARPOINT_PROBE=0` turns the diagnostic logging off.

## Files

All patches are in `E:\ClaudeExtendedWorkspace\FarpointBuild` on the user's machine (03–19; they apply in order on top of fix 02). Patches 03–15 and 17–18 are diagnostics and discarded experiments. The fix is the `repeat` mode from 16 and the level 3 brake from 19. Both currently lean on the probe header for shared state, and a clean two-change patch still needs to be extracted.
