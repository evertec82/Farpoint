# 11: Launcher as of build 78

**Status:** in use for every test since 4 Dec 2026. The build 78 version has been verified.
**Files:**
- On the branch: `farpoint-launcher/launch-farpoint.ps1`, `initialize-farpoint.ps1`, `FarpointProfiles.cs`, and `farpoint-cvars.txt` (commit 13d838f).
- What the user has installed is the copy in `pc-vr`.
- Entry 04 covers the FOV and resolution changes. This entry covers everything added since.

## Options, in form order
| Control | Saved as (farpoint-settings.json) | What it sets |
|---|---|---|
| Anti-aliasing drop box: game's FXAA, DLAA, DLSS Quality / Balanced / Performance / Ultra Performance | `AntiAliasing` (also `-AntiAliasing` parameter) | writes `anti_aliasing` and `dlss_mode` into `user/vr_settings.json` (no BOM), clears `SHADPS4_FARPOINT_DLAA` (entry 10) |
| Match the headset's field of view; FOV % | `MatchHeadsetFov`, `FovPercent` | `SHADPS4_VR_FOV_OF=headset`, `SHADPS4_VR_FOV` (entry 04; 110% recommended) |
| Walk the way I look | `MoveByHead` | `SHADPS4_XR_MOVE_BY=head` (entry 06) |
| Crouch: right stick down | `Crouch` | `SHADPS4_XR_CROUCH=0.45` (entry 06) |
| Draw objects at the right eye's outer edge | `WideCulling` | `SHADPS4_FARPOINT_EITHER_EYE_CULL=1`; forces the superseded culling and FOV switches off (entry 07) |
| No texture blur toward the edge of view | `SharpEdges` | `r.AdaptativeMipBias=0` first in `SHADPS4_FARPOINT_CVARS` (entries 07 and 08) |
| Skip objects hidden behind others | `SkipHidden` | `r.HZBOcclusion=1` second in `SHADPS4_FARPOINT_CVARS` (entry 08) |
| Cheat: take no damage / weapons never overheat / enemy damage x | `GodMode`, `NoOverheat`, `DamageMultiplier` | `SHADPS4_FARPOINT_GOD`, `_NO_OVERHEAT`, `_DAMAGE` (entry 06) |

- **Hidden option:** the shadow-fit checkbox (`SteadyShadows`) is still in the form but hidden, and its variable is always cleared. It can be removed with patch 39.
- **Turn rate:** `SHADPS4_XR_GAME_TURN_RATE` defaults to 49 for the turn-speed menu.
- **Engine settings file:** `farpoint-cvars.txt` is read and its lines appended to `SHADPS4_FARPOINT_CVARS`. It holds `r.StaticMeshLODDistanceScale=0.25`, which keeps detailed models four times further away; the user keeps it on.
- **Form:** 730 px tall. Rows below the anti-aliasing box shift 60 px.

## Pitfalls met
- **Variable names are case-insensitive in PowerShell.** A checkbox variable named `$moveByHead` collided with the typed `[int]$MoveByHead` parameter ("Cannot convert … CheckBox … to System.Int32"). New control names were checked against every existing name.
- **Encoding:** `launch-farpoint.ps1` keeps its UTF-8 BOM, and `vr_settings.json` is written without one (the emulator's JSON reader).
- **Old saved settings:** the launcher clears every superseded switch, so a stale saved setting can't turn an old experiment back on.
