# Relink Upscaler

NVIDIA DLSS, AMD FSR and Intel XeSS upscaling for Granblue Fantasy: Relink, replacing the game's own anti-aliasing.

| | |
|---|---|
| **Game** | Granblue Fantasy: Relink (Steam, build 26700131) |
| **Mod version** | 20.4 |
| **Status** | Released. Updates are not guaranteed |
| **Author** | convoyflare |
| **Download** | [Nexus Mods page](https://www.nexusmods.com/granbluefantasyrelink/mods/909) or [GitHub Releases](https://github.com/convoyflare/gbf-relink-upscaler/releases/latest) |

> **Unofficial fan project.** This repository contains no original game files or executables. You need your own legitimate copy of the game.

## Overview

The mod hooks the game's DirectX 11 renderer, finds its TAA (temporal anti-aliasing) pass, and replaces it with DLSS, FSR or XeSS. The game renders at a lower resolution, and the upscaler rebuilds a sharp full-resolution image from it, for higher frame rates at similar or better image quality.

It ships as a single `dinput8.dll` next to the game, plus NVIDIA's, AMD's and Intel's unmodified, signed runtime DLLs. It doesn't change any game files.

**See the difference:** the [comparison page](https://convoyflare.github.io/gbf-relink-upscaler-compare/) shows one moment of the game with every upscaler, quality level and DLSS preset. Pick any two and drag the divider.

## Versions and features

> **Not in the v20.4 download yet** (only in the source code, planned for the next version): the menu tabs, the menu languages, automatic resolution, the separate sharpening for moving parts, the frame-time graph, and the frame counting for Smooth Motion.

- **DLSS** on NVIDIA RTX GPUs (default on those cards), with a choice of model: Automatic (NVIDIA's default), CNN, Transformer or Transformer 2, two presets each. The menu says when a DLSS override in the NVIDIA app replaces that choice.
- **FSR** (AMD's FSR runtime) on other GPUs (default there).
- **Built-in FSR** (FSR 3.1.4 running directly in DirectX 11, experimental), used under Proton / Steam Deck, or when AMD's runtime can't run.
- **Intel XeSS** (XeSS 2, Intel's D3D12 runtime from the XeSS SDK 3.0.2, run through a D3D12 bridge). Tested on NVIDIA; experimental on AMD and Intel GPUs. Not available under Proton.
- **Automatic resolution** (experimental, off by default; Picture tab): changes the render resolution by itself to hold a steady frame rate. Works with DLSS and FSR, not with XeSS. Tested on one NVIDIA RTX 5070 Ti only.
- **Sharpening** for DLSS, FSR and XeSS (AMD's RCAS filter), 0 to 100%, with an optional separate strength for the parts of the picture that move.
- **16x anisotropic filtering** and a texture mip bias for lower render resolutions.
- **Frame rate limit** and lower input latency: **NVIDIA Reflex** (low-latency mode, with Boost and latency markers) on NVIDIA GPUs and **AMD Anti-Lag 2** on supported Radeon GPUs. With either one on, the frame limit is done by the driver.
- **In-game menu** (Insert key) with four tabs: Picture (upscaler, quality level, sharpening), Frame rate, Menu / Language and Help. Rarely needed settings are under "Advanced picture options". It shows what is running, with the upscaler's GPU time per frame, a frame-time graph of the last 5 seconds (fps, 1% low, longest frame, hitches; it can also stay in a corner of the screen while you play), a "Save a problem report" button, a help popup for almost every option, text size 75 to 200% and four colour themes (including high contrast). The menu always stays inside the screen. **Languages:** the ten the game itself has (English, French, German, Italian, Spanish, Portuguese (Brazil), Japanese, Korean, Simplified and Traditional Chinese); everything except English is machine translated and has not been checked by a native speaker. Untested features are marked EXPERIMENTAL. Settings are saved to `relink_hook.ini`.
- **Frame generation:** none of its own (NVIDIA's and AMD's only exist for DirectX 12 / Vulkan). Lossless Scaling (LSFG) and NVIDIA Smooth Motion were tested working alongside the mod; AMD Fluid Motion Frames was not tested. With Smooth Motion on, the frame rate limit counts the frames that are shown, and the graph shows the game's own frames.
- **Works under ReShade:** DLSS / FSR run underneath ReShade, so ReShade's effects apply on top of the upscaled image.
- **Comparison screenshots:** F8 saves the same view with each upscaler, Ctrl+F8 every upscaler, level and DLSS preset, each with a list of what really ran for every image. The [comparison page](https://convoyflare.github.io/gbf-relink-upscaler-compare/) shows a full Ctrl+F8 set side by side.
- **Game-update safety:** the mod checks the game's code at every start and switches itself off on an unknown build instead of misbehaving.

## Requirements

- Granblue Fantasy: Relink on Steam, build 26700131.
- Windows 10 or 11 (tested on Windows 11 only), or Linux / Steam Deck through Proton (not tested).
- **DLSS:** an NVIDIA RTX 20-series GPU or newer, with a recent driver.
- **FSR:** a DirectX 12 GPU for AMD's runtime. The built-in FSR needs a DirectX 11.0 GPU (practically every desktop GPU since 2015, and the Steam Deck).
- **XeSS:** a DirectX 12 GPU with Shader Model 6.4 and DP4a (Intel's requirement), Windows, and the Microsoft Visual C++ 2015-2022 Redistributable (x64).

## Installation

1. Open the game folder: in Steam, right-click Granblue Fantasy: Relink > **Manage > Browse local files**.
2. Copy these 5 files into it, next to `granblue_fantasy_relink.exe`:
   - `dinput8.dll`
   - `nvngx_dlss.dll`
   - `amd_fidelityfx_loader_dx12.dll`
   - `amd_fidelityfx_upscaler_dx12.dll`
   - `libxess.dll`
3. Start the game. DLSS Quality is used on NVIDIA RTX cards, FSR Quality on other GPUs. If neither can run, the game keeps its own anti-aliasing.
4. Press **Insert** in game to open the menu. To use a different key, see [INSTALL.md](INSTALL.md).

**Steam Deck / Linux:** add `WINEDLLOVERRIDES="dinput8=n,b" %command%` to the game's launch options. On NVIDIA GPUs under Linux, also add `PROTON_ENABLE_NVAPI=1` before `%command%` for DLSS. Not tested.

[INSTALL.md](INSTALL.md) has the full guide: menu key, ReShade, other mods and ASI loaders, and reporting a problem.

## Uninstallation

Delete the 5 files above, plus `relink_hook.ini`, `relink_hook.log` and `relink_hook.prev.log`.

## Compatibility and known limitations

- **Tested on:** one PC with Windows 11 and an NVIDIA GeForce RTX 5070 Ti, with ReShade 6.7.3, Ultimate ASI Loader 10.1.2, NVIDIA Smooth Motion, Lossless Scaling 3.3 (LSFG 4.0 at 2x) and MSI Afterburner 4.6.6 with RivaTuner Statistics Server 7.3.5 (default settings). NVIDIA Reflex and XeSS were tested on that card. AMD Anti-Lag 2 was only tested on an AMD integrated GPU whose driver does not offer it, so it has not been seen running. Anything not listed is untested, including other GPUs, XeSS on AMD or Intel GPUs, FSR 4, AMD Fluid Motion Frames, and Linux / Steam Deck.
- **Conflicts with:** other upscaler or anti-aliasing mods (DLSS/FSR/XeSS swappers, TAA replacements).
- **Game updates:** after an update that changes the game's executable, DLSS / FSR switch themselves off until the mod is updated. The game keeps working with its own anti-aliasing.
- **Online play:** the mod only changes rendering on your PC and doesn't touch saves, game files or network traffic. It works in online co-op. Cygames hasn't published a policy on mods for this game, so use it online at your own risk.
- The menu key is hidden from the game while it's the menu key.
- **NVIDIA Smooth Motion:** works since v20.2. v20.1 crashed the game a few seconds after launch with Smooth Motion on.
- **RivaTuner Statistics Server (RTSS):** tested with RTSS 7.3.5 at its default settings; RTSS's own frame rate limiter was not tested together with the mod's limit (use one of the two). If RTSS causes trouble on your PC, update it and turn on "Use Microsoft Detours API hooking" in its setup.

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
- [Intel XeSS SDK](https://github.com/intel/xess) 3.0.2 in `..\sdk\XeSS` (headers and `bin\libxess.dll`)
- [AMD Anti-Lag 2 SDK](https://github.com/GPUOpen-LibrariesAndSDKs/AntiLag2-SDK) (commit 390aa4a) in `..\sdk\AntiLag2`

Steps:
1. Run `build.cmd`. It writes `bin\dinput8.dll`.
2. Run `test\run_test.cmd` to build a fake game and check the hook without the real game.
3. Optionally run `test\run_compat.cmd`, `test\run_menukey.cmd`, `test\run_reshade.cmd`, `test\run_layer.cmd`, `test\run_latency.cmd` and `test\run_autores.cmd` (after step 2), `test\run_motionsharp.cmd` and `test\run_lang.cmd` (after step 1). `run_latency` also covers XeSS, and checks the sharpened image (`test\rcas_check.py`) and the upscaled images (`test\jit_psnr.py`) when Python with NumPy is installed.

`tools\fsr11_build_shaders.ps1` and `tools\fsr11_gen.cpp` regenerate `src\fsr11_shaders.h` from AMD's HLSL. See [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) for the technical details of every version.

## Repository layout

| Path | Contents |
|---|---|
| `src/` | The mod: D3D11 hook, DLSS, FSR (AMD runtime and built-in), XeSS, frame limiter / Reflex / Anti-Lag 2, in-game menu, build check |
| `test/` | A fake game and probes for testing without the real game, plus test scripts |
| `tools/` | Shader generation, dump viewer, image tools and the translation tool (`lang_tool.py`) |
| `build.cmd` | Build script |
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
