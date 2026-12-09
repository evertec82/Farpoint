# 07: Objects missing at the right eye's outer edge

**Status:** fixed with patch 42 and verified in play, 6 Dec 2026. Patches 35–39 were earlier attempts. Their code is still in the branch behind switches the launcher forces off, and can be dropped.
**Commit:** 8e09d1d (patch 42). Patch 47 (9a54487) only puts it on a live key, Ctrl+Shift+R.
**Code:** `src/core/libraries/vr_tracker/vr_tracker.cpp`, namespace `EitherEye`.

## Symptom
With the headset's real (asymmetric) field of view, objects vanish at the right eye's outer edge, never the left. Raising the FOV percentage doesn't help.

## Cause
- `vr.InstancedStereo` is off, so each eye is its own view (stereo pass 1 left, 2 right, view+0x8c0).
- `r.OcclusionNoRightEye` is registered with a default of 1. Its data pointer is the global 0x4ae0510, read in the visibility loop 0xfe78a0.
- With it at 1, the right view isn't culled on its own. It is given **the left view's primitive visibility bitmap** (view array +0x1238 copied to +0x37a8, stride 0x2570).
- The left eye's frustum doesn't reach as far right as the right eye's outer side, so objects visible only there are dropped.

## Fix (patch 42)
- **Where:** the box test 0x1ad4b10 (volume, centre, half-size → al) has 41 callers. The four calls in the visibility workers are at 0x1031e26, 0x10321b2, 0x10324c1 and 0x103277a (each `add rdi,0x9d0; call`).
- **The redirect:** those four calls are pointed at a `jmp [rip+0]` stub placed in the 14 bytes of `0x90` padding at 0x1031b12. All five sites are checked before writing.
- **The host function:**
  1. runs the original test;
  2. on a miss for view pass 1 whose next view (+0x2570) is pass 2, tests the right view's frustum (view+0x9d0 of that view) as well.
- **Effect:** a primitive is kept when its box touches either eye's frustum. The shared bitmap, the projection and the shadows are left exactly as shipped.
- **Switch:** `SHADPS4_FARPOINT_EITHER_EYE_CULL=1` (launcher checkbox, on), or `key` to install it with Ctrl+Shift+R toggling it.

## What did not work (so it isn't repeated)
| Attempt | Result |
|---|---|
| `SHADPS4_VR_FOV_SYMMETRIC=1` (equal view to both sides) | cured culling, but sun shadows shifted with head movement (the cascade fitter 0x1a4b440 uses the mean half-FOV) and the picture lost sharpness |
| 35: widen only the view toward the nose (`SHADPS4_VR_FOV_INNER`) | shadows still shifted |
| 36: `r.OcclusionNoRightEye` = 0 (`_RIGHT_EYE_CULLING`) | cured culling, but changed sun shadows |
| 38: wider left-eye cull volume in PreRenderView (`_WIDE_CULL`) | cured culling, but altered the frustum object other passes use |
| 39: sun shadow maps fitted around the player (`_SHADOWS_AROUND_PLAYER`) | never called in the test level, which has no whole-scene cascades |

## A related finding: the "moving blurry layer" was the game's own
- **What the user saw:** a moving layer of blur, which looked like a shadow problem through all of the above.
- **What it was:** Impulse Gear's edge-of-view texture blur (`r.AdaptativeMipBias`, default 1, registered in 0xfe4790). Here it was drawn in the right eye only, giving a line that followed the head.
- **The fix:** `r.AdaptativeMipBias=0` removes it. The launcher's "No texture blur toward the edge of view" box holds it at 0 through the settings holder (see 08).
- **Not investigated:** why the blur centre is wrong per eye. The likely reason is that the blur centre doesn't match each eye's viewport in the packed two-eye target.
