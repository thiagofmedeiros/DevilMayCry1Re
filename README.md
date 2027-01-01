# Devil May Cry – Native PC Recompilation

**The original 2001 PlayStation 2 game, running as a real Windows program: 4K, true widescreen, sharp textures.**

This is not an emulator with a game inside it, and not a remake. The PS2 game's own code has been translated into
a PC program, so Dante moves, fights and controls as he did in 2001. The picture is what changed.

![Dante before the Phantom fight: PlayStation 2 and this version](docs/images/dante.jpg)

> You need your own disc image of *Devil May Cry* (USA, SLUS-20216 v1.10). No game data is included.

---

## What you get

- 🖥️ **Up to 4K**, drawn at that resolution instead of stretched up to it.
- 📺 **Real 16:9.** You see more of the scene at the sides. Nothing is stretched, zoomed or cut off.
- 🎨 **Sharper textures.** Walls, characters, menus and the health bar are redrawn at 4 times their resolution.
- ✨ **Smooth edges.** Anti-aliasing takes the stepped "stairs" off slanted lines.
- 🌫️ **Fog your way:** the PS2's haze, half of it, or none for deep blacks.
- 🖌️ **The best of the HD Collection's art, if you own it.** Capcom repainted some textures, such as Dante's face, hair,
  coat and weapons. Make them once from your copy, and one tick brings in the 40 that really look better, in the PS2's colors.
- 💬 **Complete English subtitles.** The US disc leaves many cutscene lines blank. They are filled in here, in clean
  letters at your screen's resolution.
- 🎬 **Skip any movie** with Start.
- ⚙️ **A simple launcher** for every setting. No config files to edit.

---

## See the difference

### More of the scene, not a bigger picture
The same moment in all three. The PS2 shows a 4:3 picture with black bars. The HD Collection is wider but keeps the bars.
Here the whole screen is filled: look at the lamp at the top and the floor at the bottom.

![Two cutscene moments: PlayStation 2, HD Collection and this version](docs/images/cutscene.jpg)

During play, you see what the 4:3 picture had no room for:

![The castle hall in 4:3 and in 16:9](docs/images/widescreen.jpg)

### Sharper textures
A close look at the stairs in the castle hall. It is the original texture, redrawn at 4 times its resolution:

![Carved stairs, before and after](docs/images/textures.jpg)

### Capcom's repainted textures, only where they are better
Most of the HD Collection's textures are the PS2's, enlarged automatically, and the sharper ones above look better. But a few were
really repainted. We compared about 2,000 textures and kept the 40 that win. They are also raised to 4 times the PS2's resolution and
matched to its colors. Look at the skull on Dante's sword and the shine on the collar of his coat:

