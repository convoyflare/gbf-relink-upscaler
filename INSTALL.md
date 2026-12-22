# Relink Upscaler: installation

1. Open the game folder: Steam → right-click Granblue Fantasy: Relink → Manage → Browse local files.
2. Copy these 5 files into it (next to `granblue_fantasy_relink.exe`):
   - `dinput8.dll`
   - `nvngx_dlss.dll`
   - `amd_fidelityfx_loader_dx12.dll`
   - `amd_fidelityfx_upscaler_dx12.dll`
   - `libxess.dll` (new in v20.3, for Intel XeSS; updating from v20.2, copy all 5 again)
3. Start the game. It works straight away: **DLSS Quality** on NVIDIA RTX cards, **FSR Quality** on other GPUs.
   If neither can run on your system, the game keeps its own anti-aliasing at full resolution.
4. Press **Insert** in game to change the upscaler, its quality level and the other options. Hover the **(?)** next to an option for a short explanation of what it does. Settings are saved to `relink_hook.ini`.
   No Insert key on your keyboard? See "Menu key" below.
5. Optional: frame generation is a separate download. See "Frame generation" below.

## Menu key

The menu opens and closes with **Insert**. **Esc** also closes it. To use another key (for example on a laptop or keyboard without Insert):

1. Start the game once with the mod installed, then quit. This creates `relink_hook.ini` in the game folder.
2. Open `relink_hook.ini` with Notepad (right-click it → Open with → Notepad).
3. Near the top of the file, find these lines (the lines starting with `;` are only comments):

       [menu]
       menu_key=insert

4. Change `insert` to the key you want, for example:

   | You want | Write |
   |---|---|
   | End | `menu_key=end` |
   | F10 | `menu_key=f10` |
   | Page Up | `menu_key=pageup` |
   | Insert **or** End (either one opens the menu) | `menu_key=insert,end` |

5. Save the file (Ctrl+S) and start the game. The message at the top left at game start shows the key the menu now uses.

**All key names:** `insert`, `home`, `end`, `delete`, `pageup`, `pagedown`, `pause`, `scrolllock`, `f1` to `f12`. Up to three keys, separated by commas. Upper or lower case doesn't matter. A misspelled name is ignored and Insert is used instead.

**Good to know:**
- The menu key is hidden from the game, so pick a key you don't need in the game.
- **Using ReShade?** ReShade's own menu opens with **Home** by default. If this mod's key is the same as ReShade's, the mod's menu uses **Insert** instead while ReShade is installed (or **End**, if ReShade uses Insert). The message at game start and the mod's menu say so. Your `relink_hook.ini` is not changed.

