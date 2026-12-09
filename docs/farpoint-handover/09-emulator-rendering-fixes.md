# 09: Emulator rendering fixes (general; upstream candidates)

**Status:**
- The user finished the whole game on build 65 (8 Dec 2026) with none of these faults returning.
- Patch 76's copy fix was verified on build 76.

**Scope:** these are general emulator changes, not Farpoint hooks. Each one has a switch that restores the old behaviour. All are in `src/video_core/`.

| # | Patch | Commit | Symptom in Farpoint | Switch to restore old behaviour |
|---|---|---|---|---|
| a | 31 partial stencil clear | f3b8209 | Ground glow under burning wreckage in the left eye only | `SHADPS4_PARTIAL_STENCIL_CLEAR=0` |
| b | 44 unmap without download | fcb1d23 | 3 s stretches at 28–37 fps in cutscenes | `SHADPS4_UNMAP_DOWNLOADS=1` |
| c | 48 CMask reads filled | 51ac9e8 | 144 warnings a second (`Unhandled metadata type CMask`) | `SHADPS4_CMASK_READS=raw` |
| d | 57 metadata stand-in | a5d3e92 | Dark dotted polygon pieces on distant rocks | `SHADPS4_META_FILL_STICKY=1` |
| e | 58 layered overlap | 4ade5f8 | Green world after some level loads (one case) | `SHADPS4_LAYER_OVERLAP_VIEW=1` |
| f | 60 stale expand | 3e8207d | Sandstorm specks: a dust texture's top level blank | `SHADPS4_EXPAND_STALE=1` |
| g | 65 view level kept | 7697a62 | Green world (the main case): sky cube with green faces | `SHADPS4_OVERLAP_VIEW_RESET=1` |
| h | 76 all-level depth/colour copy | 1655345 (part) | `ASSERT(num_mips == 1)` crash at a render-size change | none |
| i | fix 2 transition range clamp | ddeb84d | `image.cpp:263` assertion (entry 02) | none |

## a. Partial stencil clear (vk_rasterizer.cpp, vk_scheduler.cpp)
- **The bug:** `Rasterizer::BeginRendering` turned `DB_RENDER_CONTROL.STENCIL_CLEAR_ENABLE` into a whole-attachment `AttachmentLoadOp::eClear`. That ignores the clearing draw's viewport and scissor.
- **Why Farpoint shows it:** Farpoint packs both eyes into one target and clears the stencil one eye at a time. Clearing the right eye wiped the left eye's stencil marks, and lights that test those marks were rejected.
- **The fix:** when the clearing draw's rectangle (scissors ∩ viewport 0, clamped to the image) is smaller than the attachment, the rectangle is cleared with `vkCmdClearAttachments` after `BeginRendering` instead.
- **Measured:** about 2 whole and 4 partial clears a frame, at 72.0 fps.

## b. No GPU download for memory being unmapped (vk_rasterizer.cpp, buffer_cache.cpp)
- **The bug:** the game allocates and releases 128 MiB direct-memory blocks in bursts during scene changes. Each release went `MemoryManager::Free → FreeGpuUnmap → BufferCache::InvalidateMemory`, which downloads GPU-written data for the range and waits for the GPU: 20–26 ms per release, on the RHI thread.
- **The fix:** `Rasterizer::UnmapMemory` no longer downloads. `BufferCache::DiscardMemory` clears the GPU-modified marks instead (`UnmarkRegionAsGpuModified(addr, size, true)`). Memory being unmapped has no reader left.
- **Result:** the same bursts with no slow frees, at 67–71 fps.

## c. CMask texel-buffer reads (buffer_cache.cpp)
- **The change:** `SynchronizeMemoryFromImage` answers a read of a CMask address with 0xFFFFFFFF ("all drawn"), the same way it already answered HTILE.
- **Why:** this silences the warning. It didn't change the picture; patch 57 then made the fill safe.

