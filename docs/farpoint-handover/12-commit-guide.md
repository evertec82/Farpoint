# 12: Commit-by-commit guide to the branch (what to keep, what to drop)

**Where the source is:** branch **`farpoint-upstream-preview` on github.com/Braxusx/FarpointBuilds**, source of build 78 at **5f5a9c0**, followed by one commit that adds these notes (`docs/farpoint-handover/`).
- It contains 89 commits on top of your v0.9.6 (`farpoint-upstream-preview` @ edf8399), so it fast-forwards from your branch.
- The fork's `main` is your older standalone layout. It was left as it was.

**What the user's build 78 is:** this exact tree, built with the CMake targets `shadps4` and `farpoint_dlss_host`. It was compared file by file before the push.

**Diagnostics:**
- Many commits are diagnostics that were kept because later work sits on top of them. The probe header `src/common/farpoint_probe.h` is shared state for several of them.
- A clean set needs the kept parts re-cut without the probe. Nothing below has been re-cut yet.
- The AGENTS.md rule on game-specific code means only the general fixes (09, and 03's two changes) suit upstream shadPS4. The Farpoint hooks belong in the port.

## Keep (features and fixes, all verified in play)
| Entry | Commits |
|---|---|
| 02 transition range clamp | ddeb84d |
| 03 pacing: 1×1 readback `repeat` mode, frame brake level 3 | d7132f2, b059393 (they lean on the probe: 64fdb10, 00db0da, 8134cee) |
| 05 left hand and arm | 7e3faf0, 9681bf4, 1cad318, 1999ef4, 1ac0529, 3fe9250, ade48f3, e42b0ba |
| 06 head movement, play aids, crouch, lost controller, turn menu | eec7d00, dceaeea, 819dfcc, cee3177, 25a6e00, 8b9a811 |
| 07 either-eye culling (+ live key) | 8e09d1d, 9a54487 |
| 08 settings holder, keys, set-from-text, `-` lines | 005bcd8, 215c823, b6775af, c0db242 |
| 09 rendering fixes | f3b8209, fcb1d23, 51ac9e8, a5d3e92, 4ade5f8, 3e8207d, 7697a62 |
| 10 DLAA / DLSS | 253e903, c6db2c3, a8acdba, 06a4e96 (View-buffer finder needed by DLSS), dcded64, 2b24f66, 6a0184c, 1fbb0d7, ba88cb2, e755a07, 1ae2fd1, 5e4ed1a, 7437c30, 3012362, 1655345, a1f0a3f, d8b59ea, 899861d |
| 11 launcher | 13d838f |

## Drop or keep off (diagnostics and superseded experiments)
| Commits | What |
|---|---|
| 946d8b9, 0430d87, 2d43173, 269e014, 0fab9df, a9ff09e, 337caa9, 6110d4e, a79ac82, 25bb74b, f8b036e, e336227, 2a9c90a | pacing experiments before the `repeat` mode and brake level 3 (entry 03's "what did not work"). The kept modes are written on top of them, so re-cut those two changes rather than reverting these |
| 8217aa3 | left-hand script census (diagnostic) |
| 8d7abc8, c91d224 | per-eye draw census |
| 91e6b74, 3fb1bd2, eca692a, b5cc074, b428e7f | culling and shadow experiments 35–39 (switches forced off by the launcher) |
| 43aa765 | cutscene pacing log (optional; useful) |
| 5732c83, 65de317, 1697dbf, 881e2fc, 38bbb5f, 9c3e6eb, 2200877, fbea133, 6272231 | live switches, frame and texture captures used to find entry 09d |
| 31a9885, 3794bc6, 85eef19, b318383 | sky-capture watch and dumps (64 makes the automatic dumps opt-in; drop all four together) |
| d2c3844 + 5f5a9c0 | patch 63 and its revert (net zero) |

## Debug keys in the build (all Ctrl+Shift)
| Key | Action |
|---|---|
| 1–9, 0 | held engine settings |
| R | either-eye culling |
| M | CMask reads |
| P | stencil clears |
| E | relaxed depth-equal |
| C | frame capture |
| D / T / L, J, K, N, A, X | texture experiments |
| W | View-buffer dump |
| G | DLSS mode cycle |
| H | jitter flip |
| S | bilinear control |
| Y | DLSS capture |

Only Insert (the VR SETTINGS panel) is meant for players.
