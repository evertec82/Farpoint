# 08: Engine settings held by name, and the slow closed-in level (hidden-object skipping)

**Status:** verified in play, 6 Dec 2026 (build 45). With `r.HZBOcclusion=1`, the slow level went from 32.7 to 72.0 frames a second.
**Commits:** 005bcd8 (40, settings holder), 215c823 (41, keys), b6775af (45, settings set from text), c0db242 (46, lines that start at the game's value), 9a54487 (47, beeps on their own thread).
**Code:** `src/core/libraries/vr_tracker/vr_tracker.cpp`, namespace `Cvars`. The launcher builds the list (see 11).

## The settings holder
- **The list:** `SHADPS4_FARPOINT_CVARS="name=value;name=value;…"`. A value containing a "." is a float; anything else is an integer.
- **Finding a variable:**
  - The console manager pointer is the global 0x4770558. Its virtual +0x88 finds a variable by its UTF-16 name.
  - Variable interface: +0x38 integer data, +0x40 float data (two values each: game thread, render thread), +0x60 set from text `(this, UTF-16 value, flags)`, +0x68 get integer, +0x70 get float.
- **Setting it:**
  - Plain variables are written directly, then re-asserted every 1,024 tracker reads.
  - Reference-type variables (`r.HZBOcclusion`, `r.CapsuleShadows`, `r.DistanceFieldShadowing`, `r.LightShaftQuality` …) have no plain data. They are set through +0x60 with flags 0x09000000 (console priority), on the game thread only.
- **Live keys:**
  - Ctrl+Shift+1…9 switch line N between the wanted value and the game's own. Ctrl+Shift+0 switches all of them.
  - A high beep means held, a low beep means the game's value. The beep runs on its own thread; the blocking `Beep` cost a 63 ms hitch.
  - A line starting with `-` gets its key, but starts at the game's value.
- **The launcher's order:** the "No texture blur" box puts `r.AdaptativeMipBias=0` first, the "Skip hidden objects" box puts `r.HZBOcclusion=1` second, then come the lines of `farpoint-cvars.txt`. That file currently holds only `r.StaticMeshLODDistanceScale=0.25`, which the user keeps because it looks better.

## The slow level: root cause in the emulator
- **Symptom:** in a closed-in level reached after a level change (cliffs hiding large areas), 29–33 title frames a second (every frame over 25 ms), with about 5,800 draws a frame against about 2,100 elsewhere. Virtual Desktop still showed 72 because it was reprojecting.
- **Cause:** `src/video_core/amdgpu/liverpool.cpp` answers every occlusion counter dump (`EventWrite` ZpassDone / PixelPipeStatDump) with a made-up, ever-growing pixel count (`pixel_counter += 0x2FFFFFF`, valid bit set). Every occlusion query therefore says "visible", and the game's hidden-object culling never removes anything.
- **Workaround in use:** `r.HZBOcclusion=1` switches UE4 to its shader-based hierarchical-Z occlusion test, which doesn't use the counters.
  - The same spot ran at 72.0 /s with about 2,100–2,200 draws a frame.
  - Cost: about 7 image readbacks a frame, with the GPU thread waiting 0.7–2.2 s in every 10 s. It held 72 throughout the playthrough.
- **The proper, general fix (not done):** real occlusion queries in the emulator. That means Vulkan occlusion queries between counter dumps, with the cumulative count written to the dump address once the result is available. It's a sizeable renderer change, and would benefit every title.

## Caveat seen once
With build 61's automatic sky-capture dumps, the HZB test judged visible objects hidden (pop-in). That is why those dumps became opt-in (patch 64, see 09). It hasn't happened since.