## d. Metadata stand-in values no longer persist or feed copies (buffer_cache.cpp, vk_rasterizer.cpp)
- **What the stand-in is:** the buffer cache answers shader reads of HTILE (and, with c, CMask) by filling **only the GPU-side copy** with a constant, without telling the memory tracker.
- **What went wrong:**
  - The constant stayed in place as if it were memory content.
  - `Rasterizer::CopyBuffer` obtains its source with `is_texel_buffer = true`. So a title GPU copy whose source address had once been registered as metadata (pool memory that was a depth buffer's HTILE and now holds texture data) was given the constant.
  - The title moves lightmap mip tails between texture slots every few seconds with such copies. The `0x0000000F` constant spread over levels 1+ of BC3 lightmaps, and appeared as dark dots in a grid on distant rocks.
- **The fix:**
  - `CopyBuffer` obtains a metadata-registered source as a plain buffer.
  - After an HTILE or CMask fill, the range is marked CPU-modified, unless it is GPU-modified, so the next real read re-uploads.
- **Note:** tails that are already spoiled need a fresh launch.

## e. More layers than a cached image has gets its own image (texture_cache.cpp)
- **The bug:** at an equal address, `ResolveOverlap` reached "use image view" whenever the format differed, without checking layers. A cube render target placed where a single-layer texture used to be was served by a view of the old image, so all six faces landed in layer 0. That produced 713 "Transition range … outside image" warnings in one session, and a wrong reflection or sky capture.
- **The fix:** treat it like pool reuse; the old image is freed if unused for 32 ticks, and a new image is made.

## f. Do not expand a cached image whose memory has changed since (texture_cache.cpp)
- **The bug:** at an equal address, `ResolveOverlap` expands a cached image into a larger or block-compressed one. It uploads the new image from memory and then copies the cached image's levels over it. If the cached image is CPU-dirty, that copy puts stale texels over fresh data.
- **Seen in Farpoint:** a BC3 1024×1024 sandstorm dust texture had a blank top level on the card while memory held the image.
- **The fix:** such cases are treated as pool reuse. Compressed-over-uncompressed expansions are logged.

## g. Keep the level and layer found for a request across overlap merges (texture_cache.cpp)
- **The bug:**
  - `FindImage` reset the view level and layer before each overlapping image.
  - A render target that was one level of a larger image was found correctly. But when a later overlap merged a small piece into that same image, the merge returned the image without a level, and the draw landed in level 0.
  - The colour-buffer `ImageInfo` has `layers = NumSlices()`, so the search region grows with the face index. That is why only faces 3–5 were hit.
- **Seen in Farpoint:**
  - UE4's sky-light filter (`TCubeFilterPS`) drew faces 3–5 of level 1 into level 0 of the scratch cube.
  - Level 1 therefore kept UE4's scratch clear value (0, 10000, 0, 0), and `FCopyTexture2DCS` copied that into the final sky cube.
  - Result: the green world after level changes.
- **The fix:** the level and layer are kept unless a later overlap gives another image, or a level or layer of its own.

## h. `Runtime::CopyImageWithBuffer` copies every common level (vk_runtime.cpp)
- **The bug:** depth ↔ colour copies through a buffer asserted `num_mips == 1`. The game's targets, reallocated at a change of render size, have more levels.
- **The fix:** all levels both images have are copied, with a 128 MiB cap on the staging buffer.

## Dropped
- **Patch 63** (copy in GPU-drawn pieces met before the merged image existed, d2c3844): reverted in 5f5a9c0. It was never tested, and the problems it was written for were solved by 64 and 65.

## Not fixed in the emulator
- **Exit crash:** Farpoint exits with 0xC0000409 after the normal shutdown lines (fault context shows 0xdededede). The user left it, as with Far Cry 2.
- **Occlusion counters:** faked occlusion counters (`liverpool.cpp`); see 08.
