# Fix 1: render-thread crash writing to 0x3FC000 (GPU pool budget truncated to 32 bits)

**Status:** patch 1.1 written 3 Dec 2026, awaiting an in-game test on v0.9.6. Patch 1.0 failed at startup (see below).
**Build:** Farpoint PC VR v0.9.6 (`farpoint-upstream-preview` @ edf8399). Game CUSA04508, APP_VER 01.00, eboot SHA-256 `92a21ff9e309ce5dd58b058c4b12329463697bb27fda98b5da353e0a73bd9c0f`.
**Settings:** eye width 3840, so the launcher sets `extra_dmem_in_mbytes` = 8192 and total direct memory is 0x320000000.
**Addresses:** "eboot+X" means an offset from the loaded eboot base (0x8A70000 in the logged session). The shadPS4 patch address is 0x400000 + X.

## Symptom
- **Where it happened:** about 8½ minutes in, during the opening cutscene before the landing. RenderThread 2 died with 0xC0000005 in libc's `memcpy` (libc.prx+0x4C221, `vmovdqa [rdi], xmm0`).
- **What it was copying:** 0x3B04 bytes, to destination 0x3FC000. That address is reserved and has no backing.
- **The call chain:**
  - FRenderResource::InitResource (eboot+0xADBE60)
  - → FColorVertexBuffer::InitRHI (eboot+0x19C56D0)
  - → PS4 RHI vertex-buffer creation (eboot+0x5C330, memcpy call at +0x5C575).
- **Where the destination came from:** the backing pointer of the new `FGnmMultiBufferResource`.

## Why the pointer is 0x3FC000
- **The allocator:** the game's small-block allocator (size class 6, slot stride 0x4000) needs a 4 MiB backing block.
- **Its failure path:** when it can't get one, the block initializer (eboot+0x6A620) references `Failed to allocate GPU memory (Size: %d)` and sets the base to 0. It still fills its 256 slots as base + i × 0x4000. The first slot handed out is 0 + 255 × 0x4000 = **0x3FC000**.

## Root cause: a 32-bit truncation in the game
1. **The budget:** after every direct-memory allocate and release, the game stores **budget = largest free direct-memory range − 1 MiB** in its memory manager (global at eboot+0x4928BB8, field +0x20, written at eboot+0x4FE1EE and +0x4FE5F3). The value comes from `sceKernelAvailableDirectMemorySize`. This part is 64-bit and correct.
2. **The truncation:** the pool creator (eboot+0x4D4DE0) sizes a new pool as `min(max(rounded request, 256 MiB), budget)`. It rounds the budget with **`and eax, 0xFFFFC000` at eboot+0x4D4E53**, a 32-bit operation that drops bits 32–63.
   ```
   4d4e1d  mov   rax, [r14+0x20]       ; 64-bit budget
   4d4e53  and   eax, 0xFFFFC000       ; <-- truncates to 32 bits
   4d4e58  cmp   rax, r12
   4d4e5b  cmovbe r12, rax             ; pool size = min(..., truncated budget)
   4d4e6d  call  0x4FE0C0              ; allocate the pool
   ```
3. **Why only on PC:** a console never reports a free range of 4 GiB or more, so this never fires on PS4. With 8 GiB of extra direct memory, it does. Just before the crash the game retired its five 256 MiB pools (physical 0x120000000–0x16FFFFFFF). The largest free range passed 4 GiB, and the budget wrapped to a few MiB. The replacement pools were 2 MiB each: the two successful 2 MiB allocations and maps at the crash tick (allocation history events 24971–24974). No 4 MiB block fit, so the base was 0 and the write landed at 0x3FC000.

The same truncation can hit at any point where the largest free range crosses a 4 GiB boundary, so it plausibly explains other intermittent crashes at high eye widths.

## Fix (no emulator rebuild): a game patch, version 1.1
- **Files:** `patches/FarpointFixes/Farpoint.xml` and `files.json`, which go in `pc-vr/user/patches/FarpointFixes/`. The emulator auto-loads them for CUSA04508.
- **What it does:** it rewrites the pool-size calculation in place (eboot+0x4D4E41 to 0x4D4E5E, 30 bytes, same registers):
  ```
  or     edx, -1          ; rdx = 0xFFFFFFFF (the original code zeroes rdx right after)
  cmp    rbx, rdx
  cmova  rbx, rdx         ; cap the request below 4 GiB
  and    bx, 0xC000       ; 16 KiB rounding, as the original and rbx, -0x4000
  cmp    rbx, r12
  cmovae r12, rbx         ; at least 256 MiB (r12 = 0x10000000), as before
  cmp    rax, r12
  cmovbe r12, rax         ; at most the full 64-bit budget (no truncation)
  nop
  ```
  The bytes at 0x008D4E41 are `83CAFF4839D3480F47DA6681E300C04C39E34C0F43E34C39E04C0F46E090`.
- **How to tell it loaded:** shad_log.txt contains `Applied patch: GPU pool sizing for extra direct memory (crash fix) 1.1`.

### Why not just remove the truncation (version 1.0)
- **What 1.0 did:** it only replaced the `and eax` with a NOP.
- **What went wrong:** at startup the game asks for one pool "as large as the budget" (memory type 0). Unpatched, the truncation happens to make that pool 1.17 GiB (budget 0x2_4950_0000 became 0x4950_0000). That leaves about 8 GiB for the 256 MiB Garlic pools that the port's higher resolution needs later.
- **The result:** with the full budget, that startup pool took 9.3 GiB (0x249500000). The next 256 MiB Garlic pool failed at the game logo with `LowLevelFatalError … PS4Memory.cpp:272 Failed to allocate direct memory, error = 0x80020023, Size = 268435456, MemoryType = Garlic`.
- **What 1.1 changes:** it caps every pool below 4 GiB, so the startup pool is about 4 GiB. That leaves over 5 GiB for Garlic pools; the first session peaked at 11 × 256 MiB = 2.75 GiB.

## Alternatives for the port
- **Ship this patch** with the launcher. It's a small, targeted change.
- **Or fix it in the emulator** for any title that assumes console-sized free ranges. When `extra_dmem_in_mbytes` > 0, clamp the size returned by `sceKernelAvailableDirectMemorySize` to below 4 GiB, keeping the same start address and returning a smaller size (still a valid sub-range). This gives the same pool sizes as patch 1.1. For example, in `src/core/libraries/kernel/memory.cpp`, after `DirectQueryAvailable`:
  ```cpp
  if (EmulatorSettings.GetExtraDmemInMBytes() > 0) {
      size = std::min<u64>(size, 0x100000000ULL - 16_KB);
  }
  ```
- **Logging:** it would help to log the returned start, size and status of `sceKernelAvailableDirectMemorySize` (currently only the arguments are logged).

## Evidence
- **This session's logs:** `pc-vr/user/log/` from 3 Dec 2026, 20:28–20:36:
  - shad_log.txt: fault report from line 6887
  - fault-context-6828-25672-30477578.txt
  - allocation-history-6828-30477671.txt
- **The address trace:** the user's static analysis of the eboot (F:\Farpoint\Farpoint-PC-VR-Crash-Investigation.md) traced the address back to the allocator.
- **The root cause:** the truncation at eboot+0x4D4E53 and the budget writes at +0x4FE1EE / +0x4FE5F3 were confirmed by disassembling the unpacked eboot segments.