`THIRD_PARTY_NOTICES.txt` holds the licences of the NVIDIA, AMD, Intel and Dear ImGui parts the mod includes (`libxess_third_party_programs.txt` lists the open-source parts inside Intel's `libxess.dll`); `LICENSE.txt` is the licence of the mod's own code. Neither needs to go into the game folder.

No mod manager is needed. The game's own files are not changed.

## Menu language

Open the menu, go to the **Menu / Language** tab and pick a language. The menu has the same languages as the game: English, French, German, Italian, Spanish, Portuguese (Brazil), Japanese, Korean, Simplified Chinese and Traditional Chinese. The word "Language" stays in the tab's name in every language, so you can always find the way back. The setting is saved as `language=` under `[menu]` in `relink_hook.ini`.

**Everything except English is machine translated** and has not been checked by a native speaker, so some texts may be wrong or odd. The English text is the reference. The log and the problem report are always in English.

To correct a translation or add a language, put a file named `relink_hook_lang_<code>.po` (for example `relink_hook_lang_de.po`) next to `dinput8.dll`. Start from `src/lang/template.pot` in the source code. Corrections are welcome on the mod page.

## New in v22.0

Updating from v20.3 or v20.4: only `dinput8.dll` has changed. Copying all 5 files again does no harm. Your settings are kept. (There was no public v21.)

- **Menu with tabs:** Picture, Frame rate, Menu / Language and Help. Rarely needed settings are under **Advanced picture options** in the Picture tab.
- **Menu languages:** see "Menu language" above.
- **Frame generation** (experimental, optional download): see "Frame generation" below.
- **Automatic resolution** (experimental, off by default; **Picture** tab): changes the render resolution by itself to hold a steady frame rate, with DLSS or FSR. The automatic target is your frame rate limit if you set one, otherwise your display's refresh rate, but at most 120, because the game never runs faster than that.
- **DLSS model "Automatic"** now uses preset K on RTX 20 and 30 series cards, and on every card while automatic resolution is on. Otherwise NVIDIA chooses, as before.
- **XeSS levels fixed:** at some screen resolutions a level ran one of Intel's lower settings. At 4K, Quality ran Intel's Balanced setting. Each level now runs the setting it is named after.
- **Sharpening while moving:** a separate sharpening strength for the parts of the picture that move, with DLSS, FSR and XeSS. By default it is the same as the normal sharpening.
- **FSR "Reduce ghosting"** (off by default): makes FSR 3.1 react more strongly to changes in the picture. In my own game captures no clear difference could be seen.
- **Frame-time graph** (**Frame rate** tab): the last 5 seconds with average fps, 1% low, longest frame and hitches. It can stay in a corner while you play (off by default).
- **NVIDIA Smooth Motion:** the frame rate limit now counts the frames that are shown, and the graph shows the game's own frames.

## New in v20.4

Updating from v20.3: only `dinput8.dll` has changed. Copying all 5 files again does no harm.

- **DLSS model choice:** **Picture** tab, **Advanced picture options**: a **Model** box (Automatic, CNN, Transformer, Transformer 2) and a **Preset** box with that model's two presets (CNN: E, F; Transformer: K, J; Transformer 2: M, L). **Automatic** leaves the choice to NVIDIA (since v22.0 the mod uses preset K on RTX 20 / 30 cards and with automatic resolution): NVIDIA's DLSS guide names preset K for DLAA, Quality and Balanced, M for Performance and L for Ultra Performance, and NVIDIA can change these defaults in later updates. GPU time per frame measured on one RTX 5070 Ti at Quality (1440p to 4K): CNN about 0.8 ms, Transformer about 1.5 ms, Transformer 2 about 3 ms (preset M) to 4 ms (preset L). Your old `dlss_preset` setting keeps working.
- **NVIDIA app override warning:** a DLSS override in the NVIDIA app ("DLSS Override - Model presets") makes the driver ignore the model chosen in a game. The menu now says when that happens and which preset the driver uses instead. To choose the model in the mod, set that override back to its default in the NVIDIA app (Graphics, globally or for this game) and restart the game.
- **Save a problem report:** a button on the menu's **Help** tab writes `relink_hook_report.txt` with everything a report needs (see "Reporting a problem").
- **Ctrl+F8:** everything: the game's own TAA and upscaling, every DLSS quality level with each of the six model presets, and every FSR and XeSS level. 45 images, about 3 minutes; keep the camera still. Best: open the game's Photo Mode first (Esc, then Tab), which freezes characters and effects; the mod's images don't include the Photo Mode menu. The files are named `all__<upscaler>__<level>__<render %>__<preset>.png`.
- **Image list:** F8, Shift+F8 and Ctrl+F8 now also write `relink_shots\index.txt` (Ctrl+F8: `all__index.txt`): for each image the size the game rendered and what the upscaler reported while it was taken (DLSS model and preset, FSR version, XeSS setting), then the camera check and whether the NVIDIA app overrode the DLSS preset.
- **Comparison page:** `tools/compare_viewer.py` turns a Ctrl+F8 set into a web page with a draggable divider, and `tools/compare_anim.py` into an animated image. A finished set is online: [every mode compared](https://convoyflare.github.io/gbf-relink-upscaler-compare/).

## New in v20.3

All in the menu, all new options off by default, saved to `relink_hook.ini`. Options that could not be tested are marked **EXPERIMENTAL - not tested** in the menu.

- **Intel XeSS:** a third upscaler next to DLSS and FSR, using Intel's official XeSS 2 (`libxess.dll`, XeSS SDK 3.0.2). Modes Native AA, Ultra Quality, Quality, Balanced, Ultra Performance or a custom render scale. Intel names its modes differently: XeSS **Ultra Quality** draws as many pixels as DLSS / FSR **Quality**, and XeSS **Balanced** as many as DLSS / FSR **Performance**. Needs a DirectX 12 GPU with Shader Model 6.4 and DP4a (Intel's requirement) and the Microsoft Visual C++ 2015-2022 Redistributable (x64), which most PCs already have; if it is missing, the menu says so. Tested on an NVIDIA card; on AMD and Intel cards it is experimental. Not available under Proton / Steam Deck. XeSS has its own Sharpening slider.
- **Sharpening (DLSS):** 0 to 100%. Current DLSS versions no longer sharpen by themselves; this applies AMD's RCAS filter (the same one FSR uses) to the DLSS image. FSR has its own Sharpening slider, as before.
- **16x anisotropic filtering** (Picture tab, "Sharper floors and walls"): keeps textures sharp on surfaces seen at a shallow angle, such as floors and roads in the distance. The game uses 2x to 8x. Very small performance cost.
- **Frame rate limit:** caps the frame rate (20 to 500, or off). A limit a few frames below your monitor's refresh rate gives the smoothest pacing.
- **NVIDIA Reflex** (NVIDIA GPUs only): Off, On, or On + Boost. Lowers input latency. While Reflex is on, the driver does the frame rate limit. The mod also sends Reflex latency markers, so tools that read the driver's latency report (for example RTSS / the NVIDIA overlay) can show it.
- **AMD Anti-Lag 2** (AMD GPUs only): lowers input latency. While it is on, the driver does the frame rate limit. Needs a Radeon RX 5000 or newer and Adrenalin 24.6.1 or newer (AMD's SDK requirements); if the driver doesn't offer it, the menu says so and the mod's own limiter is used.
- The top of the menu shows the frame rate and how long the upscaler takes on the GPU each frame.
- **Help popups:** almost every option has a **(?)**; hover it for a plain-language explanation.
- **Menu appearance** (Menu / Language tab): text size 75 to 200%, and Dark, Light, Classic or High contrast colours (`[menu] text_size`, `theme`). The menu always stays inside the screen, whatever its size or the screen resolution.
- **Shift+F8:** like F8, plus DLSS sharpening 50% and 100%, mip bias off, and 16x anisotropic filtering, for comparing those too.

## Frame generation (optional, EXPERIMENTAL)

The mod can show one added picture for each one the game draws (Intel XeSS Frame Generation). It is off by default and is a separate download.

- **Who it helps:** people whose PC does not reach 120 fps, the game's own limit. If your PC already holds 120 fps, leave it off.
- **What to expect:** motion looks smoother, but controls do **not** get more responsive. Input delay goes up by about 10 ms (measured in a test program on an RTX 5070 Ti, compared with plain 59 fps). The HUD and damage numbers move at the real frame rate.

**Install and turn on:**

1. Install the mod as described at the top.
2. Download `RelinkUpscaler_<version>_FrameGeneration`, quit the game, and copy `libxess_fg.dll` and `libxell.dll` next to the other files.
3. Start the game, open the menu, go to the **Frame rate** tab and tick **Frame generation (experimental)**. Without the two files the checkbox is grey.
4. Restart the game. Turning it off also needs a restart.

The slider under the checkbox limits the frames the game really draws. **Automatic** is a little below half of your screen's refresh rate. While it runs, the menu shows the real and the shown frames per second. NVIDIA Reflex, AMD Anti-Lag 2 and the normal frame rate limit are not used then. If it cannot run, the menu says why and the game goes on without it. In `relink_hook.ini`: `[framegen]`, `mode=off` or `xefg`, `fps_limit=0` (automatic) or 20 to 500.

**It needs:** DLSS, FSR or XeSS turned on; borderless or windowed mode (borderless is better); NVIDIA Smooth Motion off; the game's normal 8-bit picture output; Windows (it does not run under Proton / Steam Deck); a graphics card with Shader Model 6.4 and the Microsoft Visual C++ 2015-2022 Redistributable (x64), version 14.40 or newer (Intel's requirements).

## Other frame generation tools

NVIDIA's and AMD's own frame generation only exist for DirectX 12 and Vulkan games, and this game uses DirectX 11. Tools that add frames from outside the game work together with the mod. Use only one kind of frame generation at a time:

- **Lossless Scaling** (paid app on Steam): tested, version 3.3 with LSFG 4.0 at 2x. With the game capped at 60 fps by this mod, Lossless Scaling showed 120 frames per second (counted from Windows' own present events), DLSS kept running on every frame, and the mod's menu could be used through it. Set Lossless Scaling's own scaling type to **Off** and let this mod do the upscaling.
- **NVIDIA Smooth Motion** (NVIDIA app / driver): tested with v20.2.
- **AMD Fluid Motion Frames (AFMF)** (Radeon driver): **not tested**.

## Uninstall

Delete the 5 files above (and `libxess_fg.dll` and `libxell.dll` if you added them), plus `relink_hook.ini`, `relink_hook.log` and `relink_hook.prev.log`.

## Game updates

The mod reads a few values from the game's memory (render size, the TAA jitter, the camera). Their addresses belong to the current Steam build of the game (build 26700131). At every start the mod checks the game's code at those places:

- **Same build:** everything works as described.
- **Different build** (for example after a game update that changed the executable): DLSS and FSR switch themselves off and the game renders with its own anti-aliasing, as if the mod were not there. The menu still opens and says "Game build not recognised", and the log says `game build signature MISMATCH`. The upscaling comes back with an updated version of the mod.

So an update is not expected to break the game, but **the upscaling is not expected to survive an update of the game's executable**. Updates that only change game data (not the `.exe`) do not affect the check. The "different build" path has been tested with a simulated mismatch, not with a real updated game (none exists yet).

## The log

The mod always writes `relink_hook.log` in the game folder, so a log exists when something goes wrong. It is capped at 3000 lines (a normal session is a few hundred lines, about 30 KB), each launch replaces it, and the previous session is kept as `relink_hook.prev.log`. The two files together stay under 1 MB and never grow over time.

## ReShade

**DLSS / FSR now work together with ReShade.** Install ReShade as usual (as `dxgi.dll`, its default for this game). Nothing to set up:

- The mod connects to ReShade as a ReShade add-on and runs DLSS / FSR underneath ReShade, so your ReShade effects are applied on top of the upscaled image. ReShade's **Add-ons** tab lists it as "Relink Upscaler (relink_hook)". The **Help** tab of the mod's menu shows a green line, "dxgi.dll (ReShade) detected: DLSS / FSR run underneath it".
- **Depth effects** (ambient occlusion such as MXAO, depth of field, ...): the game renders at a lower resolution with DLSS / FSR, and ReShade's default depth detection rejects the game's depth buffer at some quality levels. The effects then draw shapes that stay fixed on screen. To prevent this, the mod changes one ReShade setting, "Aspect ratio heuristic", to **"Multiples of resolution"**, ReShade's own option for DLSS and resolution scaling. It only changes ReShade's default. If you set this option yourself to anything else, your choice is kept.
- **Menu key:** see "Menu key" above. If both use the same key, this mod's menu moves to Insert while ReShade is installed.
- If the mod cannot connect to ReShade (for example a very old ReShade without add-on support), the game still starts normally. DLSS / FSR then stay off, the game keeps its own anti-aliasing, and the menu names the file in the way. Removing ReShade's DLL brings DLSS / FSR back.
- Older versions of this mod (v20 and earlier) crashed at start with ReShade installed.

## Using it with other mods

- **Another mod also ships a `dinput8.dll`, or you use an ASI loader:** rename this mod's `dinput8.dll` to `relink_upscaler.asi` and put it wherever your loader looks for plugins. Keep the other 4 files in the game folder. The mod never loads another mod's files itself.
- **ASI loader installed as `winmm.dll`** (GBFRelinkFix ships Ultimate ASI Loader under this name, according to its readme): keep this mod as `dinput8.dll`; no renaming needed.
- **Installed twice by mistake** (for example as both `dinput8.dll` and an `.asi`): only one copy runs, the other does nothing, and the log says so.
- **Overlays (MSI Afterburner / RivaTuner Statistics Server):** if the game crashes or the overlay misbehaves with RTSS running, update RTSS and turn on **"Use Microsoft Detours API hooking"** in RTSS's setup (or add a profile for `granblue_fantasy_relink.exe` with it on). That is RTSS's own setting for programs that hook the same DirectX functions it does, and the usual fix other DirectX mods recommend. The mod was tested with RTSS 7.3.5 at its default settings (Detours off) without trouble; the Detours setting itself was not tested.
- **Don't combine it with another upscaler or anti-aliasing mod** (DLSS/FSR/XeSS swappers or TAA replacements). Both would try to replace the same image.
- **Any other mod:** not tested and not guaranteed; see "Support" below.

## Tested and known to work

A short overview is in the README and on the mod page. This is the detailed list.

Tested on **one PC**: Windows 11, NVIDIA GeForce RTX 5070 Ti, the current Steam build of the game. On that PC, in the game:

- DLSS and FSR (AMD's runtime), the menu, settings saving, comparison screenshots (F8).
- **ReShade 6.7.3** installed as `dxgi.dll`, with DLSS Performance and the MXAO, Vibrance and LumaSharpen effects: no upscaling failures, depth effects follow the camera, and ReShade's Home key opens only ReShade's overlay.
- **NVIDIA Smooth Motion** on and off (with the Steam overlay on), with DLSS and the menu. Versions before v20.2 crashed a few seconds after launch with Smooth Motion on.
- **v20.3 features** (in a town, with DLSS Performance 1080p -> 4K): DLSS sharpening 0% and 100%, the frame rate limit (60 fps), NVIDIA Reflex On and On + Boost (the driver reported low latency on), switching Reflex off again with the limit kept, DLSS Quality, built-in FSR and AMD's FSR runtime, the game's TAA, and the upscaler GPU time in the menu. No upscaling failures.
- **Correction:** the NVIDIA app's DLSS override was set on the test PC during all tests before v20.4, so every DLSS test up to v20.3 ran Transformer 2, preset M, whatever the mod asked for. The v20.3 notes said "preset K": that was wrong. Preset K and the other presets were tested with v20.4 (next line).
- **v20.4 features** (override off): all six DLSS presets at Quality (1440p -> 4K), and CNN E, Transformer K and Transformer 2 M and L at Ultra Performance (720p -> 4K), each confirmed by the log and timed in the menu; the NVIDIA app override warning, with the override on (the driver's forced preset M was reported); the problem report (the Windows user name, user folder and computer name were replaced); Ctrl+F8 in Photo Mode: 45 of 45 images, the camera check passed, and the image list confirmed the requested DLSS preset for all 30 DLSS images, AMD's FSR 3.1.6 and XeSS at all five levels. "Show in folder" in the problem report was not tested.
- **MSI Afterburner 4.6.6 with RivaTuner Statistics Server 7.3.5** (RTSS at its default settings, hooked into the game) for about 40 minutes in a town: no crash; the menu, switching upscalers, the F8 comparison screenshots, the frame rate limit and Reflex worked. RTSS's own frame rate limiter was not tested together with the mod's limit.
- **Intel XeSS** on the NVIDIA card: Ultra Quality (1440p -> 4K), over 6,000 frames with no failures, about 1.7 ms of GPU time; all five levels in the v20.4 Ctrl+F8 capture.
- **16x anisotropic filtering**, NVIDIA Reflex latency markers (the driver returned its latency report), the help popups, menu text size 150% and 200%, the High contrast colours, the menu staying inside the screen when dragged to its corners, and Shift+F8.
- **Lossless Scaling 3.3** (LSFG 4.0, 2x): see "Other frame generation tools" above.
- **Frame generation** (experimental): at 4K with DLSS Performance, about 11 minutes with the title screen, a town and a boss fight, the Steam overlay, Alt+Tab, full screen, and a window at 2560x1440: 59 frames per second drawn, 118 shown, no fault in the log. Input delay was measured only in a test program, not in the game. Not tested: AMD and Intel cards, other NVIDIA cards, HDR, ReShade, long sessions.
- **Automatic resolution** (experimental): with DLSS in a town and one fight, and briefly with the built-in FSR and AMD's FSR runtime. **Sharpening while moving:** ran without errors with DLSS, the built-in FSR and XeSS; not tried in the game with AMD's FSR runtime. **FSR "Reduce ghosting":** no clear difference seen in the game.
- **Menu with tabs, frame-time graph, languages:** used in the game. English, German, French, Japanese, Korean and Simplified Chinese were seen there; Spanish, Italian, Portuguese (Brazil) and Traditional Chinese only in a test program.
- **AMD Anti-Lag 2:** only on an AMD integrated GPU (Ryzen 7000, 2 compute units) whose driver does not offer it. The mod reported it as not available and used its own limiter. Anti-Lag 2 actually running has **not** been tested (no Radeon graphics card here).
- **Ultimate ASI Loader 10.1.2**, both ways: the loader as `dinput8.dll` with this mod as `relink_upscaler.asi`, and the loader as `winmm.dll` with this mod as `dinput8.dll`.

**Anything not listed here has not been tested, and there is no guarantee it works.** That includes other GPUs and PCs, XeSS or frame generation on AMD or Intel cards, FSR 4, AMD Fluid Motion Frames, Linux / Steam Deck, other ReShade versions or setups, and any other mod or tool.

## Known limits

- **Game updates:** after an update that changes the game's executable, DLSS / FSR switch themselves off until the mod is updated (see "Game updates").
- **Another upscaler or anti-aliasing mod** conflicts with this one.
- **The menu key is hidden from the game**, so a key the game uses stops working in game while it is the menu key.
- **XeSS** is not available under Proton / Steam Deck, and needs the Microsoft Visual C++ 2015-2022 Redistributable (x64).
- **Frame generation** does not run in exclusive full screen, with NVIDIA Smooth Motion on, or under Proton / Steam Deck.

## Support: please read before reporting

- **No log, no investigation.** A report without `relink_hook.log` cannot be looked into: the log is the only way to see what happened on your PC. See "Reporting a problem" below for where to find it.
- **No support with other mods.** Support is not guaranteed when **any** other mod that changes the game is installed: gameplay mods, trainers and cheat tools, mods that inject code or change the game in memory, other DLL or ASI mods, and mod loaders or frameworks. Skin and texture mods haven't caused problems in the author's own play, but they aren't guaranteed either. **Before you report a problem, remove your other mods and check that it still happens with only this mod installed.** Say in your report which other mods you use.

## Online play

The mod only changes how the image is rendered on your PC: it doesn't touch save data, game files or network traffic. While the game runs, it redirects some of the game's graphics calls and changes some of its settings in memory (for example the render resolution). It works in online co-op. Cygames has not published a policy on mods for this game, so use it online at your own risk.

## Linux / Steam Deck (Proton)

Add this to the game's Steam launch options so Proton loads the mod's `dinput8.dll`:

    WINEDLLOVERRIDES="dinput8=n,b" %command%

On NVIDIA GPUs under Linux, also add `PROTON_ENABLE_NVAPI=1` before `%command%` for DLSS.
Under Proton the mod uses its **built-in FSR** (FSR 3.1.4 running directly in DirectX 11, marked *experimental*), because AMD's FSR runtime needs DirectX 12 next to the game's DirectX 11, which Proton cannot connect.

**Not tested on Linux or Steam Deck, and the author will not test it there** (see "How it was made and tested"). The built-in FSR was tested on Windows, including under DXVK (the DirectX-to-Vulkan layer Proton uses). Its GPU cost on a Steam Deck is unknown: the log records it once a minute (`FSR built-in: GPU ... ms per frame`). If FSR costs more than the lower render resolution saves, pick **Game TAA** in the menu.

## How it was made and tested

- **Made with AI.** The code, shaders port, documentation and images were produced with an AI coding assistant (Anthropic's Claude), directed and play-tested by the uploader.
- **Tested on one Windows 11 PC only** (NVIDIA GeForce RTX 5070 Ti). It may work on other Windows PCs, AMD and Intel GPUs, Linux and Steam Deck, but **none of those are tested or guaranteed, and the uploader will not test them**. Fixes for untested systems are not promised.

## Permissions

Anyone may modify, fix, port or re-release this mod as they see fit. The mod's own code is under the MIT licence (`LICENSE.txt`). The NVIDIA, AMD, Intel and Dear ImGui parts stay under their own licences (`THIRD_PARTY_NOTICES.txt`); in particular, `nvngx_dlss.dll` may only be redistributed as part of a mod or app under NVIDIA's terms.

## Credits

This is an unofficial mod, not made or endorsed by Cygames, NVIDIA, AMD or Intel. It uses NVIDIA DLSS (NVIDIA Corporation), AMD FidelityFX Super Resolution (Advanced Micro Devices), Intel XeSS (Intel Corporation) and Dear ImGui (Omar Cornut). Their licences are in `THIRD_PARTY_NOTICES.txt`. NVIDIA, GeForce RTX and DLSS are trademarks of NVIDIA Corporation; AMD, FidelityFX and FSR are trademarks of Advanced Micro Devices, Inc.; Intel and XeSS are trademarks of Intel Corporation.

## Reporting a problem

**The easy way:** in the game, open the menu, go to the **Help** tab and press **Save a problem report**. The mod writes `relink_hook_report.txt` into the game folder: the log of this session and of the previous one, your mod settings and your graphics card. Your Windows user name, user folder and computer name are removed from it. Attach that one file to your report. If the game crashed, start it again and save the report then: it includes the session that crashed.

**If the game doesn't start far enough to open the menu**, attach the log files yourself:

1. Quit the game normally (if it crashed, just start reading here).
2. In the game folder (Steam → right-click the game → Manage → Browse local files) you will find:
   - `relink_hook.log`: the last session;
   - `relink_hook.prev.log`: the session before it. **If the game crashed and you started it again, attach this one too**, since the new session replaced `relink_hook.log`.
3. Attach the log file(s) to your report on the mod page. **Reports without a log can't be looked into.**

In both cases, also say:
   - what you saw (crash, black screen, blurry image, menu doesn't open...) and when;
   - which other mods and tools you use (ReShade, ASI loader, Reloaded-II, skins...), and whether the problem still happens without them;
   - if you use ReShade, attach `ReShade.log` from the game folder too.

On Steam Deck, the game folder is `~/.local/share/Steam/steamapps/common/Granblue Fantasy Relink/` (Desktop Mode → Dolphin file manager; show hidden files with Ctrl+H).

The log contains: the mod version, your Windows/Proton version, GPU name, VRAM and driver version, the names of other DLL/ASI files in the game folder, and what the mod did. It contains no personal data beyond the game's folder path, which may include your user name.

## Requirements

- Windows 10/11 (tested: Windows 11 only), or Linux/Steam Deck through Proton (not tested).
- DLSS: NVIDIA RTX 20-series or newer, recent driver.
- FSR: on Windows, AMD's FSR runtime (DirectX 12 GPU). If it cannot run, and always under Proton, the built-in FSR is used instead; it needs a DirectX 11.0 GPU that can read 16-bit float textures from compute shaders (Steam Deck, and practically every desktop GPU since 2015). In the menu, **Picture** tab, **Advanced picture options**, **Backend** picks one by hand (shown while FSR is in use). Tested on NVIDIA only.
- Game: the current Steam build (26700131). See "Game updates".
