# Devil May Cry (PS2) – Static Recompilation

Native Windows build of *Devil May Cry* (USA, SLUS-20216 v1.10), produced by statically
recompiling the original EE program with [PS2Recomp](https://github.com/ran-j/PS2Recomp).
You must supply your own disc image; no game data is included.

## Build
```
bash tools/build_all.sh "<path to>/SLUS-20216 (1.10).iso"
```
Steps: ISO extract → `ps2_analyzer` → `ps2_recomp` (≈10k C++ files in `recomp/gen`) → MSVC build of
`build/Release/dmc1_recomp.exe` (runtime + generated code + `game/` overrides).

## Play
Run `build/Release/dmc1_recomp.exe` with no arguments: the launcher opens (pick the ISO once; it is unpacked into `game/` next to the program). `dmc1_recomp.exe <SLUS_202.16>` boots an ELF directly.

| Option | Implementation |
|---|---|
| Aspect 4:3 / 16:9 | `game/dmc1_override.cpp` wraps `sceVu0ViewScreenMatrix` (0x103328), scales horizontal projection by 3/4 (Hor+), presenter outputs 16:9 |
| Resolution up to 3840×2160 | `PS2Runtime::setOutputResolution`, fullscreen = borderless |
| Smooth edges | Internal scale × 1.5 (4K: 8x → 12x), FXAA at that size, then an exact area average down to the display (`present.fx`). A PS2 field has 224 lines, so 8x alone has fewer lines than a 4K display. No FXAA during movies; off at the original resolution |
| Sharpen the picture | Contrast-adaptive sharpening after that average (`present.fx`), not on movies. `shaders/present.fs` does the same for the OpenGL path |
| SeedVR2 movies | `tools/upscale_videos.py` (SeedVR2 on CUDA, then H.264 x264 slow/CRF 18 as in FearEffectRe) → `mods/movies/movies.pack`, all movies in one file (`game/movie_pack.h`; a single `<NAME>.mp4` next to it goes first, `--pack` and `--extract` move them in and out). 12 videos for the disc's 21 movies: five have the picture of another one, and the four with Dante's other costume are only made with `--costumes`; decoded with Direct3D 11 by `game/dmc1_movie_player.cpp`; each picture takes the place of the disc's picture with the same number (`game/dmc1_movies.cpp`, `third_party/pcsx2/host/gs_movie.cpp`) |
| Sharper textures | made ahead by `tools/make_textures.py` (launcher: *Build sharper textures…*) → `textures/`; shown by `third_party/pcsx2/host/gs_hd_textures.cpp`, which makes missing ones while playing |
| Repainted HD Collection textures | made ahead by `tools/hd_textures.py` → `textures_hd/`, looked up before `textures/` (see below) |
| Infinite health | wraps `Life_down_set` (0x1B6F10) and restores player life (`+0x10A6`) |
| Fog | `ThinFog` in `third_party/pcsx2/host/gs_dmc1.cpp`: how much of the fog value of every vertex stays (100, 50 or 0 %). The HD Collection has none in Dante's office and about half at the castle gate and on characters in the last fight |
| Motion blur, room change | `third_party/pcsx2/host/gs_dmc1.cpp`: the game mixes 25 % of the previous field into each new one, half a line apart; at 4K that half line would be a second outline, so `AlignTrail` and `FitTrail_DevilMayCry` (called in `GSRendererHW.cpp`) put it exactly in place. Scenes with a heavy blur (share 56) draw the finished picture back through a rippling mesh from page 160; that mesh says nothing about where the scene was drawn. Copies that are moved or enlarged, such as the red zoom at doors, are left alone. `DMC1_FIELD_BLEND=1`: the original, unaligned mix; `0`: no everyday trail; `DMC1_BLEND_TRACE=1` lists the draws |
| Experience (red orbs) ×1–×10 | `dmc1_orb_multiplier.cpp`: multiplies every gain of the orb counter (0x754624) and the mission bonus; ranks still use the orbs really collected |

## Making the textures
*Build sharper textures…* in the launcher does the first of the two steps below by itself: `ai/build_textures.ps1` puts a portable Python,
PyTorch and the network in `ai/textures` next to the program, then runs `tools/make_textures.py` under the memory limit of
`tools/memory_guard.py`. Groups that do not fit in the card's memory are split; a texture that does not fit even alone is left to
the game.

*Download best textures…* runs `ai/download_textures.ps1` instead: one zip from Google Drive with `textures/*.htx`, where the repainted
textures take the place of the PS2's of the same name. For a new pack, change the id, size and SHA-256 at the top of that script.

By hand it needs an NVIDIA graphics card too. In `tools`: `pip install -r requirements.txt`, and the network
[4xNomos8kHAT-L_otf](https://github.com/Phhofm/models) in `tools/models`.
```
python tools/make_textures.py     # every texture, from the disc
python tools/hd_textures.py       # optional, afterwards: those Capcom repainted, from your own HD Collection (Steam)
```
Most textures of the HD Collection are the PS2's, enlarged and sharpened automatically; the ones that were really repainted and
look better are listed in `tools/hd_textures.txt`. They get the PS2's colours and transparency. Then tick
*Use repainted HD Collection textures* in the launcher. The results contain Capcom's artwork: do not share them.

*Download 4K movies…* runs `ai/download_movies.ps1`: `movies.pack` itself, from Google Drive. For a new pack, change the id, size and
SHA-256 at the top of that script.

## Runtime changes made to PS2Recomp (third_party)
- MSVC fixes (`__attribute__` → `__forceinline`) in GS backend.
- `setOutputResolution`, display aspect, host frame provider, GPU post shader in `ps2_runtime.cpp`.
- `ps2_stubs::setCdStreamHook` in `CD.cpp` for HD movie switching.
