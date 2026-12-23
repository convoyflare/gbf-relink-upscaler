# Relink Upscaler

NVIDIA DLSS, AMD FSR and Intel XeSS upscaling for Granblue Fantasy: Relink, replacing the game's own anti-aliasing.

| | |
|---|---|
| **Game** | Granblue Fantasy: Relink (Steam, build 26700131) |
| **Mod version** | 22.0 |
| **Status** | Released. Updates are not guaranteed |
| **Author** | convoyflare |
| **Download** | [Nexus Mods page](https://www.nexusmods.com/granbluefantasyrelink/mods/909) or [GitHub Releases](https://github.com/convoyflare/gbf-relink-upscaler/releases/latest) |

> **Unofficial fan project.** This repository contains no original game files or executables. You need your own legitimate copy of the game.

## Overview

The game draws at a lower resolution, and DLSS, FSR or XeSS rebuilds a sharp, full-size picture from it: higher frame rates at similar or better image quality. How much you gain depends on your graphics card and the scene.

- **Easy to install:** copy 5 files and start the game. The mod picks the right upscaler for your graphics card by itself.
- **Easy to remove:** delete those files. The game's own files are never changed.
- **See the difference:** on the [comparison page](https://convoyflare.github.io/gbf-relink-upscaler-compare/), pick any two settings and drag the divider.

For technical readers: the mod is a `dinput8.dll` that hooks the game's DirectX 11 renderer and replaces its TAA pass. The details are in [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md).

## Versions and features

✅ **Tested:** used in the real game on my PC (Windows 11, RTX 5070 Ti, 4K).<br>
🧪 **Experimental:** you can use it, but I don't have the hardware to test it, or it is new and has had little testing.

### Will it work on my graphics card?

| Your graphics card | What you get | Status |
|---|---|---|
| **NVIDIA RTX** (20 series or newer) | DLSS | ✅ Tested on an RTX 5070 Ti. Other RTX cards: not tested |
| **NVIDIA GTX** | FSR 3.1 | 🧪 Experimental |
| **AMD Radeon** | FSR 4 on the cards AMD supports it on, otherwise FSR 3.1 | 🧪 Experimental |
| **Intel Arc** | FSR 3.1 | 🧪 Experimental |
| **Steam Deck / Linux** | FSR 3.1 (the mod's own copy) | 🧪 Experimental, never tried there |

On Windows you can also choose XeSS in the menu if your card supports it. If the upscaler can't run on your PC, the game keeps its own picture and the menu says so.

### What can it do?

| Feature | In plain words | Status |
|---|---|---|
| **DLSS** | More frames per second at a similar picture. You can choose between three AI models, each in two variants | ✅ Tested |
| **FSR 3.1** and **XeSS** | More frames per second at a similar picture, also for cards without DLSS | ✅ Tested on my NVIDIA card<br>🧪 Experimental on AMD and Intel |
| **FSR 4** | AMD's newest upscaler, for newer Radeon cards | 🧪 Never seen running |
| **Automatic resolution** | Lowers the resolution by itself when the game gets slow (DLSS and FSR) | 🧪 Experimental |
| **Frame generation** (extra download) | Adds a picture between every two the game draws. Looks smoother, but your buttons react slightly later (about 10 ms in a test program) | 🧪 Experimental |
| **Sharpening** | A crisper picture | ✅ Tested with DLSS |
| **16x texture filtering** | Sharper floors and walls | ✅ Tested |
| **Frame rate limit** | Stops the frame rate from going above a number you choose | ✅ Tested |
| **NVIDIA Reflex** | Less delay between pressing a button and seeing it | ✅ Tested, but the delay was not measured |
| **AMD Anti-Lag 2** | The same for a Radeon RX 5000 or newer | 🧪 Never seen running |
| **Menu** (Insert key) | Change the settings while you play, with help next to almost every option | ✅ Tested |
| **Menu languages** | The ten languages the game has | All except English are machine translated, not checked by native speakers |
| **Screenshots** (F8 key) | Saves the same view with each upscaler, to compare | ✅ Tested |

**Tested together with:** ReShade, NVIDIA Smooth Motion, Lossless Scaling, MSI Afterburner with RivaTuner, the Steam overlay and Ultimate ASI Loader. Any other mod or tool is not tested.

The full guide has the [exact test list](INSTALL.md#what-was-tested). Some tests were done with earlier versions of the mod and not repeated with v22.0.

## Requirements

- Granblue Fantasy: Relink on Steam, build 26700131
- Windows 10 or 11 (tested on Windows 11 only), or Linux / Steam Deck through Proton (not tested)
- **DLSS:** an NVIDIA RTX 20-series card or newer, with a recent driver
- **FSR:** practically every desktop card since 2015, and the Steam Deck (DirectX 11). AMD's official FSR, which includes FSR 4, needs a DirectX 12 card; where it can't run, the mod uses its own copy of FSR 3.1
- **XeSS:** Windows and most graphics cards of the last few years (exactly: DirectX 12, Shader Model 6.4 and DP4a), plus the Microsoft Visual C++ 2015-2022 Redistributable (x64). Most PCs already have it; if it's missing, the menu says so
- **Frame generation:** see the [full guide](INSTALL.md#frame-generation-optional-experimental)

## Installation

1. In Steam, right-click Granblue Fantasy: Relink > **Manage > Browse local files**.
2. Copy these 5 files into that folder, next to `granblue_fantasy_relink.exe`:
   - `dinput8.dll`
   - `nvngx_dlss.dll`
   - `amd_fidelityfx_loader_dx12.dll`
   - `amd_fidelityfx_upscaler_dx12.dll`
   - `libxess.dll`
3. Start the game. The upscaler is already on.
4. Press **Insert** to open the menu.

**Frame generation (optional):** a separate download with 2 more files. [How to add it](INSTALL.md#frame-generation-optional-experimental)

**Steam Deck / Linux:** add `WINEDLLOVERRIDES="dinput8=n,b" %command%` to the game's launch options. For DLSS on an NVIDIA card, also add `PROTON_ENABLE_NVAPI=1` before `%command%`. Not tested.

**Another menu key, ReShade, other mods, what every option does:** see the [full guide](INSTALL.md).

## Uninstallation

Delete the 5 files above (and `libxess_fg.dll` and `libxell.dll` if you added them), plus everything whose name starts with `relink_hook`. The folder `relink_shots` holds your comparison screenshots, if you took any.

## Compatibility and known limitations

- **Tested on:** one PC with Windows 11, an NVIDIA GeForce RTX 5070 Ti and a 4K screen. Anything not listed as tested is untested, and so are other screen sizes (1440p, ultrawide, larger than 4K).
- **Conflicts with:** other upscaler or anti-aliasing mods (DLSS/FSR/XeSS swappers, TAA replacements).
- **Game updates:** after some updates (when the game's `.exe` has changed), the upscaling switches itself off until the mod is updated. The game keeps working with its own picture, and the menu says "Game build not recognised". This was tested with a simulated update only.
- **Online play:** it works in online co-op, but use it there at your own risk: Cygames hasn't published a policy on mods for this game. The mod only changes rendering on your PC and doesn't touch saves, game files or network traffic. While the game runs, it redirects some of the game's graphics calls and changes some of its settings in memory (for example the render resolution).
- **Frame generation:** turning it on or off needs a game restart.

## Support

This mod is provided as is. Fixes are made when time allows. Updates for future game patches are not guaranteed.

Report problems on the [Nexus Mods page](https://www.nexusmods.com/granbluefantasyrelink/mods/909):

1. Remove your other mods and check that the problem still happens.
2. In the game, press **Insert**, open the **Help** tab and press **Save a problem report**.
3. Attach `relink_hook_report.txt` from the game folder. If the game doesn't start, attach `relink_hook.log` and `relink_hook.prev.log` instead. Say what you saw and when, and which other mods you use.

Reports without one of these files can't be looked into. GitHub issues are not monitored.

## How this was made

**AI-assisted.** The code, the shader port, the documentation and the images were produced with an AI coding assistant (Claude, Anthropic). It was directed, reviewed and play-tested by convoyflare. Automated tests run against a fake game (no game needed), and the mod was tested in game on one Windows 11 PC only.

## Building from source

The build never reads or ships game files. You need Visual Studio 2022 (x64 C++ tools) and these SDKs in a folder named `sdk` next to this one:

| SDK | Folder |
|---|---|
| [Dear ImGui](https://github.com/ocornut/imgui) v1.93.1 | `..\sdk\imgui` |
| [NVIDIA DLSS SDK](https://github.com/NVIDIA/DLSS) v310.9.16 | `..\sdk\DLSS` |
| [AMD FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) v2.4.0 | `..\sdk\FidelityFX` |
| [Intel XeSS SDK](https://github.com/intel/xess) 3.0.2 | `..\sdk\XeSS` |
| [AMD Anti-Lag 2 SDK](https://github.com/GPUOpen-LibrariesAndSDKs/AntiLag2-SDK) (commit 390aa4a) | `..\sdk\AntiLag2` |

1. Run `build.cmd`. It writes `bin\dinput8.dll`.
2. Run `test\run_test.cmd` to check it with a fake game, without the real one. After that, the other `test\run_*.cmd` scripts each test one part (some also use Python with NumPy).
3. Optionally run `python tools\pack_release.py` (needs 7-Zip) to build the download packages.

## Repository layout

| Path | Contents |
|---|---|
| `src/` | The mod |
| `test/` | A fake game and the test scripts |
| `tools/` | Image tools, the translation tool and the release packer |
| `dist/` | Text of the Nexus Mods page and the guide in the frame generation download |
| `INSTALL.md` | Full player guide |
| `docs/DEVELOPMENT.md` | Technical notes for every version |
| `THIRD_PARTY_NOTICES.txt` | Licenses of the NVIDIA, AMD, Intel and Dear ImGui parts |

## License

© 2026 convoyflare. The mod's own code is released under the [MIT License](LICENSE.txt): you may use, change and share it, **as long as the copyright notice and credit to convoyflare are kept**.

The license covers only convoyflare's own work. The NVIDIA, AMD, Intel and Dear ImGui components stay under their own licenses, listed in [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt). In particular, `nvngx_dlss.dll` and NVIDIA's NGX library linked into `dinput8.dll` are under the NVIDIA RTX SDKs licence: they may only be redistributed inside an application or mod under NVIDIA's terms, and may not be placed under an open-source licence. Anyone redistributing a build of this mod must follow those terms too.

## Credits

- [NVIDIA DLSS](https://developer.nvidia.com/rtx/dlss) (NVIDIA Corporation)
- [AMD FidelityFX Super Resolution](https://gpuopen.com/fidelityfx-super-resolution-3/) (Advanced Micro Devices, Inc.)
- [Dear ImGui](https://github.com/ocornut/imgui) (Omar Cornut)
- [AMD Anti-Lag 2 SDK](https://github.com/GPUOpen-LibrariesAndSDKs/AntiLag2-SDK) (Advanced Micro Devices, Inc.)
- NVIDIA Reflex (NVIDIA Corporation), through the NVIDIA driver's NVAPI
- [Intel XeSS](https://github.com/intel/xess) (Intel Corporation)

## Legal notice

Granblue Fantasy: Relink and all related content belong to Cygames, Inc. and its licensors. NVIDIA, GeForce RTX and DLSS are trademarks of NVIDIA Corporation. AMD, FidelityFX and FSR are trademarks of Advanced Micro Devices, Inc. Intel and XeSS are trademarks of Intel Corporation. This is an unofficial, non-commercial fan project. It is not affiliated with, endorsed by or sponsored by Cygames, NVIDIA, AMD, Intel or Anthropic.

- It contains no original game files or executables. The release includes NVIDIA's, AMD's and Intel's runtime DLLs, unmodified, under their redistribution terms.
- This mod is free. convoyflare does not sell it or accept payment for it.
- It is provided as is, without warranty of any kind, and convoyflare is not liable for any claim or damage arising from its use. Use it at your own risk.
- If a rights holder asks for its removal, it will be taken down. Rights holders can make contact through the [Nexus Mods page](https://www.nexusmods.com/granbluefantasyrelink/mods/909).

**Official sources:** this GitHub repository and the [Nexus Mods page](https://www.nexusmods.com/granbluefantasyrelink/mods/909) are the only official sources. Copies published anywhere else are not by convoyflare.
