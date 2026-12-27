# Relink Upscaler: numbers and technical details

For the curious. You don't need any of this to use the mod: the [README](../README.md) and the [full guide](../INSTALL.md) are enough.

- [Frame generation](#frame-generation)
- [NVIDIA Reflex](#nvidia-reflex)
- [Automatic resolution](#automatic-resolution)
- [What the upscalers cost](#what-the-upscalers-cost)
- [How it works](#how-it-works)
- [After a game update](#after-a-game-update)
- [Exact requirements](#exact-requirements)
- [What was tested](#what-was-tested)

Everything was measured on one PC: Windows 11, NVIDIA GeForce RTX 5070 Ti, 4K (3840 x 2160). Other PCs will get other numbers. "Test program" means a small program that draws a scene and shows it the way the game does, with the mod loaded.

## Frame generation

Measured with v23.0, unless another version is named.

**In the game**, with NVIDIA's, and with automatic resolution on:

| Frames per second | Drawn by the game | Sent to the screen |
|---|---|---|
| Normal play, about 12 minutes (median) | 60.0 | 120.0 |
| Title screen | 59.0 | 118.0 |
| Boss fight, almost 7 minutes (median) | 59.0 | 118.0 |
| The slowest 5 seconds of that fight | 56.3 | 110.0 |

- The longest frame of that fight took 32.1 ms. From the start of a frame to its picture: 29.7 ms.
- Switching it off, on and between the three makers, eight times at the title screen: the longest frame took 44 ms.
- Drawn per second in a town, in the first 5 seconds after switching each one on: NVIDIA's 59.0, AMD's 59.1, Intel's 48.1 and 52.1 (two tries). Over the next minute Intel's averaged 56.0. Its pictures had to wait although the graphics card was not fully busy, probably because of NVIDIA's "Max Frame Rate" setting (120 on this PC). With v23.1's code, on another day: 58.4, and 58.7 over the next minute. Compared side by side in one session, v23.0's way was just as fast, so the new version is not the reason for the difference.
- After a stutter (v23.1's code, in a town, NVIDIA's, stutters of 40 ms made on purpose): the first two frames after it took on average 3.7 ms longer from their start to their picture than the frames before it, and from the 21st frame on it was back to normal. With v23.0's way, in the same session: 29.4 ms, and still 10.0 ms for frames 21 to 40.
- Why 59 and not 60? With *Automatic*, the mod stays just under half of what can be shown. That is your screen's refresh rate, or NVIDIA's "Max Frame Rate" setting if it is lower. On this PC that setting is 120. (In the 12 minutes of normal play the limit was set higher by hand, so NVIDIA's setting held it at 60.)

**In the test program**, all three. "Input to picture" is the time from reading the input to the picture going to the screen; your mouse, controller and screen add their own.

| Game limited to 59 | Drawn | Sent to the screen | Input to picture |
|---|---|---|---|
| Without | 59 | 59 | 13.1 ms |
| NVIDIA DLSS | 59 | 118 | 27.2 ms |
| AMD FSR | 59 | 118 | 28.3 ms |
| Intel XeSS | 59 | 118 | 23.4 ms |

| Heavy scene, graphics card fully busy | Drawn | Sent to the screen | Input to picture | Graphics card time per drawn frame |
|---|---|---|---|---|
| Without | 52.6 | 52.6 | 45.1 ms | 18.6 ms |
| NVIDIA DLSS | 42.8 | 85.5 | 59.5 ms | 22.6 ms |
| AMD FSR | 42.7 | 85.5 | 63.5 ms | 22.6 ms |
| Intel XeSS | 39.8 | 79.5 | 55.2 ms | 23.1 ms |

- Two runs of the same case can differ by a few milliseconds.
- "Sent to the screen" is not always the same as visible, because Windows can leave pictures out. In these runs, in a window on a desktop in use, it left out 1 to 31%. In the best runs earlier that day nearly all of them appeared (84.8 of 84.8, and 117.7 of 118.2).

In short: more pictures, a smoother look, but a later reaction, and the game itself draws fewer frames when the card is already busy.

## NVIDIA Reflex

When the graphics card is fully busy, frames that the processor has already prepared wait in line for it. Reflex makes the game start its next frame later, so that nothing waits. Measured in the test program, in the same heavy scene:

| Reflex | Drawn per second | Input to picture |
|---|---|---|
| Off (three runs) | 52.6 to 53.8 | 43.4 to 50.3 ms |
| On | 52.7 | 35.0 ms |
| On + Boost | 52.2 | 34.0 ms |

*On + Boost* also keeps the card's clock speed up. That made no real difference here, where the card was already fully busy.

In the game, the driver confirmed both settings. The delay was not measured there.

While frame generation runs, Reflex stays off. The mod already starts each frame just in time by itself, and in the test program turning Reflex on as well made no measurable difference.

## Automatic resolution

- **Boss fight in the game**, target 120, built-in FSR, no frame generation: down to 85% of the resolution after 1.4 seconds, 85% for most of the time, 75% for 12 seconds and again at the end. 118.8 frames per second on average over almost two and a half minutes, 111.9 in the slowest 5 seconds.
- **XeSS in a boss fight in the game**, target 120, no frame generation, played by a program for 3 minutes: the log shows steps between 66.7% and 100% of the resolution (it lists only the first 20 steps of a session, then one value per minute). In the town before the fight it went down to 50%. After 40,550 frames, none had failed.
- **Sudden heavy load** (added on purpose at the title screen, frame generation on): straight from 100% to 58% after 1.5 to 1.7 seconds, then 59 drawn and 118 sent to the screen again.
- **What a change costs with XeSS** (test program, 4K output): it takes 0.1 to 0.3 ms of processor time, and XeSS keeps what it knows of the pictures before. Starting it anew for each size took 42 to 47 ms, and the first picture after that was coarser.

## What the upscalers cost

Graphics card time per frame, from 1440p to 4K. At 120 frames per second, a whole frame may take 8.3 ms.

| Upscaler | Time |
|---|---|
| DLSS, CNN (presets E, F) | about 0.8 ms |
| DLSS, Transformer (K, J) | about 1.5 ms |
| DLSS, Transformer 2 (M) | about 3 ms |
| DLSS, Transformer 2 (L) | about 4 ms |
| XeSS, Ultra Quality | about 1.7 ms |

The mod's own processor work is small: 1.7 million processor cycles per frame in a test with seven threads (v22.0: 5.2 million).

## How it works

- **Loading:** the mod is a `dinput8.dll` in the game's folder. The game loads it by itself, and the mod passes keyboard and controller calls on to Windows' own `dinput8.dll`.
- **Upscaling:** the mod watches the game's DirectX 11 calls and takes the place of one step, the game's own anti-aliasing (TAA). At that point the picture, its depth and the movement of every pixel are ready, and that is what an upscaler needs.
- **Render resolution:** the mod changes it in the game's memory while the game runs. The places belong to one build of the game, so the mod checks the game's code there at every start. In another build it [looks for them](#after-a-game-update).
- **DLSS** runs on the game's own DirectX 11 device. **AMD's official FSR** and **XeSS** need DirectX 12: the mod opens a second device on the same graphics card and shares the pictures with it.
- **Built-in FSR 3.1.4:** AMD's shaders, ported to DirectX 11 for this mod. It is used where AMD's official FSR can't run, for example on Steam Deck / Linux.
- **Frame generation** shows its pictures in a window that lies exactly over the game's. The game's own output stays as it is, so it can be switched on and off while you play.
- **Reflex and Anti-Lag 2** are parts of the graphics driver. The mod tells the driver what you chose, and the driver decides in every frame when the next one starts.
- **Controller:** the mod looks at what the game reads from it. While both buttons for the menu are held, the game doesn't see the second one, and while the menu is open it gets no controller input at all. Without a controller, the mod does nothing here.
- **Game files** are never changed.

More, version by version: [development notes](DEVELOPMENT.md).

## After a game update

The mod uses 28 places in the game's code and memory. If an update has changed the game's `.exe`, they are somewhere else. Then the mod looks for them when the game starts, with 104 short search patterns:

- It takes a place only if at least two different functions of the game point to it and none points somewhere else.
- Before it changes anything, at least 30 of the game's frames have to look the way the places say.
- After its first change of the resolution, the game and the upscaler have to follow. If not, the mod puts everything back and leaves the game alone.

No such update has been released since the mod came out, so all of this was tested without one:

| Test | Result |
|---|---|
| In the game, with today's `.exe` treated as unknown (title screen, built-in FSR, automatic resolution, NVIDIA's frame generation) | All 28 places found, in 0.23 seconds. 2222 frames upscaled, none failed |
| 4 simulated updates that only move everything | All 28 places found in all 4 |
| 40 that also change a third of the functions the mod looks at | All 28 found in 34. In the other 6, only places for the anti-aliasing were missing |
| 40 that change every one of these functions | All 28 found in 7, enough to go on in 20 more. Too few in 13: there the upscaling would stay off |
| A wrong place, in these and 38 others (most of them made to mislead the search) | Never |

If too much is missing, the upscaling stays off until the mod is updated. After a very large update that is the likely result.

## Exact requirements

| Part | Needs |
|---|---|
| DLSS | An NVIDIA RTX 20-series card or newer, with a recent driver |
| FSR, AMD's official one (3.1 and 4) | A DirectX 12 card and Windows |
| FSR, built-in (3.1.4) | A DirectX 11.0 card that can read 16-bit float textures from compute shaders |
| XeSS | DirectX 12 with Shader Model 6.4 and DP4a, Windows, and the Microsoft Visual C++ 2015-2022 Redistributable (x64) |
| Frame generation, NVIDIA's | A GeForce RTX 40 or newer, driver 520 or newer, Windows 10 20H1 or newer |
| Frame generation, AMD's | A DirectX 12 card and Windows |
| Frame generation, Intel's | Shader Model 6.4, Windows, and the same Redistributable, version 14.40 or newer |

## What was tested

Everything was tested on **one PC**: Windows 11, NVIDIA GeForce RTX 5070 Ti, 3840 x 2160, the current Steam build of the game. **Anything not listed here has not been tested, and there is no guarantee it works.** Some tests were done with earlier versions of the mod and not repeated with v23.3.

| What | How it was tested, in the game |
|---|---|
| **DLSS** | Every quality level with each of the six presets, with the NVIDIA app override off; the mod's own list confirmed the preset for all 30 images. Also the warning when the override is on |
| **FSR 3.1** | On the NVIDIA card: AMD's runtime (FSR 3.1.6) and the built-in FSR 3.1.4 |
| **XeSS** | On the NVIDIA card: all levels. Over 6,000 frames at Ultra Quality with no failures, about 1.7 ms of graphics card time |
| **Automatic resolution** (experimental) | With the built-in FSR in a boss fight, target 120: mostly at 85%, 118.8 frames per second on average. With frame generation on, the same fight stayed at 100% until its last explosion. With DLSS in a town and one fight, briefly with AMD's runtime. With XeSS in a town and in 3 minutes of a boss fight, target 120, no frame generation: steps between 50% and 100% in the log, no failures |
| **Frame generation** (experimental) | At 4K. NVIDIA's: about 12 minutes of normal play (60 frames per second drawn, 120 sent to the screen), then a boss fight of almost 7 minutes (59 drawn, 118 sent to the screen, longest frame 32 ms). It ran with DLSS, with FSR, with the game's own TAA and without anti-aliasing. AMD's and Intel's: for a short time in a town and at the title screen; Intel's also for about 11 minutes with v22.0. Switched on, off and between all three at the title screen (eight times, longest frame 44 ms) and in a town, where Intel's ran less evenly than the other two ([numbers](#frame-generation)). With v23.1's code in a town: NVIDIA's with stutters made on purpose, and Intel's for a few minutes. Together with ReShade: see there. Not tested: other cards, MSI Afterburner / RivaTuner, recording programs |
| **Sharpening** | With DLSS. The separate strength for moving parts with DLSS, the built-in FSR and XeSS, not with AMD's runtime |
| **FSR "Reduce ghosting"** (experimental) | No clear difference seen |
| **16x filtering, mip bias** | On and off |
| **Frame rate limit** | At 60 fps |
| **NVIDIA Reflex** | On and On + Boost, confirmed by the driver. The delay was only measured in the [test program](#nvidia-reflex) |
| **AMD Anti-Lag 2** (experimental) | Never seen running: no Radeon card here |
| **Menu** | All tabs, help popups, text size 150% and 200%, High contrast, the graph. English, German, French, Japanese, Korean and Simplified Chinese; the other languages and *Reset settings* only in a test program. With a controller (8BitDo Ultimate 3C+): opened and closed at the title screen. In 3 minutes of a boss fight in which a program pressed the buttons, it never opened by accident; it opened, changed tabs and closed when it should. The rest only in a test program |
| **Comparison screenshots, problem report** | All three sets (45 of 45 images in the largest) and the report. The screenshot key set to F8, to F9 and to Off. Not tested in the game: the button "Show in folder" |
| **ReShade 6.7.3** | As `dxgi.dll`, with DLSS Performance and the MXAO, Vibrance and LumaSharpen effects. No upscaling failures, and depth effects follow the camera |
| **ReShade 6.9.1 with RenoDX** (HDR, experimental) | RenoDX's build of 2026-12-24, at 4K with Windows HDR on, partly with developer builds of this mod. DLSS, FSR (3.1.4 and 3.1.6) and XeSS; about 90 seconds of a boss fight with DLSS Quality, no failures. Frame generation, each up to 59 drawn and 118 sent to the screen: NVIDIA's and Intel's in a town, AMD's in a town and in about 45 seconds of the boss fight, there with automatic resolution. Health bars and text stood still in the added pictures that were checked (NVIDIA's and AMD's). After that fight, small faults in portraits were fixed. With the finished code, NVIDIA's then ran in a town and in about 90 seconds of the same fight, with the built-in FSR and automatic resolution: 58.1 to 59.0 drawn and 113.2 to 118.7 sent to the screen per second, no failures. Not tested: DLAA with RenoDX, long sessions |
| **NVIDIA Smooth Motion** | On and off, with DLSS, the menu and the Steam overlay |
| **Lossless Scaling 3.3** | LSFG 4.0 at 2x, with the game capped at 60 fps by the mod: 120 frames per second sent to the screen, and DLSS and the mod's menu kept working |
| **MSI Afterburner 4.6.6 with RivaTuner 7.3.5** | Default settings, about 40 minutes in a town, no crash. Not tested: RivaTuner's own frame rate limit together with the mod's |
| **Ultimate ASI Loader 10.1.2** | As `dinput8.dll` with this mod as `relink_upscaler.asi`, and as `winmm.dll` with this mod as `dinput8.dll` |
| **Online co-op** | It works |

**Only in a test program, not in the game:** the input delay of frame generation and Reflex, frame generation with ReShade but without RenoDX, the built-in FSR under DXVK (the graphics layer Proton uses), and FSR 3.1 and XeSS on the integrated AMD graphics of a Ryzen 7000. Its driver doesn't offer Anti-Lag 2: the mod said so and used its own limiter.

**Only simulated:** a game update that changes the `.exe` ([how](#after-a-game-update)). No real one has been released since the mod came out.

**Not tested:** Radeon and Intel Arc cards, other NVIDIA cards, FSR 4, AMD Fluid Motion Frames, Linux and Steam Deck, other screen sizes (1440p, ultrawide, larger than 4K; only frame generation was tried in a 2560x1440 window), other ReShade versions, and any other mod or tool. I can't test other systems, and fixes for them are not promised. Reports from people who use them are [welcome](https://github.com/convoyflare/gbf-relink-upscaler/issues/new?template=2-amd-intel-linux.yml).
