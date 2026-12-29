# GPU GS backend plan (DMC1, target: 60 fps at up to 4K)

Status: planned, not started. CPU backend (gs_cpu_backend.cpp) is the reference and fallback.

## API and threading
- OpenGL 4.5 core, not Vulkan.
  - raylib already owns a GLFW/GL context.
  - The final frame can be handed to raylib as a GL texture with no copy.
- The backend runs on its own GS thread, using a hidden GLFW window whose context is shared with raylib's.
  - Create it on the main thread right after InitWindow (ps2_runtime.cpp ~973/981).
- If GL 4.5 is unavailable, fall back to GSCpuBackend.
- Selection: PS2X_GS_BACKEND=cpu|gpu|both. "both" diffs the GPU output against the CPU backend.

## Interface
- Implement GSRasterBackend (include/runtime/gs/gs_backend.h).
- The frontend needs no changes.
- Backend is created in ps2_runtime.cpp ~2642.
- Move SetAsync and SetDisplayRegisters to the base class.

## Fixes to preserve
- kColorEps: interpolate colour/fog in 0..255, then floor(v + 1/64).
- clampDepthForPsm: Z16 is clamped to 0xFFFF, Z24 to 0xFFFFFF.
- Letterbox strip cache from PresentFromLocalMemory.
- CLUT block-overlap test (LoadClutNow).
  - DMC1 keeps its CLUTs below the 224-line Z16S buffer.

## Core design
- **VRAM:** m_vram (CPU) stays authoritative. Per-256-byte-block dirty bitmaps (gpuDirty, cpuDirty).
  - Write a target back only on: local->host transfer, ReadVram/Snapshot, a CLUT overlap, or a format-reinterpreting texture read.
- **Render targets:** keyed by (FBP, FBW, PSM class), stored as RGBA8UI and scaled.
  - Depth: hardware depth for Z16S first; R32UI later for Z32.
- **Texture cache:**
  - Render-to-texture lookup first (same format, or alpha-as-index for T8H/T4HL/T4HH).
  - Then memory textures, decoded on the GPU from a 4 MB VRAM mirror SSBO.
  - Indexed textures stay as indices; palettes go in a per-frame ring.
- **Batching:** append primitives to a persistent-mapped VBO. Flush on a state, target or texture change, or a hazard.
  - Use glTextureBarrier when a draw reads from its own target.
- **Fragment shader:**
  - Integer GS pipeline: TFX/TCC/TEXA, wrap/region, manual bilinear, CLUT lookup.
  - Fog; alpha test (non-KEEP AFAIL as a two-pass split); DATE.
  - Blend ((A-B)*C>>7)+D: fixed-function fast paths, otherwise fragment-shader interlock or barriers.
  - PABE, FBA, COLCLAMP, FBMSK. Z test where greater is nearer.
- **Upscale:** PS2X_GPU_SCALE=1..6 (6 is about 4K). PS2X_GPU_ROUND_SPRITE for post-effect quads.

## Milestones (check each with screenshots: title, office intro, Mission 1 castle)
| M | Scope |
|---|---|
| M0 | Shared GL context; wrapper delegating to the CPU backend; zero-copy present. |
| M1 | Untextured triangles and sprites into targets; Z16S depth; clears; scissor; per-frame writeback. |
| M2 | VRAM mirror, GPU decode CT32/24/16/T8/T4, CLUT ring, TFX/TEXA, wrap, bilinear, alpha test KEEP. |
| M3 | Full blend, PABE/FBA/COLCLAMP, fog, AFAIL, FBMSK, DATE. |
| M4 | Render-to-texture plus feedback; GPU local->local transfers; on-demand writeback only. |
| M5 | GPU presentation: CRT1/CRT2 merge, FBP 0/56 fields, letterbox strip cache. |
| M6 | Upscaling 1-6x; Z24/Z32 via R32UI; 4K at 60 fps. |
| M7 | Dithering, shader warm-up; make gpu the default. |

## DMC1 risks
- CLUTs sit in the Z page tail: size Z targets by the drawn Y extent.
- Alpha >= 0x80 precision: use integer outputs plus kColorEps.
- Post effects reading the frame buffer in another PSM: log with PS2X_GPU_LOG_RTT.
- Half-pixel seams when upscaled.
- Field/letterbox alternation.
- Host->local FMV/font uploads into live targets.
- About 20k Submit calls per frame.
- Interlock support differs by driver.
