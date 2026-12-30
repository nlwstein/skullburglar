# Skullburglar

> "Bitch took my skull."

### ⬇️ **[Download Skullburglar at skullburglar.stz.sh](https://skullburglar.stz.sh)**

Ready-to-play builds for Windows, macOS (Apple silicon), Linux and the Steam Deck. The launcher sets the game up
from your own disc and updates itself. You don't need to build anything from this repository to play.

> **New in 1.0: a new renderer.** The game's 3D world is now drawn by a renderer written from scratch for this port.
> It runs **2.3-3.3x the frame rate on Intel laptop graphics** (ThinkPad T480: 27 to 91 fps in mission 7) and **up to
> 1.9x on the Steam Deck**, with stutter frames all but gone, while looking like the original. [Details and
> numbers](#new-renderer-vs-the-pre-10-renderer).

A native PC, Mac and Steam Deck port of the 2009 Xbox 360 game *50 Cent: Blood on the Sand*, built by statically
recompiling the game's executable with the [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk).

| | |
|---|---|
| ![50 Cent watches an explosion at the canyon landing site](docs/screenshots/explosion.jpg) | ![Firing a minigun from a helicopter at another helicopter in the canyon](docs/screenshots/helicopter.jpg) |
| ![A firefight in the covered market](docs/screenshots/market.jpg) | ![The palace hall, lit through a honeycomb window](docs/screenshots/palace.jpg) |

<sub>Version 1.28.1 on a Mac, rendered at 4K with the highest graphics settings and scaled down to 1080p.</sub>

**You need your own copy of the game.** Neither the downloads nor this repository contain any game data, game code
or recompiled output. To play, get the launcher from [the download page](https://skullburglar.stz.sh). To build from
source, see [BUILDING.md](BUILDING.md).

> **This is an AI-generated project.** Nearly all of the code, reverse engineering and documentation here was written
> by an AI coding agent, directed and play-tested by a human maintainer. It is not a weekend recompile thrown over the
> wall: it is supported and improved over time, and **every issue report is investigated and resolved.** If something
> is wrong, [open an issue](#reporting-problems).

## What makes it different

A recompiler gets the game's CPU code running. Everything a player actually notices beyond that has to be built on top,
and that is where most of the work in this port has gone.

- **A new renderer (1.0).** The recompiled game still runs the show: it decides what is in the scene, where the
  camera is and how everything moves. The new renderer reads that scene straight from the game's memory every frame
  (meshes, materials, lights, skinned characters, particles, trees and the game's own post-processing) and draws it
  the way a modern PC engine would, instead of replaying the Xbox 360's draw calls one at a time. The game's original
  renderer then draws only the HUD and menus on top. Every mission is checked shot by shot against the pre-1.0
  renderer's picture with an image-difference metric (NVIDIA's FLIP). On a ThinkPad T480's Intel UHD 620 it runs
  mission 1 at 105 fps where the pre-1.0 renderer manages 46, and frames slower than 33 ms (visible stutter) drop
  from 50-1,170 a minute to 0-2. The new renderer is in `n1/` (Rust and Vulkan). If it doesn't work on your graphics card,
  the launcher's **Renderer** setting still offers "Pre-1.0 renderer (deprecated)"; please also
  [open an issue](#reporting-problems).
- **A native renderer (pre-1.0, still drawing the HUD and menus).** Recompiled ports normally keep emulating the Xbox
  360's GPU: its command stream, its EDRAM render-target memory and its shader microcode, translated on the fly every
  frame. That is where emulators spend most of their time, and recompiling the CPU code does nothing about it.
  Skullburglar instead takes the game's Direct3D calls and renders them directly with Vulkan, like a PC port would. On
  an RTX 3090 it runs the same scene at 275 fps where Xenia manages 89 and GPU emulation in this port 108, while keeping
  the GPU a third to a half as busy at 60 fps and using less memory. The emulated GPU is no longer offered in the
  launcher; it stays on the command line (`--gpu_plugin=xenos`) for comparison.
- **Keyboard and mouse, done properly.** Mouse look goes through the engine's own PC mouse input rather than a fake
  analog stick, so there is no stick acceleration curve or turn lag. Vehicles drive on W / S like a PC driving game
  instead of the console's trigger throttle. Menus are point-and-click, including toggles and sliders. Every button prompt in the game (menus, HUD, tutorials, pickups) switches to keyboard and mouse icons for
  your actual key bindings, and back to controller icons the moment you pick up a pad. Keys can be rebound in the
  launcher.
- **PlayStation controllers.** DualShock 4 and DualSense show PlayStation buttons in every prompt (cross, circle,
  Options and so on), switching to Xbox or keyboard icons as soon as you use something else. The launcher's
  "Controller button prompts" setting picks one style instead.
- **Controller feel.** The launcher's Controller section can lower the right stick's dead zone from the game's 20% to
  nothing, turn off the game's stick acceleration (the speed-up while the stick is held over and the easing in), make
  the turning response linear instead of squared, and turn vibration off. All default to the game as shipped. The
  game's own mouse smoothing is off for everyone: it assumes many mouse updates per frame, and with one it made
  each frame's turn wobble.
- **60 fps on the Steam Deck.** The Deck holds the 60 fps cap (about 74 fps uncapped in the benchmark scene below),
  where GPU emulation runs at about 21.
- **High refresh rates (1.9).** The launcher's Frame rate limit offers 90, 120 and 144 fps (and an experimental
  Unlimited). Weapon fire rates and reloads, grenades, explosions, health regeneration and cutscenes were measured to
  play the same as at 60. Vehicles drive slower at higher frame rates, so the game holds 60 fps while you drive and while an AI-driven
  vehicle is in play; a proper fix for vehicles is still to come
  ([#7](https://github.com/nlwstein/skullburglar/issues/7)).
- **Shader precompilation.** On first launch the port compiles the game's shaders for your GPU before the title
  screen, with a progress screen: about 8 s on an RTX 3090, 13 s on the Steam Deck, about 30 s on Apple silicon.
  After that there is no shader-compile stutter in play, and later launches reuse the cache.
- **Mac performance.** A native Apple silicon build (Vulkan through MoltenVK, tuned for Metal). An M2 Pro runs
  gameplay at well over 100 fps uncapped. Xenia has no macOS build at all.
- **Co-op without Xbox Live.** The original game's co-op only works over Xbox Live or system link. Here it works
  three ways, all from the game's own menus:
  - **LAN co-op:** two computers on the same network (any mix of Windows, Linux, the Deck and macOS). One player
    starts a story; the other picks Play Game, then Join COOP, and chooses that game from the list. On by default.
    On Windows the launcher asks for firewall access up front and shows whether LAN games can get through.
  - **Split-screen co-op (experimental):** two players on one screen, split top and bottom. Turn it on in the
    launcher, start a story, and press START on a second controller to join. Each player
    has their own view, HUD, pause menu, loadout, profile and achievements; partners revive each other, either player
    can retry from the last checkpoint, and player 2 can quit without ending player 1's game.
  - **Two windows on one PC (experimental):** the launcher's "Co-op on this PC" opens a second window for player 2,
    with "Co-op controllers" choosing whose pad is whose.

  Split-screen and two-window co-op are experimental only because they've had less play-testing than single-player:
  problems go in [#8](https://github.com/nlwstein/skullburglar/issues/8).
- **Resolution and display options.** Render at the original 720p or at 900p, 1080p, 1440p or 4K, or below 720p for weak
  GPUs (Intel graphics picks a lower scale automatically). VSync, frame-rate cap, fullscreen and windowed, all from
  the launcher.
- **Anti-aliasing and sharpening (new renderer).** The launcher's "Anti-aliasing" setting smooths jagged edges with FXAA or
  SMAA 1x, and "Sharpening" (0 to 1) restores crispness afterwards. Both apply to the 3D scene only (the HUD and text are
  untouched) and cost under a millisecond of GPU time at 720p. Anti-aliasing defaults to SMAA; sharpening is off by default.
- **Ultrawide.** The launcher's "Aspect ratio" setting renders 21:9, 32:9 or the shape of your screen (Automatic)
  instead of a pillarboxed 16:9 picture, showing more at the sides with the original vertical view. Menus and the
  HUD stretch, the story cutscenes (pre-rendered 16:9 videos) keep side bars, and the Music Player's bottom row is
  cut off at wide ratios ([#1](https://github.com/nlwstein/skullburglar/issues/1)).
- **Field of view.** The launcher's "Field of view" slider adds up to 40 degrees to the game's horizontal view (80 degrees as
  shipped); the aiming zoom and scopes widen in the same proportion, and F6 changes it live. It is 0 (as shipped)
  unless you move it. Cutscenes and vehicle cameras keep the original view.

## Status

Version 1.0. The whole story is playable from start to finish on Windows, Linux, the Steam Deck and macOS (Apple
silicon), with the new renderer by default on all four. A
36-minute run through all nine missions on an RTX 3090 held a median of 60 fps in every mission.

## Upcoming major features

Each has a GitHub issue: subscribe to it for progress, or comment there rather than opening a new one.

- **Online co-op** ([#6](https://github.com/nlwstein/skullburglar/issues/6)). Co-op over the internet without a VPN,
  not just on a local network.

## Where your files are, and uninstalling

Skullburglar keeps three things apart: the program, the game files the launcher copies from your disc image (about
6.5 GB), and your saves and settings. Uninstalling the program leaves the other two, so an update or reinstall never costs
you progress.

| | Windows | Mac | Linux and Steam Deck |
|---|---|---|---|
| Game files | `%LOCALAPPDATA%\bots-recomp\game` | `~/Library/Application Support/bots-recomp/game` | `~/.local/share/bots-recomp/game` |
| Saves and settings | `Documents\bots` | `~/.local/share/bots` | `~/.local/share/bots` |
| Logs | `logs` in the install folder | `~/Library/Logs/Skullburglar` | `~/.local/state/bots-recomp/logs` (AppImage), `logs` next to `bots` (tarball) |

[docs/FILES.md](docs/FILES.md) lists every folder (what is in it, how big, whether you can delete it), including the
shader cache, save backups, crash archives, the registry and Start menu entries on Windows, and the iPhone, Apple TV and
Android app folders. It also explains how to move everything to another drive (portable mode), how to back up your saves,
and how to uninstall completely, step by step.

## Reporting problems

Check the [open issues](https://github.com/nlwstein/skullburglar/issues) first: known problems and planned features
are tracked there, and a comment on an existing issue helps more than a duplicate. Otherwise, open an issue and attach **one file**: in the launcher, open **About & logs** and press
**Save a diagnostics file** (it also opens the folder). It holds a summary of your computer and setup (system, CPU, memory,
GPU, display and HDR, game folder and the drive it is on, controllers, and any `BOTS_*` switches you set) and the end of
the newest logs, so we don't have to ask. No game files or saves go in it. Also say what you were doing. If the launcher
doesn't open, attach the newest file from the log folder (`logs` next to the program, or `~/Library/Logs/Skullburglar` on
macOS, `~/.local/state/bots-recomp/logs` for the Linux AppImage). Or run with `--log_file=<path>`; the log's `summary:` and `env:` lines at
the top carry the same facts. On Windows a crash also writes `logs\crash-<pid>.dmp`; attach it if there is one. Every report is read,
reproduced where possible and fixed.

## Compared with emulation

Xenia can run this game too. What a port does differently:

- **No CPU emulation.** The PowerPC code is translated to C++ ahead of time and compiled for the host CPU
  (x86-64 or ARM64), with no JIT at run time.
- **No GPU emulation** (with the native renderer, see above).
- **macOS on Apple silicon.** Xenia has no macOS build.

### Performance

Median fps with the frame cap lifted (the game normally runs at 60), same scene, warm shader caches, game resolution
1280x720 for every renderer.

- **Xenia-canary**: build 02d2cb5, vsync and frame limit off, D3D12. Measured with PresentMon; Xenia presents once
  per game frame.
- **Emulated GPU**: this port with `--gpu_plugin=xenos` (D3D12 on Windows, Vulkan on Linux). It runs the same recompiled
  CPU code as the native renderer, so the gap between those two columns is the renderer alone.
- **Native renderer**: this port's default before 1.0, now "Pre-1.0 renderer (deprecated)". Measured with the game's
  own frame counter. These rows predate the new renderer; its comparison is below.

| Machine | Scene | Xenia-canary | Emulated GPU | Native renderer |
|---|---|---|---|---|
| RTX 3090 / i7-12700K, Windows, 4K output | Mission 6, helicopter | 89 | 108 | **275** |
| RTX 3090 / i7-12700K, Windows, 4K output | Mission 2, Humvee | 113 | 86 | **349** |
| Steam Deck, 1280x720 window | Mission 6, helicopter | – | 20.8 | **74.4** |
| ThinkPad T480 (Intel UHD 620), Windows | Mission 6, helicopter | – | 5.3 | **18.5** |

On the 3090 the native renderer is 3.1x Xenia in both scenes. The emulated-GPU column is slower than Xenia in the
Humvee level; the two use different render-target paths (ours ROV, Xenia's RTV), which we haven't compared yet. Xenia
on the Deck and the T480 hasn't been measured yet. The native renderer's "auto" render resolution picks 2/3 scale on
the T480, which gives 34.5 fps; the table uses full scale so the columns match.

### New renderer vs the pre-1.0 renderer

Same build (both renderers ship in it), same scenes, runs alternated between the two renderers, two runs each, 60 s
in play per chapter. 1280x720 output (1280x800 window on the Deck), default render resolution (Automatic: 67% on
Intel graphics), vsync and frame cap off, warm caches. Median fps (low: 10th percentile).

| Machine | Scene | Pre-1.0 renderer | New renderer | Speed-up |
|---|---|---|---|---|
| ThinkPad T480 (Intel UHD 620, i7-8550U), Windows | Mission 1 | 46 (low 37) | **105** (low 83-87) | **2.3x** |
| ThinkPad T480 (Intel UHD 620, i7-8550U), Windows | Mission 6, helicopter | 40 (low 29) | **91-95** (low 67-69) | **2.3x** |
| ThinkPad T480 (Intel UHD 620, i7-8550U), Windows | Mission 7 | 27 (low 21) | **91** (low 74-77) | **3.3x** |
| Steam Deck | Mission 1 | 118 (low 105-111) | **133** (low 125) | 1.1x |
| Steam Deck | Mission 6, helicopter | 95 (low 69) | **125-133** (low 91) | 1.3-1.4x |
| Steam Deck | Mission 7 | 67 (low 57-59) | **125** (low 111) | **1.9x** |

Frames slower than 33 ms in each 60 s sample: on the T480 50-1,170 with the pre-1.0 renderer and 0-2 with the new
one; on the Deck up to 8 and 0. Frames slower than 50 ms: up to 96 and none. The gain is largest where the old
renderer was GPU-bound (Intel graphics, the busier missions); where the game's own CPU work sets the pace it is
smaller.

### Load at 60 fps

RTX 3090 / i7-12700K (20 logical CPUs), Windows, 4K output, 30 s in gameplay at the 60 fps cap. CPU is process CPU
time over wall time, in cores. GPU is the whole-GPU utilisation median.

| Scene | Renderer | CPU (cores) | Busiest threads | GPU | Memory (working set) |
|---|---|---|---|---|---|
| Mission 6, helicopter | Emulated GPU | 2.45 | 99% / 98% / 21% | 61% | 1.9 GB |
| Mission 6, helicopter | Native renderer | 2.39 | 99% / 98% / 16% | **27%** | **1.4 GB** |
| Mission 2, Humvee | Emulated GPU | 2.53 | 99% / 98% / 33% | 74% | 1.5 GB |
| Mission 2, Humvee | Native renderer | 2.33 | 99% / 98% / 15% | **40%** | **1.2 GB** |

The CPU load is the same with either renderer. Two game threads spin at a full core each whatever the frame rate.
That is the game's own busy-waiting, which a recompiled port keeps. At the same frame rate the native renderer keeps
the GPU a third to a half as busy as GPU emulation does (at this light load the GPU's clocks vary between runs, so
treat the GPU column as approximate), with a smaller working set.

Xenia-canary could not be held to 60 fps on this machine: neither its `vsync` nor its `framerate_limit` setting
capped presentation (it kept presenting at its uncapped rate). Uncapped, in the same scenes, it used 3.0-3.1 cores
(two threads at a full core, a third at 56-72%) and 90-100% of the GPU.

### First launch

Longest wait for the shader precompile before the title screen on a first launch: RTX 3090 7.7 s, Steam Deck 13.4 s,
Mac mini M4 30.6 s, Apple M2 Pro 34 s. Shaders the shipped list doesn't cover compile in the background during play.

The new renderer also prepares the game's meshes, textures and its own shaders for your machine on its first launch,
which takes a few minutes (about 4 on an Apple M2 Pro or a ThinkPad T480). A "Preparing the renderer" screen shows the
progress and the game starts when it is done. Later launches reuse what it prepared; an update that changes the
renderer's shaders prepares them again.

## How it works

ReXGlue translates the game's PowerPC executable (`default.xex`) into C++ at build time and links it
against a runtime that stands in for the Xbox 360 kernel, GPU and audio. This repository holds what
sits around that translation:

- `bots_manifest.toml`, `config/`: recompiler configuration (function boundaries, jump tables, hooks).
- `n1/`: the new renderer (Rust, Vulkan through `ash`): reads the game's packages, takes the live scene from the
  game's memory each frame and draws it. Built by CMake through cargo (BUILDING.md).
- `src/`: the host app, the native renderer (`src/gfx`), the feed that hands the scene to `n1` (`src/scene_feed.cpp`,
  `src/hybrid.cpp`), keyboard and mouse, the launcher, crash reporting, and
  hooks into game functions.
- `patches/rexglue-sdk/`: fixes and features applied on top of the pinned SDK release.
- `tools/`: analysis scripts (disassembly, cross-references, UE3 package and script tools) and build helpers.

## Not affiliated

This is an unofficial fan project. It is not affiliated with or endorsed by 50 Cent, the game's
developer or publisher, or Microsoft. All trademarks belong to their owners.

## License

[BSD 3-Clause](LICENSE). Contributions: see [CONTRIBUTING.md](CONTRIBUTING.md).

<sub>Skullburglar is free and will stay open source. If you'd like to say thanks for the work on it, you can
[leave a tip on Ko-fi](https://ko-fi.com/nlwstein) or [sponsor me on GitHub](https://github.com/sponsors/nlwstein).
It's never needed to play, and nothing is held back for supporters.</sub>
