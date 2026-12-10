# Relink Upscaler

NVIDIA DLSS and AMD FSR upscaling for Granblue Fantasy: Relink, replacing the game's own anti-aliasing.

| | |
|---|---|
| **Game** | Granblue Fantasy: Relink (Steam, build 26700131) |
| **Mod version** | 20.2 |
| **Status** | Released. Updates are not guaranteed |
| **Author** | convoyflare |
| **Download** | [Nexus Mods page](https://www.nexusmods.com/granbluefantasyrelink/mods/909) |

> **Unofficial fan project.** This repository contains no original game files or executables. You need your own legitimate copy of the game.

## Overview

The mod hooks the game's DirectX 11 renderer, finds its TAA (temporal anti-aliasing) pass, and replaces it with DLSS or FSR. The game renders at a lower resolution, and the upscaler rebuilds a sharp full-resolution image from it, for higher frame rates at similar or better image quality.

It ships as a single `dinput8.dll` next to the game, plus NVIDIA's and AMD's unmodified, signed runtime DLLs. It doesn't change any game files.

## Versions and features

- **DLSS** on NVIDIA RTX GPUs (default on those cards).
- **FSR** (AMD's FSR runtime) on other GPUs (default there).
- **Built-in FSR** (FSR 3.1.4 running directly in DirectX 11, experimental), used under Proton / Steam Deck, or when AMD's runtime can't run.
- **In-game menu** (Insert key) to choose the upscaler, its quality level and other options. Settings are saved to `relink_hook.ini`.
- **Works under ReShade:** DLSS / FSR run underneath ReShade, so ReShade's effects apply on top of the upscaled image.
- **Game-update safety:** the mod checks the game's code at every start and switches itself off on an unknown build instead of misbehaving.

## Requirements

- Granblue Fantasy: Relink on Steam, build 26700131.
- Windows 10 or 11 (tested on Windows 11 only), or Linux / Steam Deck through Proton (not tested).
- **DLSS:** an NVIDIA RTX 20-series GPU or newer, with a recent driver.
- **FSR:** a DirectX 12 GPU for AMD's runtime. The built-in FSR needs a DirectX 11.0 GPU (practically every desktop GPU since 2015, and the Steam Deck).

## Installation

1. Open the game folder: in Steam, right-click Granblue Fantasy: Relink > **Manage > Browse local files**.
2. Copy these 4 files into it, next to `granblue_fantasy_relink.exe`:
   - `dinput8.dll`
   - `nvngx_dlss.dll`
   - `amd_fidelityfx_loader_dx12.dll`
   - `amd_fidelityfx_upscaler_dx12.dll`
3. Start the game. DLSS Quality is used on NVIDIA RTX cards, FSR Quality on other GPUs. If neither can run, the game keeps its own anti-aliasing.
4. Press **Insert** in game to open the menu. To use a different key, see [INSTALL.md](INSTALL.md).

**Steam Deck / Linux:** add `WINEDLLOVERRIDES="dinput8=n,b" %command%` to the game's launch options. On NVIDIA GPUs under Linux, also add `PROTON_ENABLE_NVAPI=1` before `%command%` for DLSS. Not tested.

[INSTALL.md](INSTALL.md) has the full guide: menu key, ReShade, other mods and ASI loaders, and reporting a problem.

## Uninstallation

Delete the 4 files above, plus `relink_hook.ini`, `relink_hook.log` and `relink_hook.prev.log`.

## Compatibility and known limitations

- **Tested on:** one PC with Windows 11 and an NVIDIA GeForce RTX 5070 Ti, with ReShade 6.7.3, Ultimate ASI Loader 10.1.2 and NVIDIA Smooth Motion. Anything not listed is untested, including other GPUs, Linux / Steam Deck and online co-op.
- **Conflicts with:** other upscaler or anti-aliasing mods (DLSS/FSR/XeSS swappers, TAA replacements).
- **Game updates:** after an update that changes the game's executable, DLSS / FSR switch themselves off until the mod is updated. The game keeps working with its own anti-aliasing.
- **Online play:** the mod only changes rendering on your PC and doesn't touch saves, game files or network traffic. It hasn't been tested in online co-op, and Cygames hasn't published a policy on mods for this game, so use it online at your own risk.
- The menu key is hidden from the game while it's the menu key.
- **NVIDIA Smooth Motion:** works since v20.2. v20.1 crashed the game a few seconds after launch with Smooth Motion on.

## Support

This mod is provided as is. Fixes are made when time allows. Updates for future game patches are not guaranteed.

Report problems on the [Nexus Mods page](https://www.nexusmods.com/granbluefantasyrelink/mods/909). Attach `relink_hook.log` from the game folder: reports without a log can't be looked into. Say which other mods you use, and check first whether the problem still happens with only this mod installed. GitHub issues are not monitored.

## How this was made

**AI-assisted.** The code, the shader port, the documentation and the images were produced with an AI coding assistant (Claude, Anthropic). It was directed, reviewed and play-tested by convoyflare. Automated tests run against a fake game (no game needed), and the mod was tested in game on one Windows 11 PC only.

## Building from source

The mod never reads or ships game files at build time. You need Visual Studio 2022 (x64 C++ tools) and these SDKs, placed in `..\sdk\` next to this folder:
- [Dear ImGui](https://github.com/ocornut/imgui) v1.93.1 in `..\sdk\imgui`
- [NVIDIA DLSS SDK](https://github.com/NVIDIA/DLSS) v310.9.16 in `..\sdk\DLSS`
- [AMD FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) v2.4.0 in `..\sdk\FidelityFX`

Steps:
1. Run `build.cmd`. It writes `bin\dinput8.dll`.
2. Run `test\run_test.cmd` to build a fake game and check the hook without the real game.
3. Optionally run `test\run_compat.cmd`, `test\run_menukey.cmd`, `test\run_reshade.cmd` and `test\run_layer.cmd` (after step 2).

`tools\fsr11_build_shaders.ps1` and `tools\fsr11_gen.cpp` regenerate `src\fsr11_shaders.h` from AMD's HLSL. See [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) for the technical details of every version.

## Repository layout

| Path | Contents |
|---|---|
| `src/` | The mod: D3D11 hook, DLSS, FSR (AMD runtime and built-in), in-game menu, build check |
| `test/` | A fake game and probes for testing without the real game, plus test scripts |
| `tools/` | Shader generation, dump viewer and image tools |
| `build.cmd` | Build script |
| `INSTALL.md` | Full player guide |
| `docs/DEVELOPMENT.md` | Technical notes for every version |
| `THIRD_PARTY_NOTICES.txt` | Licenses of the NVIDIA, AMD and Dear ImGui parts |

## License

© 2026 convoyflare. The mod's own code is released under the [MIT License](LICENSE.txt): you may use, change and share it, **as long as the copyright notice and credit to convoyflare are kept**.

The license covers only convoyflare's own work. The NVIDIA, AMD and Dear ImGui components stay under their own licenses, listed in [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt). In particular, `nvngx_dlss.dll` and NVIDIA's NGX library linked into `dinput8.dll` are under the NVIDIA RTX SDKs licence: they may only be redistributed inside an application or mod under NVIDIA's terms, and may not be placed under an open-source licence. Anyone redistributing a build of this mod must follow those terms too.

## Credits

- [NVIDIA DLSS](https://developer.nvidia.com/rtx/dlss) (NVIDIA Corporation)
- [AMD FidelityFX Super Resolution](https://gpuopen.com/fidelityfx-super-resolution-3/) (Advanced Micro Devices, Inc.)
- [Dear ImGui](https://github.com/ocornut/imgui) (Omar Cornut)

## Legal notice

Granblue Fantasy: Relink and all related content belong to Cygames, Inc. and its licensors. NVIDIA, GeForce RTX and DLSS are trademarks of NVIDIA Corporation. AMD, FidelityFX and FSR are trademarks of Advanced Micro Devices, Inc. This is an unofficial, non-commercial fan project. It is not affiliated with, endorsed by or sponsored by Cygames, NVIDIA, AMD or Anthropic.

- It contains no original game files or executables. The release includes NVIDIA's and AMD's runtime DLLs, unmodified, under their redistribution terms.
- This mod is free. convoyflare does not sell it or accept payment for it.
- It is provided as is, without warranty of any kind, and convoyflare is not liable for any claim or damage arising from its use. Use it at your own risk.
- If a rights holder asks for its removal, it will be taken down. Rights holders can make contact through the [Nexus Mods page](https://www.nexusmods.com/granbluefantasyrelink/mods/909).

**Official sources:** this GitHub repository and the [Nexus Mods page](https://www.nexusmods.com/granbluefantasyrelink/mods/909) are the only official sources. Copies published anywhere else are not by convoyflare.
