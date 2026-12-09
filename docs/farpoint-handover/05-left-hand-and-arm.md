# 05: Free left hand and arm (second Touch controller)

**Status:** verified in play, 5 Dec 2026 (builds 27 and 32): "Everything works perfectly now". The foregrip grab was tested on the first gun only.
**Commits on `farpoint-upstream-preview` (Braxusx/FarpointBuilds):** 7e3faf0, 9681bf4, 1cad318, 1999ef4, 1ac0529, 3fe9250, ade48f3, e42b0ba (patches 20–27 and 32). 8217aa3 (patch 23) is a diagnostic census and can be left out.
**Code:** `src/core/libraries/vr_tracker/vr_tracker.cpp` (emulator only; no asset or pak change is needed).
**Addresses:** offsets into the unpacked eboot of CUSA04508 v01.00, image base 0. At run time they are added to the loaded base.

## What it does
- **Free hand:** the left hand and forearm follow the left controller the way the right ones follow the right controller.
- **Grabbing:** pressing the left grip within 13 cm of the gun's foregrip attaches the hand to the gun. Letting go frees it again.
- **Reach and gun:** the hand stops at the arm's real reach, and the gun stays in the right hand however far away the left one is.
- **When the left controller isn't tracked:** everything behaves exactly as shipped, with the hand snapping to the foregrip as the Aim controller does.

## How the game works (what we found)
- **Hand components:**
  - TrackedCharacter (`/Script/Refuge`) has LeftHandMesh at +0x810, MotionControllerLeft at +0x930 and MotionControllerRoot at +0x928.
  - The game's tick already copies a second controller's pose into TrackedController2* every frame. The eboot imports no libSceMove, so nothing ever supplies that pose.
- **Pose polling:**
  - `RefugeMotionControllerComponent` tick 0x11e4d0 calls the engine's PollControllerState 0xbfc00.
  - That walks the "MotionController" providers: pad provider vtable 0x47391d8, gun provider 0x47394c8, slot 0.
  - **Both providers ignore the Hand argument** and return the gun's pose, so the left component gets the gun.
- **Attach and detach:**
  - AttachLeftHand 0x15b420 parents the hand mesh to the gun at socket SecondaryHandAttachment.
  - DetachLeftHand 0x162600 parents it to the body mesh, which is animation-driven, not controller-driven.
  - Only scripts call these.
