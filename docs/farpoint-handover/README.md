# Farpoint PC VR: fixes and findings for handover

These are fixes and discoveries made while playing the v0.9.6 build (`farpoint-upstream-preview` @ edf8399). Each one has its own numbered write-up, and the ready-to-use files are alongside.

**Source (9 Dec 2026):** all the work is on branch **`farpoint-upstream-preview` of github.com/Braxusx/FarpointBuilds**.
- Commit **5f5a9c0** is 89 commits on top of edf8399 (so it fast-forwards from your branch) and is the exact source of the user's tested build 78.
- The one commit after it adds this handover as `docs/farpoint-handover/`.
- The fork's `main` (your older standalone layout) was not touched.
- Entry 12 says which commits are features and which are diagnostics.

**Not in the emulator source:**
- `nvngx_dlss.dll` and `Farpoint_DLSS.dll` (entry 10; the bridge's source is in `tools/farpoint-dlss-bridge/`). They ship in release zips only and are never committed.
- The game patch of entry 01. It is a shadPS4 patch file (`patches/FarpointFixes/` in this folder) that goes in `pc-vr/user/patches/FarpointFixes/`.

| # | Issue | Status | Files |
|---|---|---|---|
| 1 | Render-thread crash writing to 0x3FC000 (opening cutscene, high eye width): the game truncates its GPU pool budget to 32 bits | Patch 1.1 verified (31-minute session, 3 Dec) | `01-GPU-pool-budget-crash.md`, `patches/FarpointFixes/` |
| 2 | Emulator assertion `image.cpp:263` (image transition range outside the image), when starting the intro cutscene from the menu | In the branch (ddeb84d); no crash since, but the bad range has not recurred to prove the fix | `02-image-transition-range.md`, `02-image-transition-range.patch` |
| 3 | Uneven open-world pacing: (a) a 1×1 render target read back every frame stalls the GPU thread; (b) without that stall the headset copy starves | Verified in play (4 Dec). In the branch (d7132f2, b059393), still with the diagnostic probe they lean on | `03-open-world-pacing-readback.md` |
| 4 | Launcher: FOV was a percentage of a PSVR's view, not the headset's; resolution list did not match Virtual Desktop presets | Verified in play (4 Dec): 110% of the headset's view is the sweet spot | `04-launcher-fov-and-resolutions.md`, `04-launcher.diff`, `04-launcher/` |
| 5 | Free left hand and arm on the second Touch controller, foregrip grab, reach limit, no Aim-controller outline | Verified in play (5 Dec) | `05-left-hand-and-arm.md` |
| 6 | Player options: head-oriented movement, crouch, smooth-turn speed menu, play aids, lost-controller hold | Verified in play (5–8 Dec); the hold didn't cure the game-side ammo display drift | `06-player-options.md` |
| 7 | Objects missing at the right eye's outer edge (`r.OcclusionNoRightEye` shares the left eye's visibility); the game's edge-of-view texture blur | Verified in play (6 Dec) | `07-right-eye-edge-culling.md` |
| 8 | Engine settings held by name with live keys; slow closed-in level from the emulator's faked occlusion counters (`r.HZBOcclusion=1`) | Verified in play (6 Dec): 32.7 → 72.0 fps | `08-engine-settings-and-hidden-objects.md` |
| 9 | Emulator rendering fixes: partial stencil clear, unmap without download, metadata stand-in, layered overlap, stale expand, view level kept (green world), all-level copies | Full playthrough clean on build 65 (8 Dec) | `09-emulator-rendering-fixes.md` |
| 10 | NVIDIA DLAA and DLSS upscaling through a helper process (`farpoint_dlss_host.exe`) | Verified on build 78 (9 Dec): 72 fps; GPU 70% DLAA, 62% Quality, 56% Performance. The DLSS mode is chosen at start | `10-dlaa-and-dlss.md` |
| 11 | Launcher as of build 78 (anti-aliasing drop box and the options above) | Verified (9 Dec) | `11-launcher.md`, `farpoint-launcher/` on the branch |
| 12 | Commit-by-commit guide: what to keep and what to drop | — | `12-commit-guide.md` |