![The skull on Dante's sword and his collar: PlayStation 2, sharper textures, and with the repainted textures on](docs/images/repainted.jpg)

Also included: the shotgun and the handguns, the clothes and hair of some other characters, and parts of Dante's office, such as the
speakers, the dartboard and the numbers on the pool balls.

This option is off at first. The textures are made on your PC, with an NVIDIA graphics card, from your own HD Collection (Steam). They are
not part of this project: the [technical notes](docs/TECHNICAL.md#making-the-textures) show how.

### Clean edges and fine detail
The wall of Dante's office, enlarged. The PS2 game covers this room in a light haze. The HD Collection removed it, and here you can too,
with **Fog: None**. **Smooth edges** takes the steps off every outline. The speaker is the repainted one; the plaster keeps the
grain that the repainted plaster lost:

![Part of Dante's office: PlayStation 2, HD Collection and this version](docs/images/detail.jpg)

### Menus and health bar
![Item icons and health bar, before and after](docs/images/menu.jpg)

### Subtitles at your screen's resolution
![The same line in the HD Collection and in this version](docs/images/subtitles.jpg)

<sub>"PlayStation 2" pictures: this program set to the PS2's resolution, shape and textures. "HD Collection" pictures: taken from
the PC version running at 4K, at the same moments to within about a tenth of a second. "This version": 4K, 16:9, sharper textures;
the pictures of Dante's close-up, the cutscenes, the office and the subtitles also have smooth edges, *Fog: None* and the repainted
HD Collection textures on.
All pictures are reduced in size or cropped to fit this page.</sub>

---

## How it compares

| | PS2 original | HD Collection | This version |
|---|---|---|---|
| **Based on** | – | A port | The PS2 game's own code |
| **Resolution** | 512 × 448 | PC: up to 3840 × 2160. PS4 and Xbox One: 1920 × 1080. PS3 and Xbox 360: 1280 × 720 | Up to 3840 × 2160 |
| **Edges** | Stepped | Smooth | Smooth: drawn larger than the screen, then averaged. Or stepped, as on the PS2 |
| **Shape of the picture** | 4:3 | 16:9 | 16:9 or 4:3, your choice |
| **Cutscenes** | Black bars above and below | Wide, but still with black bars above and below | Wide, and the bars are filled with more of the scene |
| **Menus** | 4:3 | 4:3 | 4:3, with bars at the sides |
| **Textures** | Original | 2× resolution: a few repainted, such as Dante and parts of his office, most enlarged and sharpened automatically | 4× resolution, made from the originals; optionally 40 repainted ones from your HD Collection. Or unchanged |
| **Movies** | 4:3 | About 7 % too wide | Correct proportions; optional AI 4K |
| **Fog** | Original | Less: none in Dante's office, about half in other places we measured | Original, half or none, your choice |
| **Motion blur** | Yes: a light trail behind everything that moves, stronger on hits and in some cutscenes | Missing | Yes, lined up to the pixel so that still scenes stay sharp |
| **Leaving a room** | The picture zooms into a red blur | A coarser version | As on the PS2 |
| **Underwater and mirror world** | Blurred and rippling | A simple wave, without the blur | As on the PS2 |
| **Subtitles** | Many lines blank (US disc) | Complete | Complete, at screen resolution |
| **Text at doors and items** | Slow typing | Slow typing | Fast |
| **Dante's guns with a far camera** | Can be silent | Not compared | Always audible |

*The HD Collection column comes from our own comparison with its movie files, the PC version running at 4K and recorded footage, plus reviews and
player reports ([PC Gamer](https://www.pcgamer.com/devil-may-cry-hd-collection-is-a-cheap-feeling-port-so-maybe-play-bayonetta-instead),
[Steam forum](https://steamcommunity.com/app/631510/discussions/)).*

### When the HD Collection is the better choice
It also includes *Devil May Cry 2* and *3*, lets you remap the controls, needs no disc image, and is an official
product with support. If you own it, this version can use its best textures too. This project is for people who want the first game as it was, only sharper and wider.

---

## Getting started

1. Run **`dmc1_recomp.exe`**. The launcher opens.
2. Press **Browse…** and choose your disc image (`.iso`). It is unpacked once, next to the program.
3. Choose your resolution, and tick **Fullscreen** and **Widescreen (16:9)** if you want them.
4. Press **Play**.

There is no ready-made download: you build the program yourself. See the [technical notes](docs/TECHNICAL.md).

### Launcher options

| Option | What it does |
|---|---|
| **Resolution** | Original, 720p, 1080p, 1440p or 4K |
| **Widescreen (16:9)** | Shows more at the sides. Off = the original 4:3 |
| **Smooth edges (anti-aliasing)** | Takes the steps off slanted lines. On at first; turn it off if your graphics card cannot keep 60 frames per second |
| **Sharpen the picture** | Makes the final picture a little crisper |
| **Sharper textures and health bar** | 4× textures. Off = the PS2 textures. For the best ones, press *Download best textures…* or *Build sharper textures…* first: [see below](#the-best-textures-build-them-once) |
| **Download best textures…** | Downloads all the 4× textures already made, with the repainted ones included (3.7 GB). Works with any graphics card |
| **Build sharper textures…** | Makes all the 4× textures ahead of time with a large AI model. Needs an NVIDIA graphics card |
| **Use repainted HD Collection textures** | Uses the textures Capcom repainted, such as Dante's face, hair, coat and weapons, in the PS2's colors. Needs *Sharper textures*. You make them once from your own HD Collection (Steam): see the [technical notes](docs/TECHNICAL.md#making-the-textures) |
| **Fog** | *Original*: the PS2's haze. *Less*: half of it, so enemies are easier to see in dark rooms such as the last fight. *None*: the deepest blacks |
| **Movies** | The original movies, or AI-enlarged 4K ones: press *Download 4K movies…* first |
| **Download 4K movies…** | Downloads the 4K movies already made (2.5 GB). You can stop it and continue later |
| **Infinite health** | Enemies no longer hurt Dante |
| **Experience (red orbs)** | ×1 to ×10 orbs. Mission ranks still count the orbs you really collected |

### The best textures: build them once

**The quick way:** press **Download best textures…** in the launcher. It gets them already made (3.7 GB, and about 7.5 GB of free disk
space while it unpacks), checks them and puts them in the `textures` folder. You can stop it and continue later. They include the
repainted HD Collection textures, so you can leave that option off. The rest of this section is about making them yourself.

With *Sharper textures* on, the game gets its 4× textures in two ways:

| | While you play | Built ahead of time |
|---|---|---|
| **Made by** | A small AI model, on any graphics card that runs the game | A large AI model, on an NVIDIA graphics card |
| **Quality** | Good | Best: this is what the pictures on this page show |
| **What you do** | Nothing | Press **Build sharper textures…** once |

To build them:

1. Choose your disc image in the launcher.
2. Press **Build sharper textures…** and confirm. If the disc was not unpacked yet, that is done first.
3. A window opens and shows the progress. The first time, it downloads what it needs (about 2.5 GB).
4. When it says the textures are ready, tick **Sharper textures and health bar** and press **Play**.

**Good to know**
- **Time:** about 40 minutes on an RTX 3090 (24 GB). Slower cards take longer and have not been tested.
- **Memory:** close the game and other large programs first. About 12 GB must be free; if not, it stops instead of slowing down your PC.
- **Disk space:** about 4 GB for the textures, and about 4 GB for the tools.
- **You can stop at any time** by closing the window. Press the button again to continue; finished textures are kept.
- **Nothing is installed on your system.** The tools go into the `ai\textures` folder next to the program. You can delete that folder
  when the textures are done.
- **A few effects are only found while playing**, so the game makes those itself. Press the button again after playing, and they
  are built with the large model too.
- **Do not share the `textures` folder:** it is made from Capcom's artwork.

**Want it exactly like 2001?** Choose the original resolution and fog, turn off everything else under *Picture*, and leave the cheats off.

---

## Controls

Any standard gamepad works. These are the game's default (Type A) controls:

| Action | PlayStation | Xbox | Keyboard |
|---|---|---|---|
| Move | Left stick | Left stick | W A S D |
| Sword | ○ | B | C |
| Guns / confirm | □ | X | Z |
| Confirm / examine | ✕ | A | X |
| Jump / cancel | △ | Y | V |
| Aim (lock on) | R1 | RB | E |
| Devil Trigger | L1 | LB | Q |
| Show map | L2 | LT | 1 |
| Menu / skip movie | Start | Menu | Enter |
| Options | Select | View | Right Shift |
| Menu cursor | D-pad | D-pad | Arrow keys |

---

## Good to know

- **Work in progress.** Many rooms, all major bosses and all 21 movies have been tested, but the game has not yet been played
  from beginning to end in one go. Keep more than one save.
- **No controller vibration yet**, and the PC buttons cannot be remapped. The game's own Type A / Type B choice works.
- **Only the US disc** (SLUS-20216 v1.10) is supported.
- **Hardware:** tested at 4K and 60 fps on a Core i9-9900K with a GeForce RTX 3090. Slower PCs have not been measured;
  if yours struggles, lower the resolution first.
- **4K movies are optional:** download them in the launcher, or make them yourself (about 15 hours on an RTX 3090).
  With Dante's other costume, four scenes show the original movies.
- **Your saves** are in the `game/mc0` folder next to the program. Copy it to back them up.

---

## FAQ

**Is this an emulator?**
No. The game's code runs as a native program. Its graphics part is built on the PCSX2 project's excellent graphics engine,
included in the same program.

**Does it change the difficulty or the combat?**
No, unless you turn on one of the two cheats.

**Why do the menus have bars at the sides?**
They were drawn for 4:3 screens. Stretching or cutting them would look worse.

---

## Thanks

- [PS2Recomp](https://github.com/ran-j/PS2Recomp), which makes the translation possible
- [PCSX2](https://github.com/PCSX2/pcsx2), for its graphics engine
- [SeedVR2](https://github.com/ByteDance-Seed/SeedVR), for the optional 4K movies

*Devil May Cry is a trademark of Capcom. This is an unofficial fan project, not connected with or approved by Capcom.
Please own the game you play.*
