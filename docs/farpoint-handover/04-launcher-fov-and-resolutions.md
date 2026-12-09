# 04: Launcher. Headset-matched field of view and Virtual Desktop resolutions

**Status: written and verified in play on 4 Dec 2026. The launcher runs, and on the Godlike entry Virtual Desktop reports the render resolution at 100%.**

## Field of view

- **What was wrong.** The launcher's FOV slider is a percentage of a PlayStation VR's field of view (100° by 103° per eye, symmetric). The emulator already receives the real headset's field of view from OpenXR. A Quest 3 through Virtual Desktop reported 54° out, 40° in, 44° up, 55° down per eye (94° by 99°). At the launcher's default of 110% of a PSVR, the title draws about 53° on every side: 10–13° more than the headset can show toward the nose and upward, and slightly less than it shows outward and downward.
- **The emulator already has the fix.** `SHADPS4_VR_FOV_OF=headset` makes the percentage apply to the headset's own, asymmetric field of view. The launcher never set it.
- **Tested in play (Quest 3, Virtual Desktop):**
  - 100% of the headset's view: the picture's edges show and wobble during head turns. The runtime re-aims each frame by 1–3° on average and up to about 14° on fast turns.
  - 110% of the headset's view: edges only visible on very fast turns. The user called this the sweet spot.
- **Launcher change.** A checkbox "Match the headset's field of view (recommended)", on by default, sets `SHADPS4_VR_FOV_OF`. The slider keeps its range and its 110% default; its label says which view the percentage refers to. The choice is saved in `farpoint-settings.json` as `MatchHeadsetFov`.

## Resolutions

- **What was wrong.** The list was multiples of the PSVR eye (960×1080) that did not line up with Virtual Desktop's presets.
- **Launcher change.** Three widths added so every Virtual Desktop preset width for a Quest 3 is present, each labelled with the preset's name and size: 1728 (Low), 2112 (Medium), 2496 (High). 2688 (Ultra) and 3072 (Godlike) were already there. A 1440 entry was added below them as well. Screen percentages: 180, 220, 260, and 150.
- **Virtual Desktop's preset sizes** (read from the user's headset menu): Godlike 3072×3264, Ultra 2688×2880, High 2496×2688, Medium 2112×2304, Low 1728×1824.
- **Limit.** The title scales its own 8:9 picture, so heights are 3–7% taller than Virtual Desktop's (for example 3072×3456 against 3072×3264). Matching the shape would need the title's render-target size changed, not just its screen percentage.
- **Memory tier.** The extra direct-memory tier that started at width 1536 now starts at 1440.

## Files

- `04-launcher.diff`: the three scripts against v0.9.6 (`launch-farpoint.ps1`, `initialize-farpoint.ps1`, `FarpointProfiles.cs`).
- `04-launcher/`: the modified scripts in full.

The new resolution profiles are generated on the next launch (the initialisation script sees the missing `eye-*.pak` files and regenerates the set from the user's own game data).