- **Where the arm's target comes from:** found with a census of all 83 TrackedCharacter script natives, and then by reading the Blueprint bytecode.
  - The active body script is `PlayerMaleAnimBP`, not `PlayerMale_IKinema_BP`.
  - Each tick it asks `GetLeftWristTransform` (0x1629c0: the weapon mesh's SecondaryHandAttachment socket, space 1) and composes the result with `GetMotionControllerTransform`.
  - Its detach rule is `CanLeftArmDetach = !IsLeftHanded()`. If the arm may detach, `LeftArmAttached = false` when the wrist is past `DetachArmLength`, or on the wrong side of the gun (`DetachArmNormalDot`).
  - The non-detaching hand is treated as mandatory: `UpdateWeaponAttachment(IsMandatoryHandAttachmentBroken, ControllerPositionThatPreservesHandAttachment)` moves the gun to keep it, and sets character+0xbad. That flag fades in the play-area warning Aim controller (ref_Opacity 0x161ea0).
  - `IsDetachedLeftHand` is asked only by `Player_LeftHand_AnimBP`, and only for the hand's own pose: relaxed when true, grip when false.

## The fix, piece by piece
1. **Left pose (patch 20):**
   - The provider vtable slots 0x47391d8 and 0x47394c8 and the component tick slot 0x44be170 are repointed lazily, on the first `sceVrTrackerGetResult` and after checking their contents.
   - For Hand == 0, the pose hook runs the game's own provider code on a copy of the provider whose tracker pointer is a host fake. `sceVrTrackerGetResult` then answers with `Runtime::GetMove(0)` (the left grip pose).
   - The game image itself is not written.
2. **Attach and detach (patches 20–21):**
   - The tick hook moves LeftHandMesh onto MotionControllerLeft (engine attach 0x1a7cc70, rules 0x4b2afd0) when the hand should be free, and calls the game's AttachLeftHand to grab.
   - The script's own AttachLeftHand and DetachLeftHand calls are set aside while the hand is the player's. This is done by repointing the native entry at UFunction+0xb0; the UFunction globals are AttachLeftHand 0x4769600 and DetachLeftHand 0x4769640.
3. **Wrist in the gun's frame (patch 24):**
   - `GetLeftWristTransform` (UFunction 0x47696f8) answers with the hand mesh's world transform re-expressed in the gun's frame.
   - The gun's frame is derived from one socket asked in world space and in gun space.
4. **Arm kept with the hand (patches 25–26, 32):**
   - Answering IsLeftHanded = true made the left hand mandatory, and then the gun followed the left hand. That was wrong.
   - Instead, one byte of the script's bytecode is switched: the value of `LeftArmAttached = false` at in-memory offset 8620 of `ExecuteUbergraph_PlayerMaleAnimBP` (0x28 false → 0x27 true).
   - The site is recognised by the call at offset 10167, and the bytes around it are checked.
   - The byte is set while the hand is free or holding (patch 32), and restored when the left controller isn't tracked.
   - **The same change as an asset edit, if you prefer to ship it in a pak:** in `PlayerMaleAnimBP.uasset`, the ubergraph bytes at disk offset 5208 are `14 01 2a000000 28`. Changing the `28` to `27` makes the rule permanent in every mode.
5. **Reach limit and no outline (patch 27):**
   - Arm length = |LeftArm − LeftForearm| + |LeftForearm − LeftWrist| from the body mesh.
   - If the left controller is further than 0.98 × that from the shoulder, the difference is taken off the left pose.
   - The UpdateWeaponAttachment UFunction (0x47698d8) runs the original and then clears character+0xbad, so the Aim-controller outline no longer appears when an arm is at full stretch.

## Switches
| Variable | Default | Meaning |
|---|---|---|
| `SHADPS4_FARPOINT_LEFT_HAND` | 2 | 2 full feature, 1 pose only, 0 off |
| `SHADPS4_FARPOINT_FOREGRIP` | -0.073,-0.163,0.131 | grab point in the gun's axes (m), measured from 7 grip presses |
| `SHADPS4_FARPOINT_GRAB_RADIUS` | 0.13 | m |
| `SHADPS4_FARPOINT_LEFT_REACH` | 0.98 | share of the arm's length |
| `SHADPS4_FARPOINT_LEFT_OFFSET` / `_ROTATION` | 0 / -45° pitch | hand mesh on the controller |
| `SHADPS4_FARPOINT_LEFT_HAND_POSE` | (relaxed) | `grip` keeps the gripping hand pose while free |
| `SHADPS4_FARPOINT_CONTROLLER_OUTLINE` | 0 | 1 lets the game show the Aim-controller outline at full stretch |

## Tools left behind
These are on the user's machine in `E:\ClaudeExtendedWorkspace\FarpointAssets`:
- **`extract-farpoint-assets.ps1`:** copies `Characters/TrackedCharacter/*.uasset` out of `pakchunk0-ps4.pak` (pak v3, uncompressed).
- **`disassembly\blueprint_disasm.py`:** a cooked UE 4.14 Blueprint bytecode disassembler, with its output for PlayerMaleAnimBP, PlayerMale_IKinema_BP, Player_LeftHand_AnimBP and PlayerCharacterBP. Each line shows the disk offset and the in-memory offset.

## Open
- **Other weapons:** the foregrip point was measured on the first gun only. Other weapons may want their own point.
- **PCVR sprint pak:** the port's `pakchunk100-PCVR-Sprint_P.pak` edits PlayerCharacterBP. It doesn't conflict with this, because the arm logic is in the animation Blueprint.
