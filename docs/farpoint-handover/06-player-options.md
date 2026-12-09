# 06: Player options: head-oriented movement, crouch, smooth-turn speed, play aids, lost controller

**Status:** all verified in play, 5–8 Dec 2026, except the lost-controller hold. That one is harmless but did not fix the symptom it was written for (see below).
**Commits:**
| Feature | Patch | Commit |
|---|---|---|
| Head-oriented movement | 28 | eec7d00 |
| Play aids | 33 | dceaeea |
| Crouch | 34 | 819dfcc |
| Lost-controller hold | 46 | cee3177 |
| Turn-speed menu | 66, 74 | 25a6e00, 8b9a811, 5e4ed1a |
| Restart-to-apply notice | 78 | 899861d |

All of these are launcher options or in-game menu rows (see 11).

## Head-oriented movement (patch 28)
- **How the game steers:**
  - MoveForward 0x165f80 and MoveRight 0x166360 take the root's yaw, plus an offset chosen by ControllerConfiguration (character+0xa70).
  - In config 4 (the gun) they add the gun's yaw (TrackedController1Orientation, +0x960). So by default you walk where the gun points.
- **Fix (emulator only, `src/core/vr/openxr_host.cpp`):**
  - The left-stick vector is rotated by (head heading − gun heading). Both headings are taken in OpenXR local space, from forward vectors projected onto the ground.
  - The angle is held while either direction points within about 15° of vertical.
- **Switch:** `SHADPS4_XR_MOVE_BY=head` (launcher: "Walk the way I look").

## Crouch (patch 34)
- **How it works:**
  - `g_crouch_drop` (atomic float, `vr_runtime.h`) is subtracted from Y in `Runtime::PositionToTracker`, so the headset, gun and controllers all go down together.
  - With the gamepad layout, pulling the right stick down (y < −0.7, |x| < 0.5) toggles it. It re-arms above −0.4.
  - The drop eases in over 0.33 s. With crouch enabled, right-stick Y isn't passed to the title.
- **Switch:** `SHADPS4_XR_CROUCH=<metres>` (0.05–1.2; the launcher uses 0.45).

## Smooth-turn speed (patches 66, 74)
- **The menu:**
  - Insert opens the VR SETTINGS panel, a semi-transparent OpenXR quad layer in front of the eyes (`src/core/vr/menu_panel.h`).
  - Its turn row runs from 20% to 300% of the game's own speed, in steps of 10.
  - The arrow keys are kept from the game while the panel is open.
- **How each direction works:**
  - Slower: the right stick's push past the title's dead zone is scaled down.
  - Faster: the stick goes through unchanged, and the seat turns by the rest (`Runtime::TurnViewBy`).
- **Game turn rate:** the game's own rate is taken as 49°/s, which is the game's saved setting (`SHADPS4_XR_GAME_TURN_RATE`).
- **Saving:** in `user/vr_settings.json` as `turn_percent`. The older `vr_turn_speed.json` is read once if the new file has no speed.
- **Switch:** `SHADPS4_XR_TURN_MENU=0` restores the game's speed and turns the panel off.

## Play aids (patch 33, off by default)
| Variable | Effect | How |
|---|---|---|
| `SHADPS4_FARPOINT_GOD=1` | the local player takes no damage | TrackedCharacter TakeDamage (vtable 0x44c7590, slot +0x530 → 0x167f70) returns 0 |
| `SHADPS4_FARPOINT_DAMAGE=<0.1–1000>` | enemy damage multiplier | enemy TakeDamage 0xb3a90 (vtables 0x44b0ce0, 0x44c6080) called with scaled damage |
| `SHADPS4_FARPOINT_NO_OVERHEAT=1` | weapons never overheat | WeaponHeatUpComponent (vtable 0x44ae6a0, tick +0x2d8 → 0xaaf90): CurrentHeat (+0x110) set to 0 before its tick |

The game also has its own `RefugeGameMode` DamageMultiplier (+0x474), QuickKill, KillAllEnemies, FinishLevel, RestartCheckpoint and UnlimitedAmmo natives, if you'd rather drive those.

## Lost tracked controller held in place (patch 46)
- **What changed:** a controller that was position-tracked and then loses tracking (idle timeout, headset menu) is held at its last pose with zero velocities. Before, `Runtime::ReleasePad` and `GetPad` glided it to an assumed place that followed the head.
- **Switch:** `SHADPS4_XR_LOST_CONTROLLER=glide` restores the old glide.
- **Not fixed: the floating ammo display.** The rifle's holographic ammo display (`WeaponKnock → HoloSight → RocketAmmo`) still drifts while the controller is idle, even though the reported pose is constant. The cause is inside the game, and the user dropped it as a minor annoyance.
