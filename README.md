# DXUP

[![Downloads](https://img.shields.io/github/downloads/Oblivionevil/DXUP/total)](https://github.com/Oblivionevil/DXUP/releases)

> **Note: this project was written by an AI.** The code, the tests and the
> documentation were written by Anthropic's Claude (Claude Code). The
> maintainer directs the work and tests it in games.

DXUP runs Direct3D 7, 8, 9, 10 and 11 games on Direct3D 12 on Windows. It
replaces the game's Direct3D DLLs with its own, which translate every call to
Direct3D 12.

| API | DLLs next to the game | |
|---|---|---|
| DirectDraw 7 / Direct3D 7 | `ddraw.dll`, `d3d11.dll`, `dxgi.dll` | 32-bit |
| Direct3D 8 | `d3d8.dll`, `d3d11.dll`, `dxgi.dll` | 32-bit |
| Direct3D 9 | `d3d9.dll`, `d3d11.dll`, `dxgi.dll` | 32- and 64-bit |
| Direct3D 10 / 11 | `d3d11.dll`, `dxgi.dll` | 32- and 64-bit |

Besides running the game on Direct3D 12, DXUP can override some of the
game's settings per game, like a driver control panel: anisotropic filtering,
mipmap LOD bias, forced multisampling (MSAA) and supersampling (SGSSAA),
VSync, pre-rendered frames, and rendering at a lower resolution with
DXUP's own upscaling.

## Installation

Download a release from the [Releases](../../releases) page.

- **Setup (`DXUP-Setup-<version>.exe`):** installs DXUP Manager to
  `C:\Program Files\DXUP`. The manager finds Steam and Battle.net games
  (or any `.exe` you pick), copies the right DLLs into each game folder
  (32- or 64-bit, by the game's executable) and keeps the per-game settings.
  Running a newer setup updates every game's copy.
- **Portable (`DXUP-<version>-portable.zip`):** copy the DLLs of the game's
  API and bitness (`x64` or `x86`, see the table above) next to the game's
  executable. Delete them again to go back to Windows' own Direct3D.

Requirements: 64-bit Windows 10 or 11, and a GPU with a Direct3D 12 driver.
The setup and the manager need .NET Framework 4.8.1. The setup is not
signed, so Windows SmartScreen may ask for confirmation.

## Settings

The manager writes each game's settings to `C:\Program Files\DXUP\games.cfg`.
Its **Global settings** (a `[global]` block there) apply to every game below the
game's own, and **Reset all** puts a game back to the global settings (or the
global ones back to DXUP's defaults).
Without the manager, put a `dxup.conf` next to the DLLs (it takes precedence
over `games.cfg`). The environment variable `DXUP_CONFIG_FILE` can name a
`dxup.conf` anywhere else, which then takes precedence over both;
`DXUP_CONFIG` holds settings itself, separated by `;` (for example
`DXUP_CONFIG=d3d11.samplerAnisotropy = 16`), and comes over all of them. The manager
offers these per game, and under
**Direct3D 7-9** and **Advanced** the rarer ones (shader float rules, NaN
depth, threads, barriers, the GPU identity). One `key = value` per line, `#`
starts a comment:

```ini
d3d11.samplerAnisotropy = 16   # force anisotropic filtering (0 turns it off)
d3d12.fastAnisotropy = false   # AMD: full anisotropic filtering, not set up as its Direct3D 11 driver does (true: also Direct3D 7-9)
d3d11.samplerLodBias = -0.5    # added to every sampler's mipmap LOD bias
d3d11.msaaSamples = 8          # samples for multisampled targets (raises only)
d3d11.msaaForce = true         # multisample games that draw without MSAA
d3d11.msaaScope = geometry     # geometry (default) or all draws
d3d11.sgssaa = true            # supersampling where targets are multisampled (or: alpha)
d3d11.asyncShaders = true      # compile pipelines in the background
dxgi.syncInterval = 0          # force VSync off (0) or on (1-4)
dxgi.maxFrameLatency = 1       # pre-rendered frames (1-16)
dxgi.lowLatency = false        # default true: less input lag, the next frame waits until the GPU needs it
dxgi.maxFrameRate = 225        # frames per second at most (a limit of DXUP's own, no RTSS needed)
dxgi.frameLimiter = auto       # auto (default): latency, and smooth while the frames come unevenly; smooth: even frame times, a frame more latency; latency: least input lag
dxgi.renderScale = 0.75        # render at this share of the resolution, scaled up by DXUP
dxgi.sharpen = 0.5             # AMD FidelityFX RCAS sharpening of every frame (0-1, 0 off)
dxgi.reflex = on               # NVIDIA Reflex holds the frames back instead of dxgi.lowLatency's pacing (default off; boost: and the GPU's clock up)
dxgi.sdrGamma = 2.2            # with Windows HDR on, SDR games show with this gamma instead of the sRGB curve
dxgi.hdr = true                # with Windows HDR on, SDR games show in HDR: brighter highlights
dxgi.hdrPaperWhite = 200       # nits of their white (80-500; default auto: Windows' SDR brightness)
dxgi.hdrPeak = 1000            # nits of their brightest highlights (400-10000; default auto: the monitor's, at most 2.5 times the white)
dxgi.alwaysOnTop = true        # the game window stays above other windows
dxgi.alwaysOnTopHotkey = ctrl+alt+t  # global key that turns it off and on ("off": none)
dxgi.alwaysOnTopFocus = true   # with alwaysOnTop: the game takes the keyboard focus back from other programs
dxgi.disableWinKey = true      # the Windows key does nothing while the game is in the foreground
dxgi.disableAltTab = true      # Alt+Tab does nothing while the game is in the foreground
dxgi.highPriority = true       # high CPU priority for the game and high GPU priority for its rendering
dxgi.startGuard = false        # DXUP also runs after two starts that crashed (default: the next one is left to Windows' Direct3D)
dxgi.menu = false              # no in-game menu (on by default)
dxgi.menuKey = ctrl+f10        # the key that opens it (default: home)
dxgi.upscale = spatial         # scale a back buffer smaller than the window with DXUP's filter
dxgi.spoofVendor = nvidia      # the game sees an NVIDIA, AMD or Intel GPU; DXUP renders on the real one
d3d9.shaderCompiler = fxc      # Direct3D 7-9 shaders through Microsoft's HLSL compiler, not DXUP's
d3d9.workerThread = false      # never a thread of their own for Direct3D 8/9 draws (true: always; default: once they keep the game's thread busy)
d3d9.backend = d3d12           # Direct3D 9 straight on DXUP's D3D12 backend, without its d3d11.dll (default; d3d11: through d3d11.dll)
d3d8.backend = d3d12           # the same for Direct3D 8
ddraw.backend = d3d12          # the same for DirectDraw and Direct3D 7
d3d12.recordThread = true      # experimental: a second thread records DXUP's Direct3D 12 commands
d3d12.submitThread = true      # command lists go to the GPU on a thread of their own
```

DXUP's in-game menu opens with Home (dxgi.menuKey) while the game is in the
foreground: the arrow keys choose a line and change it, Enter acts, Esc
closes, and the game does not see those keys while the menu is open. The
upscaler and its sharpness, frame generation, RCAS sharpening, the frame rate
limit, HDR and the frame rate display change at once (frame generation, RCAS
and HDR when they were on at the start), the render resolution too (Direct3D
7-9: at the next start); anisotropic filtering at the next start. "Save" keeps
the values in %LOCALAPPDATA%\DXUP\games.user.cfg, which DXUP reads after
games.cfg and the DXUP Manager takes over into it.

With `dxgi.hdr = true` and HDR on in Windows, DXUP shows games made for SDR
in HDR10. The picture stays as it is up to half of its white (in linear
light); above, highlights get brighter, up to `dxgi.hdrPeak` for pure white.
Should text or the sky glare: lower the peak, or the white with
`dxgi.hdrPaperWhite`; both are in the in-game menu and change at once. Games
with HDR of their own are left alone, screenshots stay SDR.

Direct3D 7-9 shaders are compiled by DXUP itself, straight from the game's
shader code to DXBC, in a fraction of a millisecond when the game creates
them (Microsoft's HLSL compiler takes 20-120 ms for a large shader, which
showed as stutter). Shaders DXUP's compiler does not handle go through the
HLSL compiler.

Direct3D 12 pipelines are compiled by the GPU driver. DXUP has the driver
compile each new shader on its own as soon as the game creates it, so a
pipeline of shaders the driver knows takes a fraction of a millisecond, and
keeps a record of each game's pipelines to build them ahead from its second
start on. Even at the very first start a game hardly waits (Trine 2 with an
empty driver cache: 15 waits, 3.4 ms in all; about as many frames over
16.7 ms as at later starts). Only a shader the game draws right after
creating it makes it wait for the driver. With `d3d11.asyncShaders = true`
(**Shader compilation: In the background** in the manager) it never waits:
what needs a pipeline that is not ready is drawn a few frames later
instead, and something a game draws only once while it loads can be
missing until it is drawn again.

The full list with explanations is in [`dxup.conf.example`](dxup.conf.example)
(also in the portable zip).

### OptiScaler

DXUP Manager installs it with one button (**Install OptiScaler** next to a
game): the newest release from GitHub or an archive you pick (.zip or .7z),
as `OptiScaler.dll` in the game's folder; files of the game with the same
names are backed up and come back when it is removed there again.

[OptiScaler](https://github.com/optiscaler/OptiScaler) is usually installed
as `dxgi.dll`, which is DXUP's. By hand, rename it to **`OptiScaler.dll`** instead
(a name it supports) and put it with its files next to the game's
executable (or DXUP's DLLs): DXUP's DLLs load it when the game starts, as
early as it would load as `dxgi.dll`. With `dxup_info_log.txt` the log says
"OptiScaler.dll loaded". OptiScaler is 64-bit only; 32-bit games do not
load it. Install it under one name only.

DXUP feeds OptiScaler as a Direct3D 12 game with AMD's FidelityFX API
would: with an upscaler (`d3d11.upscaler = fsr`, in any game: DXUP replaces
the game's TAA pass or brings its own), the color, depth, motion
vectors, jitter and camera (near, far, field of view) go through OptiScaler's
FidelityFX DLLs, which it hooks, so its menu can put FSR 4, XeSS or DLSS in
their place. With `dxgi.frameGeneration = fsr` DXUP makes the swap chain
through FidelityFX frame generation and hands it the same inputs every
frame; OptiScaler takes that as the game's FSR frame generation
(`FGInput=fsrfg` in `OptiScaler.ini`) and can output FSR 4 frame generation
or XeFG. Without OptiScaler the same works with AMD's own FSR upscaling and
frame generation. The makers' DLLs (AMD's, Intel's, NVIDIA's) are not in
DXUP's setup: DXUP Manager loads them from the makers' GitHub pages with one
button (**Load files**) and checks that they are the ones DXUP is tested
with.

`dxgi.frameGeneration = dlss` is NVIDIA's DLSS frame generation, for GeForce
RTX 40 (twice the frames) and RTX 50 (`dxgi.frameGenerationFrames = 2` to `6`,
or `auto`: as many as the display takes), in 64-bit games and with Windows'
"Hardware-accelerated GPU scheduling" on. DXUP runs it through NVIDIA's
Streamline, which paces the frames (on RTX 50 cards in the display hardware)
and brings NVIDIA Reflex. It works in windows and borderless full screen while
the game is in front, with any of the upscalers.

For frame generation DXUP takes
the frame before the game's first blended draw into its back buffer as the
frame without its interface and hands it to frame generation, which keeps
the interface out of the generated frames.

`d3d11.upscaler = dxup` is DXUP's own temporal upscaler: no extra files,
any GPU, and the only one in 32-bit games (NVIDIA's, AMD's and Intel's
runtimes are 64-bit only). It accumulates the jittered frames along the
motion vectors, keeps the history to the colours around each pixel and drops
it where something else was before; `d3d11.upscalerSharpness` adds AMD's RCAS,
as it does after DLSS and XeSS, which no longer sharpen themselves. With
`dxup_upscaler_dump.txt` next to the DLLs (holding a frame number, 300 when
empty) DXUP writes that upscaled frame's motion vectors and depth to
`dxup_upscaler_dump.bin`.

`d3d11.upscaler` is the only switch: DXUP looks for the game's TAA pass (a
compute pass or a full-screen pixel shader pass that reads back its own
output with a velocity and a depth texture) and replaces it; when none shows for 600 frames (at once when the game's camera
was measured before, `dxup_upscaler.txt`) it brings its own temporal
anti-aliasing, and DXUP's in-game menu (Home key) shows which in its status
line. The camera is measured against the motion vectors described next, so
neither low contrast nor much that moves with the camera keeps it from being
found; nothing stops the search for good (it looks again after a pause).

In games without their own TAA DXUP makes the motion
vectors itself, for every upscaler: the camera's motion from the depth, and
for objects that move on their own (characters, vehicles, the weapon in front
of the camera) by drawing the scene's draws once more at the upscaler with a
copy of their vertex shader that also computes last frame's position from last
frame's constants. This needs nothing from the game; draws whose constants were
overwritten in place, or whose vertex shaders read textures, keep the camera's
motion. The environment variable `DXUP_MOTION_REPLAY=0` turns it off for
comparisons. Transparencies (particles, glass, fog) get a reactive mask: DXUP
copies the scene before its first transparent draw and marks where the frame
differs from that copy, so DLSS, FSR, XeSS and DXUP's own upscaler lean on the
current frame there instead of smearing the history (a deferred renderer's
lights, which read its G-buffer, do not count as transparencies). Scenes drawn
with 4x MSAA (resolved before post-processing) and scenes recorded into
deferred contexts' command lists (games that draw with several threads) work
the same way: DXUP looks at a list's draws when the list runs and jitters and
records them at their place in it.

`d3d11.upscalerQuality = quality|balanced|performance|ultra` draws the scene
smaller (1.5, 1.7, 2 or 3 times per side), and the upscaler makes the whole
picture of it: with DXUP's own TAA as with the game's, which it replaces. The
game does not notice. DXUP draws the scene into the top left part of the
game's own render targets - it starts from the scene's depth buffer and
spreads to what is made of it - and rewrites the shaders that read or write
such textures, by pixel, filtered or in compute shaders, so that they find the
contents there. Shadow maps, look-up tables, small effect textures (bloom) and
the interface keep their size.
What DXUP cannot rewrite gets the texture scaled to its whole size first.
Games that draw their scene through command lists or with MSAA stay at their
size. In DXUP's in-game menu the render resolution changes at once.

### ReShade

[ReShade](https://reshade.me) is usually installed under the name of a DLL
that is DXUP's (`dxgi.dll`, `d3d9.dll`, ...). Named **`ReShade64.dll`**
(32-bit games: `ReShade32.dll`) next to the game's executable or DXUP's DLLs,
DXUP loads it when the game starts; DXUP Manager renames one it finds and
gives it its old name back when DXUP goes. It works on the picture DXUP
presents with Direct3D 12, in games of every Direct3D version.

## When a game crashes at its start

After two starts in a row that crashed (or were ended) within about half a
minute of the first picture, DXUP stays out of the game: it runs on Windows'
own Direct3D, and DXUP Manager says so, with a button to turn DXUP on again
and one for a diagnostic package. Another DXUP version tries again by itself.
The record is `%LOCALAPPDATA%\DXUP\starts.cfg`.

## Screenshots

An empty file `dxup_screenshot.txt` next to DXUP's DLLs makes DXUP save the
next presented picture (after its upscaling and sharpening, without its own
overlays) as `dxup_screenshot_<date>_<time>.png` and delete the file; a name
written into it is used instead (relative to the DLL's folder, or a full
path). The picture is read back on the GPU, so the game need not be the
window in front.

## Headless tests

With `DXUP_HEADLESS=1` in the environment, or a file `dxup_headless.txt`
next to DXUP's DLLs (for games started through a launcher), no window of the
process comes to the front: windows are placed beyond the right edge of the
desktop and kept there, never activated (the game is told it is active),
full screen is only pretended and Present reports no occlusion. Meant for
automated tests while someone works at the PC, not for play, and not for
games with anti-cheat. DXUP's test programs honour it too.

Games started with the file make no sound and run at low CPU and GPU
priority. What a game does before its first window and picture still reaches
the desktop it is on; started on a desktop of its own (`CreateDesktop`), it
cannot take the foreground, the cursor or the keyboard from the user at all.

## Status and known issues

- DXUP is tested on one PC with an NVIDIA GeForce RTX 5090. Other NVIDIA,
  AMD and Intel GPUs are hardly tested yet; bug reports are welcome.
- Tested games include Trine 4, Kena: Bridge of Spirits, Far Cry New Dawn,
  Just Cause 3, God of War, The Witcher 3, Orcs Must Die! 3, Heroes of the
  Storm, Just Cause 2, Gothic II and Mirror's Edge.
- Unreal Engine 4 games and The Witcher 3 take 3-10% more GPU time than
  native Direct3D 11. Unreal's own Direct3D 12 renderer is about as slow in
  the same scenes.
- `dxgi.renderScale` speeds up only games that size their rendering by the
  swap chain.
- **32-bit games** have 2 GB of address space, and Direct3D 12's runtime and
  driver take more of it than Direct3D 9 did. A game that came close to the
  limit natively can run out (missing or broken textures). DXUP Manager's
  **Memory: 4 GB instead of 2 GB** marks the game's EXE as large address
  aware (the original is kept and comes back when DXUP is removed). That
  is not possible for games with Steam's DRM wrapper (Overlord II): they
  do not start with a changed EXE.
- **Games that load Windows' own `dxgi.dll` by its path** (Crysis in
  Direct3D 10) bypass DXUP's DXGI: DXUP gives them Windows' Direct3D 11,
  and they run as without DXUP. Crysis's Direct3D 9 renderer (`-dx9`) does
  not run on DXUP yet.
- **Online games with anti-cheat:** replacing a game's DLLs can look like
  tampering to anti-cheat software. Use DXUP with such games at your own
  risk.

## Bug reports

DXUP Manager has a **Diagnostics** section for each game. Click **Record a
problem**, start the game, reproduce the problem and quit the game, then
click **Create diagnostic package**: a zip goes to your desktop and the
recording goes off again. The zip holds DXUP's log (with the D3D12 debug
layer's messages when Windows' Graphics Tools are installed), the game's
settings, Windows, CPU, GPU and driver versions, the game's crash reports
and the last few frames as images. User and computer names and the user
folder are replaced, so the zip can be shared. Attach it to an issue
together with a description.

Developers can start a game in RenderDoc or PIX from the same section to
capture what DXUP sends to Direct3D 12.

## Building

DXUP builds with Meson, Ninja and the MSVC toolchain (Visual Studio with the
C++ workload and a Windows SDK), from a developer command prompt:

```bat
meson setup build_rel --buildtype=release
ninja -C build_rel
```

For 32-bit games, configure a second build directory from an x86 developer
prompt (`build_rel32`). `build_package.ps1` builds the setup from
`build_rel` and `build_rel32` (it needs the .NET SDK for the manager).

`build_pgo.sh` makes a profile-guided build (`build_pgo64`, `build_pgo32`):
an instrumented build, training with the test programs, the final link.
Releases are built this way, with profiles from games added
(`build_package.ps1 -Pgo`): less CPU time per draw. The script describes how to
add a game's profile; with the test programs alone, a game's own paths can end
up slower than in `build_rel`.

Tests: `src/tests` builds `dx11_test_app`, `d3d9_test_app`,
`d3d8_test_app` and `dx7_test_app`. Each runs its checks on Windows' own
Direct3D and on DXUP when DXUP's DLLs lie next to it.

## License

DXUP is released under the [MIT License](LICENSE). Its sharpening follows RCAS from AMD FidelityFX
Super Resolution 1 (MIT License, Copyright (c) 2021 Advanced Micro Devices, Inc.; notice in [LICENSE](LICENSE)).
