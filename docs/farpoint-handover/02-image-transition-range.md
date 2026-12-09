# Fix 2: emulator assertion `image.cpp:263` (image transition range outside the image)

**Status:** source fix written 3 Dec 2026. It is untested: it needs an emulator build (`02-image-transition-range.patch`).
**Build:** v0.9.6 (`farpoint-upstream-preview` @ edf8399), with game patch 1.1 from fix 1 loaded.

## Symptom
- **When:** about 5 minutes into a session, in the main menu, right after choosing the intro cutscene from the game's own menu.
- **What happened just before:** the game loaded the save, opened `Activate.mp4` through AvPlayer and allocated two 256 MiB Garlic pools.
- **Then:** `[Debug] <Critical> (shadPS4:GpuCommandProcessor) image.cpp:263 lambda: Assertion Failed!`, and the process exited with 0xC0000005.
- **Not fix 1's crash:** this is not the GPU pool problem. Memory was fine; the pools were at physical 0x1EF000000 and 0x1FF000000, and no allocation failed.

## Cause
- **The failing check:** in `Image::GetBarriers` (src/video_core/texture_cache/image.cpp), a partial transition walks `mip` and `layer` over the requested `SubresourceRange`. It indexes `subresource_states[mip * info.resources.layers + layer]`, and that vector has `info.resources.levels × layers` entries. The assertion is `ASSERT(subres_idx < subresource_states.size())`.
- **What triggers it:** a transition was requested for a range extending past the image's own mip levels or layers. One plausible way is a view or descriptor (T#) that describes more mips or layers than the cached image it matched by address. Such a barrier would also be invalid for Vulkan.

## Fix
- **The change:** clamp the requested range to the image before the transition logic. If the range's base is entirely outside the image, transition the whole image instead.
- **Logging:** a warning gives the range, the image's guest address and its levels and layers, so the underlying mismatch can be traced. If the warning repeats every frame, the source of the oversized range is worth finding: it identifies which texture or view is involved.
- **The diff:** 24 lines added, nothing removed, in `02-image-transition-range.patch`.
