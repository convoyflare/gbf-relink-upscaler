# Relink Upscaler: full guide

Most people only need the quick start. The rest is here to look things up.

- [Quick start](#quick-start)
- [What the menu options do](#what-the-menu-options-do)
- [Menu key and language](#menu-key-and-language)
- [Open the menu with a controller](#open-the-menu-with-a-controller-experimental)
- [DLSS models](#dlss-models)
- [Frame generation](#frame-generation-optional-experimental)
- [ReShade and other mods](#reshade-and-other-mods)
- [HDR with RenoDX](#hdr-with-renodx-experimental)
- [Something wrong?](#something-wrong)
- [Steam Deck / Linux](#steam-deck--linux-proton)
- [Requirements](#requirements)
- [Good to know](#good-to-know): game updates, online play, safety
- [Version history](#version-history)
- [Licences and credits](#licences-and-credits)
- [Numbers and technical details](https://github.com/convoyflare/gbf-relink-upscaler/blob/main/docs/DETAILS.md): for the curious, on GitHub

## Quick start

1. In Steam, right-click Granblue Fantasy: Relink → Manage → Browse local files.
2. Copy the 9 DLL files from the download into that folder, next to `granblue_fantasy_relink.exe`.
3. Start the game. The upscaler is already on: **DLSS Quality** on NVIDIA RTX cards, **FSR Quality** on other cards.
4. Press **Insert** to open the menu. Hover the **(?)** next to an option for a short explanation.

If neither can run on your PC, the game keeps its own anti-aliasing at full resolution, and the menu says so.

**Updating:** quit the game, copy all 9 files again and let Windows replace the old ones. Your settings are kept.

**Uninstalling:** delete the 9 files, plus everything whose name starts with `relink_hook`. The folder `relink_shots` holds your comparison screenshots, if you took any.

| The 9 files | What they are for |
|---|---|
| `dinput8.dll` | The mod itself |
| `nvngx_dlss.dll` | NVIDIA DLSS |
| `amd_fidelityfx_loader_dx12.dll`, `amd_fidelityfx_upscaler_dx12.dll` | AMD FSR |
| `libxess.dll` | Intel XeSS |
| `nvngx_dlssg.dll` | Frame generation: NVIDIA's |
| `amd_fidelityfx_framegeneration_dx12.dll` | Frame generation: AMD's |
| `libxess_fg.dll`, `libxell.dll` | Frame generation: Intel's |

The rest of the download is this guide and the licences. It doesn't need to go into the game folder.

## What the menu options do

After installing, only the upscaler and *Keep native texture detail* are on. Everything else is off until you turn it on. Changes are saved by themselves, in `relink_hook.ini` in the game folder.

### Picture tab

- **Upscaler:** *Automatic* uses DLSS on NVIDIA RTX cards and FSR on other cards. You can also choose DLSS, FSR, XeSS, the game's own TAA (with a render scale of your choice) or no anti-aliasing.
- **Quality level:** how many pixels the game draws before upscaling. Fewer pixels = more frames per second, but a softer picture. At 4K, Performance draws 1920 x 1080: a quarter of the pixels.

  | DLSS | FSR | XeSS | Drawn, per side |
  |---|---|---|---|
  | DLAA | Native AA | Native AA | 100% (no speed gain) |
  | Quality | Quality | Ultra Quality | 66.7% |
  | Balanced | Balanced | Quality | 58% (DLSS), 58.8% (FSR, XeSS) |
  | Performance | Performance | Balanced | 50% |
  | Ultra Performance | Ultra Performance | Ultra Performance | 33.3% |
  | Custom | Custom | Custom | 33 to 100% |

- **Automatic resolution** (EXPERIMENTAL): draws fewer pixels in busy fights and more when your graphics card has room to spare, to hold a steady frame rate. The automatic target is your frame rate limit if you set one, otherwise your screen's refresh rate, but at most 120, because the game never runs faster than that. You can also set the target and the lowest and highest render scale yourself (with DLSS, 50% is the lowest). With frame generation on, it aims at the frames the game itself draws. Each change can show as a short hitch. When your processor slows the game down, not your graphics card, a lower resolution doesn't help.
- **Sharpening:** 0 to 100%. Makes the picture crisper; 20 to 50% is a good start.
- **Sharper floors and walls (16x anisotropic filtering):** the game itself uses 2x to 8x. Very small performance cost.

### Picture tab, "Advanced picture options"

- **Model** and **Preset** (DLSS): see [DLSS models](#dlss-models).
- **Sharpening while moving:** a separate strength for the parts of the picture that move. By default the same as Sharpening.
- **Backend** and **Version** (FSR): leave both on automatic.
  - *AMD runtime* is AMD's official FSR. It includes FSR 4 (4.1.2) and uses it on the Radeon cards AMD supports it on (RX 9000 and RX 7000, and RX 6000 where AMD offers it). Other cards get FSR 3.1.
  - *Built-in* is FSR 3.1.4 inside the mod. It is used on Steam Deck / Linux, or when AMD's runtime can't run.
- **Reduce ghosting** (FSR, EXPERIMENTAL): makes FSR 3.1 react more strongly to changes in the picture. I saw no clear difference in the game.
- **Keep native texture detail** (mip bias): keeps textures as detailed as at full resolution. Leave it on.
- **Extra bias**, **Colour input is gamma-encoded** and **Calibration** are technical settings. Leave them alone unless the picture looks wrong.

### Frame rate tab

- **Frame rate limit:** 20 to 500 fps, or off. A few frames below your screen's refresh rate gives the smoothest pacing.
- **NVIDIA Reflex** (NVIDIA cards): less delay between pressing a button and seeing it. *On* is recommended. *On + Boost* also keeps the card's clock speed up: that can shorten the delay a little more, but uses more power. [Measured numbers](https://github.com/convoyflare/gbf-relink-upscaler/blob/main/docs/DETAILS.md#nvidia-reflex).
- **AMD Anti-Lag 2** (AMD cards, EXPERIMENTAL): the same for a Radeon RX 5000 or newer with Adrenalin 24.6.1 or newer.
- **Frame generation** (EXPERIMENTAL): see [below](#frame-generation-optional-experimental).
- **Frame-time graph:** average fps, 1% low, longest frame and hitches of the last 5 seconds. It can stay in a corner while you play.

While Reflex or Anti-Lag 2 is on, the driver does the frame rate limit. With NVIDIA Smooth Motion, the limit counts the frames that are shown, and the graph shows the game's own frames.

### Menu / Language tab and Help tab

- **Language**, **text size** (75 to 200%) and **colours** (Dark, Light, Classic, High contrast).
- **Open with a controller** (EXPERIMENTAL): see [below](#open-the-menu-with-a-controller-experimental).
- **Screenshot key:** see [below](#screenshots-to-compare).
- **Reset settings:** everything on the Picture and Frame rate tabs goes back to how it was right after installing. It asks first.
- **Save a problem report:** see [Something wrong?](#something-wrong)

### Screenshots to compare

The mod can save the same view with each upscaler, so that you can compare them on your own screen.

**First choose a key:** menu, **Menu / Language** tab, **Screenshot key**. It is off until you choose one, because other mods may use the same key. If you already took such screenshots with an older version, F8 stays on.

| Press | What it saves in the folder `relink_shots` |
|---|---|
| The key | The same view with each upscaler |
| **Shift** and the key | The same, plus DLSS sharpening 50% and 100%, *Keep native texture detail* off, and 16x filtering |
| **Ctrl** and the key | The game's own TAA and upscaling, and every upscaler, quality level and DLSS preset: 45 images, about 3 minutes |

Keep the camera still. For the 45 images, open the game's Photo Mode first (Esc, then Tab): it freezes characters and effects. Each run also writes a list of what really ran for every image.

A finished set is on the [comparison page](https://convoyflare.github.io/gbf-relink-upscaler-compare/). To turn your own 45 images into such a page or an animated image, use `tools/compare_viewer.py` or `tools/compare_anim.py` from the source code.

## Menu key and language

**To use another key than Insert:**

1. Start the game once with the mod, then quit. This creates `relink_hook.ini` in the game folder.
2. Open `relink_hook.ini` with Notepad (right-click it → Open with → Notepad).
3. Near the top, find the line `menu_key=insert` and change `insert` to the key you want:

   | You want | Write |
   |---|---|
   | End | `menu_key=end` |
   | F10 | `menu_key=f10` |
   | Page Up | `menu_key=pageup` |
   | Insert **or** End | `menu_key=insert,end` |

4. Save the file and start the game. The message at the top left shows the key the menu now uses.

- **All key names:** `insert`, `home`, `end`, `delete`, `pageup`, `pagedown`, `pause`, `scrolllock`, `f1` to `f12`. Up to three, separated by commas. A misspelled name is ignored and Insert is used instead. The line `screenshot_key=` takes one of the same names, or `off`.
- The menu key is hidden from the game, so pick one you don't need there. **Esc** also closes the menu.
- If ReShade uses the same key (its default is **Home**), this mod's menu uses **Insert** instead, or **End** if ReShade uses Insert. The mod tells you so.

**Language:** the menu has the ten languages of the game. **Everything except English is machine translated** and not checked by a native speaker. The tab's name always contains the word "Language", so you can find the way back. The log and the problem report are always in English.

To correct a translation or add a language, put a file named `relink_hook_lang_<code>.po` (for example `relink_hook_lang_de.po`) next to `dinput8.dll`. Start from `src/lang/template.pot` in the source code. Corrections are welcome.

## Open the menu with a controller (EXPERIMENTAL)

**Keep LB pressed, then hold the Menu button (three lines) for half a second.** The menu opens, and closes the same way. On a PlayStation controller, that is L1 and Options.

- **It stays out of your way:** Relink itself uses nothing together with the Menu button, and a shorter press does what it always does in the game.
- **Other buttons, or off:** in the menu, **Menu / Language** tab, **Open with a controller**. In `relink_hook.ini` it is the line `controller=lb+menu`.
- **In the menu:** select a setting with the direction pad or the left stick. A opens or switches it, left and right move a slider, B goes back, LB and RB show the other tabs, and the right stick scrolls.

It is new and has been tried in the game with one controller only, an 8BitDo Ultimate 3C+. If it doesn't work with yours, see [Something wrong?](#something-wrong)

## DLSS models

| Model | Presets | What it is | Work for the graphics card |
|---|---|---|---|
| **CNN** | E, F | NVIDIA's older model | Lowest |
| **Transformer** | K, J | NVIDIA's DLSS 4 model | Medium |
| **Transformer 2** | M, L | NVIDIA's DLSS 4.5 model | Highest (L more than M) |

Which model looks best was not judged: compare them on the [comparison page](https://convoyflare.github.io/gbf-relink-upscaler-compare/) or with your own [screenshots](#screenshots-to-compare).

- **Automatic** leaves the choice to NVIDIA. NVIDIA's DLSS guide names K for DLAA, Quality and Balanced, M for Performance and L for Ultra Performance. NVIDIA can change that in later updates.
- **On RTX 20 and 30 cards** (EXPERIMENTAL), and on every card while automatic resolution is on, *Automatic* uses K instead. NVIDIA says these older cards lack native FP8 support, so M and L cost more on them, and suggests they may prefer K.
- **The NVIDIA app can override your choice** ("DLSS Override - Model presets"). The menu tells you when that happens. To choose in the mod, set that override back to its default in the NVIDIA app (Graphics, globally or for this game) and restart the game.

## Frame generation (optional, EXPERIMENTAL)

Shows one added picture for each one the game draws. It is off until you turn it on.

- **Who it helps:** people whose PC does not reach 120 fps, the game's own limit. If yours already holds 120 fps, leave it off.
- **What to expect:** motion looks smoother, but the game reacts to your buttons slightly later, not faster. The HUD and damage numbers move at the real frame rate.
- **What it costs:** some of your graphics card's power. If your card is already fully busy, the game itself draws fewer frames than before, but more are shown.

The measured numbers are [here](https://github.com/convoyflare/gbf-relink-upscaler/blob/main/docs/DETAILS.md#frame-generation).

**Turn it on or off:** open the menu's **Frame rate** tab and choose one under **Frame generation (experimental)**. You can do this at any time while you play. The first time, it takes a few seconds to start, and the game goes on meanwhile.

| Choice | What it needs |
|---|---|
| **NVIDIA DLSS** | A GeForce RTX 40 or newer, driver 520 or newer, and Windows 10 20H1 or newer (NVIDIA's requirements). If you have such a card, start with this one: it is the one I tested most |
| **AMD FSR** | A DirectX 12 graphics card. AMD's file also has an AI version for the Radeon RX 9000; I have never seen it running |
| **Intel XeSS** | A graphics card with Shader Model 6.4, and the Microsoft Visual C++ 2015-2022 Redistributable (x64), version 14.40 or newer (Intel's requirements). On my NVIDIA card it ran less evenly than the other two |

**All three need:**

- Windows (not Proton / Steam Deck)
- borderless or windowed mode
- NVIDIA Smooth Motion off
- the game's normal picture, or HDR with [RenoDX](#hdr-with-renodx-experimental)

Frame generation works with every choice in the Picture tab, also with the game's own TAA. A screen with 120 Hz or more is best, because the game itself then draws at most half as many pictures as your screen shows.

While it runs, the menu shows the real and the shown frames per second. The slider under it limits the frames the game really draws. *Automatic* is just under half of your screen's refresh rate, or of NVIDIA's "Max Frame Rate" setting if that is lower. If another program limits the frame rate, set the slider to just under half of that limit. Reflex, Anti-Lag 2 and the normal frame rate limit are not used then. If it can't run, the menu says why and the game goes on without it.

**Other tools that add frames** work together with the mod. Use only one kind at a time:

- **Lossless Scaling** (paid app on Steam): tested. Set its own scaling type to **Off** and let this mod do the upscaling.
- **NVIDIA Smooth Motion** (NVIDIA app): tested.
- **AMD Fluid Motion Frames** (Radeon driver): not tested.

## ReShade and other mods

**ReShade:** install it as usual (as `dxgi.dll`, its default for this game). There is nothing to set up: your effects go on top of the upscaled picture.

- **Depth effects** (MXAO, depth of field) can draw shapes that stay fixed on screen at lower render resolutions. To prevent this, the mod sets ReShade's "Aspect ratio heuristic" to **Multiples of resolution**, ReShade's own option for DLSS. If you set it to something else yourself, your choice is kept.
- **If the mod can't connect to ReShade** (for example a very old version), the game still starts. DLSS / FSR then stay off, and the menu names the file in the way.
- **Frame generation** works with ReShade too (EXPERIMENTAL).
- ReShade's **Add-ons** tab lists the mod as "Relink Upscaler (relink_hook)".

### HDR with RenoDX (EXPERIMENTAL)

The game has no HDR of its own. The mod RenoDX adds it, and this mod works together with it, also with frame generation. You need a screen with HDR.

1. Turn HDR on in Windows.
2. Install ReShade in the version **with full add-on support**.
3. Put RenoDX's file for this game (`renodx-gbfrelink.addon64`) into the game folder.

- This mod notices RenoDX by itself. There is nothing to set in its menu.
- Brightness and all other HDR settings are in ReShade's menu (**Home** key).
- RenoDX is made by other people. For problems with the HDR picture itself, ask there.

### Other mods and tools

- **Another mod also has a `dinput8.dll`, or you use an ASI loader:** rename this mod's `dinput8.dll` to `relink_upscaler.asi` and put it where your loader looks for plugins. Keep the other 8 files in the game folder.
- **Your ASI loader is installed as `winmm.dll`** (GBFRelinkFix does this, according to its readme): rename nothing.
- **Another upscaler or anti-aliasing mod** (DLSS/FSR/XeSS swappers, TAA replacements): don't combine them. Both would try to replace the same picture.
- **Installed twice by mistake:** only one copy runs, and the log says so.
- **MSI Afterburner / RivaTuner:** tested at default settings. If RivaTuner (RTSS) causes trouble on your PC, update it and turn on "Use Microsoft Detours API hooking" in its setup; that setting itself was not tested. Use either its frame rate limit or this mod's, not both.
- **Any other mod:** not tested and not guaranteed.

## Something wrong?

1. **Remove your other mods** and check that the problem still happens. There is no support with other mods that change the game: gameplay mods, trainers, other DLL or ASI mods, mod loaders. Skin and texture mods haven't caused problems in my own play, but they aren't guaranteed either.
2. In the game, open the menu, go to the **Help** tab and press **Save a problem report**. That writes `relink_hook_report.txt` into the game folder.
3. Open the [form on GitHub](https://github.com/convoyflare/gbf-relink-upscaler/issues/new?template=1-problem.yml), add that file and say what you saw and when. Your graphics card, your system and your settings are in the file, so you don't have to type them. You need a free GitHub account.

**Without a GitHub account:** attach the same file to your post on the [Nexus page](https://www.nexusmods.com/granbluefantasyrelink/mods/909). Say what you saw (crash, black screen, blurry picture...) and when, and which other mods and tools you use.

- **You changed something, and now the game is slow or looks wrong?** Open the menu, go to the **Help** tab and press **Reset settings**. If the game is too slow for that, close it, delete `relink_hook.ini` in the game folder and start it again. That resets everything, also your menu key, controller buttons, language and text size.
- **The game crashed?** Start it again and save the report then: it includes the session that crashed.
- **You can't open the menu?** Attach `relink_hook.log` (the last session) and `relink_hook.prev.log` (the one before) from the game folder instead.
- **You use ReShade?** Attach `ReShade.log` too.
- **You have an AMD or Intel card, a Steam Deck or Linux?** I can't really test these myself. A report helps, even when everything works: there is a [form for it](https://github.com/convoyflare/gbf-relink-upscaler/issues/new?template=2-amd-intel-linux.yml).
- **You have an idea for a feature?** [Suggest it on GitHub](https://github.com/convoyflare/gbf-relink-upscaler/issues/new?template=3-idea.yml).

**Reports without one of these files can't be looked into:** they are the only way to see what happened on your PC.

**What the files contain:** the mod version, your Windows/Proton version, your graphics card, its video memory and its driver, the names of other DLL/ASI files in the game folder, and what the mod did. The report also has your mod settings; your Windows user name, user folder and computer name are removed from it. The two log files include the game's folder path, which may contain your user name. Together they stay under 1 MB.

**What is sent, and when:** nothing by itself. The file only leaves your PC when you add it to a form or a post. Both are public: everyone can read them.

## Steam Deck / Linux (Proton)

**EXPERIMENTAL: never tried on Linux or a Steam Deck.** I can't test it there myself. If you try it, please [tell me how it runs](https://github.com/convoyflare/gbf-relink-upscaler/issues/new?template=2-amd-intel-linux.yml).

Add this to the game's Steam launch options, so that Proton loads the mod:

    WINEDLLOVERRIDES="dinput8=n,b" %command%

For DLSS on an NVIDIA card, also add `PROTON_ENABLE_NVAPI=1` before `%command%`.

- FSR there is the built-in FSR 3.1.4: AMD's own version needs DirectX 12 next to the game's DirectX 11, which Proton cannot connect.
- XeSS and frame generation are not available.
- If FSR costs more than it saves on your device, choose **Game TAA** in the menu. The log shows once a minute how long FSR takes (`FSR built-in: GPU ... ms per frame`).
- The game folder on a Steam Deck is `~/.local/share/Steam/steamapps/common/Granblue Fantasy Relink/` (Desktop Mode → Dolphin; show hidden files with Ctrl+H).

## Requirements

- **Game:** the Steam version. Tested with build 26700131.
- **System:** Windows 10 or 11 (tested on Windows 11 only), or Linux / Steam Deck through Proton (not tested).
- **DLSS:** an NVIDIA RTX 20-series card or newer, with a recent driver.
- **FSR:** practically every desktop card since 2015, and the Steam Deck.
- **XeSS:** Windows and most graphics cards of the last few years. It also needs the Microsoft Visual C++ 2015-2022 Redistributable (x64), which most PCs already have; if it's missing, the menu says so.
- **Frame generation:** see [its own section](#frame-generation-optional-experimental).

The exact technical requirements are [here](https://github.com/convoyflare/gbf-relink-upscaler/blob/main/docs/DETAILS.md#exact-requirements).

## Good to know

- **Game updates:** if an update changes the game's `.exe`, the mod looks for what it needs in the new version when the game starts, and checks it before relying on it. The **Help** tab then says that the mod has adjusted itself. If that doesn't work, DLSS, FSR, XeSS and frame generation stay off, the game keeps working with its own anti-aliasing, and the menu says why. An updated version of the mod brings them back. This was tested with simulated updates only. Updates that only change game data don't matter.
- **Crashes after a game update:** if the game crashes twice soon after the start, the upscaling stays off for one start, and then the mod tries once more. If that goes wrong too, it stays off until there is a new version of the mod or the game, or until you press **Reset settings** on the **Help** tab.
- **Online play:** it works in online co-op, but use it there at your own risk: Cygames hasn't published a policy on mods for this game. The mod only changes how the picture is drawn on your PC and doesn't touch save data, game files or network traffic. While the game runs, it redirects some of the game's graphics calls and changes some of its settings in memory (for example the render resolution).
- **Safety:** the mod loads only the NVIDIA, AMD and Intel files from its download, and on Windows it checks their digital signatures first. It never loads other mods' files. The mod itself has no network code, no updater and no telemetry. When DLSS starts, NVIDIA's part also starts the updater that belongs to your graphics driver (`nvngx_update.exe`).
- **No mod manager:** the mod changes how the picture is drawn, not the game's data files, so there is nothing for a manager to manage.
- **Why its own menu?** Entries in the game's own options screens would mean patching its menu code and data, which are different in every game build.

## What was tested

Everything was tested on **one PC**: Windows 11, NVIDIA GeForce RTX 5070 Ti, 3840 x 2160, the current Steam build of the game. The exact list is [here](https://github.com/convoyflare/gbf-relink-upscaler/blob/main/docs/DETAILS.md#what-was-tested). **Anything not listed there has not been tested, and there is no guarantee it works.** Some tests were done with earlier versions of the mod and not repeated with v23.3.

## Version history

**v23.3**

- HDR: the mod now works together with the HDR mod RenoDX (EXPERIMENTAL). Before, the two didn't get along.
- Frame generation now also works with ReShade and RenoDX (EXPERIMENTAL).
- With a controller, the frame generation and language lists in the menu open on your current choice, no longer on their first entry.

**v23.2**

- The menu can be opened and used with a controller (EXPERIMENTAL). You can choose the buttons.
- Automatic resolution now also works with XeSS. If you already had it switched on, it takes effect with this version.
- New button **Reset settings** on the Help tab: puts the picture and frame rate settings back to how they were right after installing.
- After a game update, the mod now tries to adapt by itself. If it can't, the upscaling switches itself off, as before. This was tested with simulated updates only.
- Fixed: with AMD's FSR, automatic resolution could leave small picture errors for a moment after it changed the resolution. I saw this in a test only, never in the game.
- Fixed: XeSS didn't work with *Custom* at 33%.

**v23.1**

- Fixed: with NVIDIA's or AMD's frame generation on, the game reacted late to your buttons for a while after every stutter. Now it is back to normal almost right away.

**v23.0**

- Frame generation: now also NVIDIA's (GeForce RTX 40 or newer) and AMD's, next to Intel's. You switch it on, off and between the three while you play, without a restart. It also works with the game's own TAA, and its files are part of the main download.
- Automatic resolution goes straight to the resolution that fits, instead of one step every 3 seconds, and comes back up more reliably.
- The mod itself needs less processor time.
- The screenshot key can be chosen in the menu or switched off. It is off until you choose one, because other mods use F8 too. If you already took comparison screenshots with an older version, F8 stays on.
- Fixed: with ReShade installed, frame generation said it was on, but added no pictures. Now it stays off there, and the menu says why.
- Fixed: with frame generation on, the area behind the quest title and the quest box flickered.
- Fixed: after a DirectX 12 error, FSR and XeSS kept showing their last picture. Now the built-in FSR or the game's own TAA takes over, and the menu says to restart the game.
- Fixed: every start reset the settings if the path of the game folder has letters that Windows' own language setting doesn't cover (for example Japanese letters on an English Windows). A power cut while saving can no longer empty the settings file.
- Fixed: the Esc press that closes the mod's menu no longer reaches the game. The screenshot key does nothing while another window is in front.

**v22.0**

- New: menu with tabs, nine more menu languages, automatic resolution, frame generation (optional download), separate sharpening for moving parts, FSR "Reduce ghosting", frame-time graph.
- DLSS "Automatic" uses preset K on RTX 20 / 30 cards and with automatic resolution.
- With NVIDIA Smooth Motion, the frame rate limit counts the frames that are shown.
- Fixed: at some screen resolutions an XeSS level ran one of Intel's lower settings. At 4K, Quality ran Intel's Balanced setting.
- There was no public v21.

**v20.4**

- New: choice of DLSS model and preset, a warning when the NVIDIA app overrides it, "Save a problem report", Ctrl+F8 and the comparison page.
- **Correction:** all DLSS tests and screenshots up to v20.3 ran preset M, because a DLSS override was set in the NVIDIA app on the test PC. The v20.3 notes said preset K: that was wrong. With v20.4, every preset was tested with the override off.

**v20.3:** Intel XeSS, DLSS sharpening, 16x filtering, frame rate limit, NVIDIA Reflex, AMD Anti-Lag 2, the upscaler's graphics card time in the menu, help popups, menu text size and colours, Shift+F8.

**v20.2:** fixed a crash a few seconds after launch with NVIDIA Smooth Motion on.

**v20.1:** works together with ReShade (older versions crashed at start with it), and the menu key can be changed.

## Licences and credits

© 2026 convoyflare. The mod's own code is under the MIT licence (`LICENSE.txt`): you may use, change, port and share it, as long as the copyright notice and credit to convoyflare are kept. The NVIDIA, AMD, Intel and Dear ImGui parts keep their own licences (`THIRD_PARTY_NOTICES.txt`; `libxess_third_party_programs.txt` lists the open-source parts inside Intel's files). `nvngx_dlss.dll` and `nvngx_dlssg.dll` may only be redistributed as part of a mod or app under NVIDIA's terms.

**Made with AI:** the code, the shader port, the documentation and the images were produced with an AI coding assistant (Claude, Anthropic), directed and play-tested by convoyflare.

This is an unofficial mod, not made or endorsed by Cygames, NVIDIA, AMD or Intel. It uses NVIDIA DLSS (NVIDIA Corporation), AMD FidelityFX Super Resolution (Advanced Micro Devices), Intel XeSS (Intel Corporation) and Dear ImGui (Omar Cornut). NVIDIA, GeForce RTX and DLSS are trademarks of NVIDIA Corporation; AMD, FidelityFX and FSR are trademarks of Advanced Micro Devices, Inc.; Intel and XeSS are trademarks of Intel Corporation.
