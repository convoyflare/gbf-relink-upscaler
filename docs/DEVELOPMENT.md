# Relink Upscaler: development notes

Technical history of the mod, version by version. For players, see the README and INSTALL.md in the repository root.

## Stage 1: motion-vector dump

First stage of a DLSS mod for Granblue Fantasy: Relink (D3D11, build 26700131).

## What it does
- Ships as `dinput8.dll` in the game folder; forwards all DirectInput calls to the system DLL.
- Hooks the game's `D3D11CreateDevice` import (IAT). On the first device it locates d3d11's per-kind context
  vtable templates (immediate at d3d11+0x1d34f8, deferred at +0x1d5ab8 on this system's d3d11.dll; found by
  matching a live context, not hard-coded) and patches their stable slots, so **every** context created
  afterwards is hooked regardless of creation path (`CreateDeferredContext1/2/3`, devices made outside the IAT).
- D3D11 on this system keeps a per-context inline vtable (ctx+8) copied from that template, and toggles the
  draw/dispatch/copy/clear slots (12 13 20 21 38–42 46–54 57 115 116 132 136 137) between fast/slow variants on
  every flush. Slots 111 (Flush) and 144 are rewritten per context at creation. Stable hooked slots:
  33/34 (`OMSetRenderTargets*`, re-arm Draw/DrawIndexed on the context's own thread), 58 (`ExecuteCommandList`),
  114 (`FinishCommandList`). The runtime itself calls slot 33 from `ClearState`/`ExecuteCommandList`.
- Device vtable slots 27/44/51/62 (`CreateDeferredContext{,1,2,3}`) are hooked for logging.
- Recognises the engine's TAA resolve by bindings: 3/4-vertex draw, 2 RTVs, ≥2 depth SRVs
  (`R32_FLOAT_X8X24`), exactly one `R16G16_FLOAT` SRV (motion vectors).
- Logs the TAA bindings once to `relink_hook.log`.
- **F10** → dumps motion vectors + colour input for 3 consecutive frames to `relink_dumps\*.dds`.
  On a deferred context the copy to a staging texture is recorded into the command list and mapped on the
  immediate context right after `ExecuteCommandList` runs that list.
- Status line every 5 s, plus per-context activity (OMSetRT / Draw / DrawIndexed / FinishCommandList deltas).
  On a deferred context the copy to a staging texture is recorded into the command list, and mapped on the
  immediate context right after `ExecuteCommandList` runs that list.
- Status line every 5 s, plus per-context activity (OMSetRT / Draw / DrawIndexed / FinishCommandList deltas).

## Build
`build.cmd` (VS 2022 x64). Output: `bin\dinput8.dll`.

## Test (no game needed)
`test\run_test.cmd [imm|dyn|def3|haz]` builds `fake_game.exe` (imports dinput8 + D3D11CreateDevice, issues TAA-shaped draws
through 30 flushes + a deferred context) and runs it with `RELINK_HOOK_AUTODUMP=1`.
Modes: `imm` immediate context; `dyn` real device via GetProcAddress (bypasses the IAT hook); `def3` TAA recorded
on a `CreateDeferredContext3` context and executed via `ExecuteCommandList`; `haz` motion texture still bound as an RTV when set as SRV (runtime drops it; the hook dumps the requested view).
Expected in every mode: `Draw 91, DrawIndexed 30, ... TAA matches 60`, 6 dump files; motion dumps match the gradient exactly.
`test\probe_vtable.cpp` reproduces the slot-toggling behaviour; `test\probe_template.cpp` locates the templates and checks that new contexts inherit a patched template.

## View dumps
`python tools\view_dumps.py "<game>\relink_dumps"` → `*_viz.jpg` (colour on top, motion below).

## Remove
Delete `dinput8.dll`, `relink_hook.log` and `relink_dumps\` from the game folder.

## Known limits
- Offline use only.

## v9: in-game menu (Insert)

`src/overlay.cpp` draws a Dear ImGui menu (v1.93.1, expected in `..\sdk\imgui`) into the game's swapchain.

- **Upscaler**: NVIDIA DLSS / Game TAA / Off. DLSS mode (DLAA, Quality, Balanced, Performance, Ultra Performance, Custom %) and preset (K/J/L/M transformer, F/E legacy CNN) are selectable. DLSS evaluation is not wired in yet: until it is, the game's own upscaler runs at the DLSS render resolution.
- **Game TAA**: render scale 33-100 % (lower = the engine's own TUP upscaler).
- **Off**: native resolution; the TAA draw is replaced by a copy of its colour input into its output.
- Settings apply live (sliders on release) and are saved to `relink_hook.ini` (`[upscaler]`; a v7/v8 `[render] scale_percent` is migrated once).
- **Hooks**:
  - DXGI: the exe's `CreateDXGIFactory2` IAT entry, plus the factory found through the device. Factory slots 10/15, swapchain Present 8, ResizeBuffers 13, Present1 22, ResizeBuffers1 39.
  - Input while the menu is open: DirectInput keyboard/mouse reads, `GetAsyncKeyState`/`GetKeyState`/`XInputGetState`, `SetCursorPos`/`GetCursorPos`/`ClipCursor`, and window messages are blocked. Releases pass through.
- **Test:** `test\run_test.cmd win` with `RELINK_HOOK_MENU=1` (open the menu at start) and `RELINK_HOOK_SNAPSHOT=<n>` (write `overlay_snapshot.dds` at present n).

## v10: DLSS Super Resolution

- Needs `nvngx_dlss.dll` (DLSS SDK 310.9.16, copied to `bin\` by `build.cmd`) next to `dinput8.dll` in the game folder.
- **Execution-order markers (v11).** The game's TAA and its upscale pass (TUP) still draw. The hook cuts the deferred command list (`FinishCommandList(TRUE)`) right after each of them:
  - After TAA: a capture marker copies colour and motion, converts depth, and keeps the jitter.
  - After TUP (a fullscreen draw reading a known TAA output into a larger target): a run marker evaluates DLSS and overwrites the TUP target.
  - At 100% scale both happen after TAA, and DLSS overwrites the TAA output.
  - The markers run on the immediate context when the game executes the list, in GPU order. The game records on several worker threads, and TUP can be recorded before its TAA, on another context, or in a later list; execution order is still fixed.
  - A frame whose markers don't pair shows the game's own TAA image.
- **Inputs.**
  - Colour: RGBA8.
  - Depth: R32_FLOAT_X8X24, converted to R32_FLOAT. The direction is auto-detected once.
  - Motion vectors: R16G16_FLOAT, UV, scaled by -render size.
  - Jitter: Halton(2,3) index from the engine's per-frame TAA function `0x21addf0`, hooked through its pointer at `.rdata 0x620e1a0`.
  - Reset flag: `0x6ef8818`.
- **Menu.** "DLSS calibration" holds flips for jitter and motion vectors, the depth direction, and a jitter frame offset, in case the image shimmers.
- **D3D11 runtime detail.**
  - `SwapDeviceContextState` makes the runtime rewrite immediate-context vtable slots, ExecuteCommandList (slot 58) among them. The game's next list can then bypass the hook.
  - DLSS therefore uses a private state only when the game executes with `restore = TRUE`. The game uses FALSE, so DLSS runs directly and then calls `ClearState`.
  - Slot 58 is re-armed after every ExecuteCommandList. A re-entered ExecuteCommandList (runtime wrapper d3d11+0x141580) goes straight to the template original.
- `test\run_test.cmd dlss` runs a 150-frame harness: TAA + TUP + HUD at 960x540 → 1920x1080. It mixes in the game's recording patterns: an extra draw between TAA and TUP, the list ending after TAA, TUP on a second context, and TUP recorded before TAA.

## v12: AMD FSR (FidelityFX SDK v2.4.0)

- Menu: **AMD FSR** next to NVIDIA DLSS. Mode (Native AA / Quality 1.5x / Balanced 1.7x / Performance 2x / Ultra Performance 3x / Custom), version (Auto or one the AMD runtime offers), RCAS sharpening, gamma-encoded input switch. The calibration switches are shared with DLSS. Settings go to `[fsr]` in `relink_hook.ini`.
- Needs `amd_fidelityfx_loader_dx12.dll` and `amd_fidelityfx_upscaler_dx12.dll` (signed AMD binaries from `Kits/FidelityFX/signedbin`, copied to `bin\` by `build.cmd`) next to `dinput8.dll`.
- FSR only has a D3D12 runtime. `src/fsr.cpp` creates a D3D12 device on the game's adapter (matched by LUID). Inputs and output are D3D11 textures created with `SHARED_NTHANDLE` and opened in D3D12 (the reverse direction fails with E_INVALIDARG). One shared fence orders the work on the GPU: D3D11 Signal + Flush, then the D3D12 queue waits, runs FSR and signals, then D3D11 waits and copies the result over the game's target. No CPU wait per frame (3 command allocators in a ring).
- Same capture/run markers as DLSS (`hook.cpp` picks the backend at execution time).
- Exposure: a constant 1x1 R32_FLOAT texture of 1.0 (LDR input).
- **Not recovered yet:** the engine's camera near/far/vertical FOV. FSR uses `[fsr] camera_near/camera_far/camera_fov_deg` (defaults 0.1 / 3000 / 55), which only feed its disocclusion checks.
- FSR versions the runtime offers on an RTX 5070 Ti: 3.1.6 and 2.3.4.
- FSR 4: `amd_fidelityfx_upscaler_dx12.dll` from SDK v2.4.0 contains FSR 4.1.2 itself (FP8 and INT8 providers; it uses AMD's driver extension `amdxc64.dll`), so FSR 4 does not come from the driver. AMD lists RX 9000 (FP8), RX 7000 (INT8) and RX 6000 / some Ryzen APUs (INT8); reports differ on whether RX 6000 gets it now or with a 2027 driver. The mod lists whatever the runtime offers; `version=auto` leaves the choice to the runtime.
- **Verified on an AMD GPU** (Ryzen 7800X3D integrated Radeon, RDNA 2, driver 32.0.21045.29003; fake_game `jit` with `FAKE_ADAPTER=Radeon`): runtime offers 3.1.6 and 2.3.4 there (no FSR 4, as expected for that iGPU), FSR 3.1.6 evaluated 199/199 frames, 0 failures.
- **Not verified:** FSR 4 itself (needs an RX 6000/7000/9000 card). It goes through the same API with only a different version id.
- Build: `..\sdk\ffx` is a junction to `..\sdk\FidelityFX\Kits\FidelityFX`, created by `build.cmd`, because the SDK's relative includes go past MAX_PATH under deep folders.
- `RELINK_HOOK_FSRDEBUG=1` turns on FSR's API checking (messages go to the log).
- Harness (`test\run_test.cmd dlss` with `mode=fsr` in `testrun\relink_hook.ini`): 148/148 frames evaluated, no failures, one FSR context.

## v18: plug and play, coexisting with other mods

- **Automatic upscaler** (`mode=auto`, default for a fresh install; existing ini files keep their mode). Order: DLSS unless it failed or the adapter vendor is known and not NVIDIA (0x10DE), then FSR unless it failed, then the game's TAA at 100%. Each backend is tried once when picked (housekeeping on ExecuteCommandList), so a failure moves on at the next list. The menu shows which one Automatic is using.
- **Chain-loading:** in proxy mode a `dinput8_chain.dll` next to the mod is loaded at startup and DirectInput calls forward to it (else System32). A chain DLL that is another copy of this mod (`RelinkHook_Marker` export) is ignored.
- **Plugin mode:** loaded under any name other than `dinput8.dll` (for example `relink_upscaler.asi` under an ASI loader). The proxy exports go unused; DirectInput is reached by an IAT hook on the exe's `dinput8!DirectInput8Create`, so the menu still blocks input.
- **Single instance:** a `Local\relink_hook_active_<pid>` mutex. A second copy stays passive: it forwards DirectInput, installs no hooks and doesn't touch the log.
- **Test switches:** `RELINK_TEST_FAIL_DLSS=1`, `RELINK_TEST_FAIL_FSR=1`; fake_game `RELINK_TEST_DINPUT=1` (DirectInput8Create plus a keyboard device) and `RELINK_TEST_LOADASI=<file>`.
- **`test\run_compat.cmd`** covers fresh auto, no DLSS, neither backend, chain, duplicate, ASI only, and proxy + ASI. `test\chain_test.cpp` stands in for another mod's dinput8. All 7 pass. Under DXVK a fresh install walks DLSS (0xBAD00002) → FSR (shared texture 0x80070006) → native TAA without faults.

## v19: no chain-loading, hardening, lean release build, support log

- **Chain-loading removed** (`dinput8_chain.dll`, `RelinkHook_Marker`). The proxy only ever loads System32 `dinput8.dll`; with another dinput8 mod, rename this one to `relink_upscaler.asi` (plugin mode, unchanged from v18). `d3d12.dll` is loaded with `LOAD_LIBRARY_SEARCH_SYSTEM32`.
- **Signature check** (`src/verify.cpp`): `nvngx_dlss.dll` must be Authenticode-signed with organisation "NVIDIA Corporation", the two FidelityFX DLLs with "Advanced Micro Devices". Offline only (no revocation fetch). Runs on a background thread at startup (~125 ms for nvngx); each file is then held open without write sharing for the session, so it can't be swapped between check and load. A failed check refuses that backend and Automatic falls back. Skipped under Wine (logged).
- **No new executable memory:** vtable/IAT patches keep the page's original protection class (execute only if it already was). DDS → PNG rejects sizes over 16384 and checks sizes in 64 bit.
- **Release / developer split:** `bin\dinput8.dll` is the release build: no `RELINK_*` environment switches, no F9/F10/F11 debug keys, no per-frame trace lines. `bin\dev\dinput8.dll` (`/DRELINK_DEV`) has all of them and is what the tests use. Both are built with `/GS /sdl /guard:cf`, linked `/GUARD:CF /CETCOMPAT /DYNAMICBASE /HIGHENTROPYVA /NXCOMPAT`. PDBs stay in `bin\` and are not shipped. `build.cmd analyze` runs `/analyze`.
- **Support log (release):** header with build kind, Windows (or Wine) version, other DLL/ASI files in the game folder, adapter name/VRAM/driver, d3d11.dll path; each distinct message at most 20 times, 3000 lines max, status every 60 s, NGX errors only. The previous session is kept as `relink_hook.prev.log`; every line is flushed; "[game exited normally]" marks a clean exit; exceptions inside the mod are noted (up to 5) with module offset. A passive second copy appends one line saying so (the log is opened in append mode after rotation).
- **Perf:** lock-free stat counters, a per-thread context lookup cache, 8 SRV request slots instead of 128, a 4-entry per-context Map classification cache, and a cheap precheck before the 768-byte view-constant copy. Signature hashing and NGX setup were the only multi-ms costs on the render thread; the hashing now runs off it.
- **`test\run_compat.cmd`:** fresh auto, no DLSS, neither, tampered `nvngx_dlss.dll` (refused, falls back to FSR), ASI only, proxy + ASI, release build run twice (prev log kept). fake_game `perf` mode and `RELINK_TEST_PROFILE=1` (sampling profiler) measure the hooks' CPU cost.

## v20: built-in FSR (D3D11), experimental, for Proton / Steam Deck

- **Why:** the v12 FSR path runs AMD's runtime on a D3D12 device and shares textures with the game's D3D11 device. Under DXVK the D3D12 side cannot open them (`OpenSharedHandle` 0x80070006), so on Proton FSR never ran.
- **`src/fsr11.cpp`:** the FSR 3.1.4 upscaler (FidelityFX SDK v1.1.4, MIT, `third_party\ffx114`, sparse checkout) as plain D3D11 compute on the game's device. It ports `ffx_fsr3upscaler.cpp`'s host side: the same internal textures, clears, constants (`Fsr3UpscalerConstants`, SPD, RCAS), the pass order prepare inputs → luma pyramid → shading change pyramid → shading change → prepare reactivity → luma instability → accumulate (→ RCAS), and the ping-pong on odd frames. No D3D12, no shared resources, no AMD DLLs, no runtime shader compiler.
- **Split over the two markers:** every FSR pass runs at the capture point (the game's inputs are read in place) into a private RGBA16F output. The run point does one fullscreen draw into the game's target, encoding linear back to sRGB when the input was linearised. Colour is read through an sRGB view of a private copy, so FSR works in linear light. The output size is learnt at the first run point, so the first frame, and the first after a target size change, stays on the game's TAA.
- **Shaders:** `tools\fsr11_build_shaders.ps1` compiles AMD's HLSL with fxc (cs_5_0 DXBC). Permutation: LDR, render-size non-jittered motion vectors, LUT Lanczos, 32-bit math, both depth directions, accumulate with and without RCAS. Three patches go to a `%TEMP%` copy only: zero-init for X3508, SPD's groupshared path instead of SM6 wave ops, and luma pyramid UAV u8 → u2 to fit FL11_0's u0..u7. `tools\fsr11_gen.cpp` reflects bindings, thread groups and cbuffer layouts at build time (the C++ constant structs are `static_assert`ed against them), strips reflection and debug data, dedupes identical bytecode, and writes `src\fsr11_shaders.h` (232 KB of bytecode, AMD's MIT notice at the top). Bindings are matched by name at runtime.
- **Requirements, checked at init:** feature level 11_0, `D3D11_FEATURE_D3D11_OPTIONS2.TypedUAVLoadAdditionalFormats` plus `R16G16_FLOAT` typed UAV load (the luma pyramid reads its mips through UAVs). A missing one fails init with the reason logged; Automatic moves on.
- **Backend choice:** `[fsr] backend=auto|amd_runtime|builtin` (menu: FSR → Backend). Auto uses built-in under Wine. On Windows it uses the AMD runtime, and built-in if the runtime fails at init or on its first frame (verified under DXVK on Windows: runtime fails on the shared texture, built-in takes over on the next frame). A menu change switches backends on the render thread at the next capture.
- **GPU time:** timestamp queries (ring of 4, read back without stalling), averaged per 60 frames. Shown in the menu status and logged with every status block (every 60 s in release).
- **Fix found while testing:** `Fsr_Failed` (asked by the automatic choice) must not read settings through `Overlay_GetFsrSettings`, which resolves the automatic choice again: infinite recursion and a stack overflow whenever DLSS was unavailable. It reads `Overlay_FsrBackend()` now. `run_compat.cmd` caught it (no_dlss / tampered).
- **Verified (RTX 5070 Ti, Windows, fake_game `jit` mode, 960x540 → 1920x1080, 200 frames):**
  - 198/198 frames evaluated, 0 failures, with sharpening off and at 50 %, standard and forced reversed depth, developer and release builds, native D3D11 and DXVK 3.2.
  - Against the exact supersampled image of the test pattern, built-in and AMD runtime 3.1.6 score the same: PSNR 29.7 vs 29.8 dB, both with zero sub-pixel offset. Between the two: 31.5 dB, differences only along edges.
  - GPU time 0.2-0.3 ms per frame natively, 0.18 ms under DXVK.
  - `run_compat.cmd`: all cases pass, including the new `no_amd` (built-in takes over) and `neither` (DLSS and both FSR backends off → game TAA).
- **Not verified:** Steam Deck / Linux hardware (none available); AMD and Intel GPUs; the D3D11 debug layer (Graphics Tools not installed here). The Steam Deck cost is unknown. A rough scaling from AMD's published FSR 2 figures suggests a few milliseconds at 800p (unverified). The GPU-time log line is there so players can report it.
- `RELINK_TEST_FAIL_FSR11=1` (developer build) switches the built-in backend off. fake_game: `FAKE_D3D_DEBUG=1` creates the device with the debug layer and prints its messages at the end of `dlss`/`jit` runs.

## v20.1, part 1: menu key setting, ReShade no longer crashes the game

- **Menu key** (Nexus report: no Insert key): `[menu] menu_key=` in `relink_hook.ini`: `insert` (default), `home`, `end`, `delete`, `pageup`, `pagedown`, `pause`, `scrolllock`, `f1`..`f12`; up to 3 keys (`insert,home`; separators `,` `|` `+` space). Unknown names are logged and skipped; none valid means Insert. Read at start only. A v20 ini without `[menu]` gets the line added (the file is rewritten at the first Present with all its current values). The menu key is hidden from the game: user32 `GetAsyncKeyState`/`GetKeyState` (exe IAT hooks), DirectInput keyboard `GetDeviceState` (DIK byte cleared) and `GetDeviceData` (events dropped), and `WM_KEYDOWN/UP`/`WM_SYSKEYDOWN/UP` in the window procedure. Raw input (`WM_INPUT`) is not filtered (the game does not use it for keys as far as known; unverified). The toggle still polls our own `GetAsyncKeyState` import. Home is not a default second key on purpose: a default key is hidden from every player's game, and ReShade's overlay also opens with Home by default (the docs tell ReShade users to pick another key).
- **ReShade** (Nexus report: "doesn't boot with ReShade"). Reproduced with ReShade 6.7.3 and `fake_game win`: as `dxgi.dll` (ReShade's default) an access violation at `dinput8.dll+0xdeef` = `Rearm` writing `vt[13]` (Draw) of the immediate context. ReShade hands out its own device/context proxies whose class vtable is read-only `.rdata` in ReShade's DLL, the template search finds nothing in the system d3d11, and the per-context fallback wrote into that table without `VirtualProtect`. As `d3d11.dll`: `GetModuleHandle("d3d11.dll")` returns ReShade's module, the template search finds ReShade's proxy vtable and patches it as a "shared" (DXVK-style) table for both context kinds; the process then died silently after the first `ResizeBuffers`.
  - **Fix:** `HookCreateDevice` checks where the immediate context's vtable lives (`IsWrappedContext`). Accepted: not in any image (Windows runtime's per-context copy), or inside the only loaded `d3d11.dll` (DXVK, Wine). Anything else (vtable in another DLL, a `d3d11.dll` that loaded a second `d3d11.dll`, a DLL exporting `ReShadeRegisterAddon`/`ReShadeVersion`) is a wrapper: no template, context, device or sampler hooks, no render-scale change (`RenderScaleTick` uses 1.0), one clear log line `D3D11 is wrapped by <file> (ReShade): ...`, a red line in the menu and the start-up toast. The menu keeps working (swapchain hooks go through `VirtualProtect`). Upscaling under ReShade would need the real contexts underneath its proxies; not attempted.
  - **Safety net:** `Register` records whether the vtable is a private writable heap copy (`ownVt`); `Rearm` never writes otherwise.
  - Developer switch `RELINK_TEST_WRAPPED=1` forces the wrapper path.
- **Tests:** `test\run_reshade.cmd <ReShade64.dll>` (ReShade not included: pass your own copy): none / dxgi / d3d11 x dev / release, all pass; before the fix both ReShade cases crashed. `test\run_menukey.cmd`: default, home, two keys, unknown name, v20 ini upgrade, release build; developer cases run the key-filter self-test (`RELINK_TEST_KEYFILTER=1`) and two simulated presses (`RELINK_TEST_PRESS=20,40`) that open and close the menu. All pass. `run_test` (imm, dlss), `run_compat` (9 cases), `run_nodump` unchanged; DXVK (testrun_dxvk's d3d11/dxgi) still uses the shared-vtable path, not flagged as wrapped, dlss mode 148/148 evaluated.
- **Not verified:** the real game with ReShade (no game launch for this change), ReShade under Proton, other ReShade versions than 6.7.3, other wrappers (Special K, 3DMigoto), a physical key press of the new keys in the game.

## v20.1, part 2: DLSS / FSR keep working under ReShade

- **What changed:** v20.1 switched DLSS / FSR off when ReShade wrapped D3D11. Now the mod registers itself as a ReShade add-on (by hand through ReShade's exports `ReShadeRegisterAddon` / `ReShadeRegisterEventForAddon`, API version 1, no ReShade header) just before the game's `D3D11CreateDevice`. It only uses two events, `init_device` and `init_command_queue`, to get the real device and immediate context underneath ReShade's proxies (`api_object::get_native()`). The usual runtime hooks (templates in the system `d3d11.dll`, found from the real context's vtable) then run on those, so ReShade's effects and DLSS / FSR work together. If ReShade is too old, registration fails or the native objects are not a D3D11 runtime's, the v20.1 fallback stays: upscaling off, red line in the menu.
- **Lite ReShade builds (the normal download)** turn add-ons off while a game uses the network. ReShade's source (6.7.3) shows this does not block `init_device` / `init_command_queue`, and add-ons may register as long as no effect runtime is being torn down; `RELINK_TEST_NO_RSADDON=1` (developer switch) skips the hookup.
- **Depth for ReShade effects:** ReShade's Generic Depth by default only accepts depth buffers about the screen's aspect ratio (w and h ratio 0.5..1.85). At DLSS Performance the game's depth buffer is exactly half the screen, so the live buffer was rejected and an old one was used: MXAO / DOF shapes stayed fixed on screen (seen in game). When ReShade is found the mod sets `[DEPTH] UseAspectRatioHeuristics=2` ("multiples of resolution", meant for DLSS) through `ReShadeSetConfigValue`, only if it is unset or 1; 0 or 2 chosen by the player are kept. This happens before the game's device exists, so before Generic Depth reads it. Custom render scales that are not whole fractions of the screen (for example 40%) still fail both checks.
- **Menu key vs ReShade:** ReShade reads keys before the game and blocks them while its menu is open, so one key for both menus is unreliable. When ReShade's `[INPUT] KeyOverlay` has no Ctrl / Shift / Alt and matches a menu key, the mod drops that key for the session (or uses Insert, or End if ReShade uses Insert). `relink_hook.ini` is not changed; the log, the start-up toast and the menu say which key to use.
- **Add-on name:** exports `NAME` / `DESCRIPTION` (through `/EXPORT`; they are keywords in a .def file), so ReShade's add-on list shows "Relink Upscaler (relink_hook)".
- **Menu / toast:** green "dxgi.dll (ReShade) detected: DLSS / FSR run underneath it". Also fixed: "Engine sizes not available yet." was shown below the real sizes.
- **Verified (prototype, same hook code):** ReShade 6.7.3 as `dxgi.dll` and as `d3d11.dll`, fake_game: DLSS 148/148, FSR 198/198, fallback with the test switch. Real game with ReShade as `dxgi.dll`, DLSS Performance, MXAO + Vibrance + LumaSharpen: about 19,500 frames upscaled, 0 failures; depth view live and MXAO correct with `UseAspectRatioHeuristics=2`.
- **ASI loaders (real game, a build from before this ReShade work, Ultimate ASI Loader 10.1.2 x64):** loader as `dinput8.dll` + mod as `relink_upscaler.asi`: plugin mode, DLSS 12,670 frames, 0 failed. Loader as `winmm.dll` (the name GBFRelinkFix uses) + mod as `dinput8.dll`: DLSS 5,784 frames, 0 failed. Not tested: the menu key in ASI mode, Reloaded-II's ASI loader, GBFRelinkFix itself.
- **Not verified:** FSR in game under ReShade, co-op / online, ReShade as `d3d11.dll` in game, ReShade newer than 6.7.3, ReShade under Proton.

## v20.2: NVIDIA Smooth Motion no longer crashes the game

- **Report (Nexus):** the game crashed a few seconds after launch with NVIDIA Smooth Motion on, and ran fine with it off. Reproduced on an RTX 5070 Ti: Windows logged an access violation in `ntdll.dll`.
- **Cause, from the crash dump (local symbols):** a stack overflow, about 12,700 nested `H_ResizeBuffers` calls. With Smooth Motion on, `NvPresent64.dll` sits in front of the game's `CreateSwapChainForHwnd` and makes two swapchains through the factory, which is why logs show two swapchain creations 3 ms apart (the v20.2 log names `NvPresent64.dll` as the caller of both). The mod used to patch Present / ResizeBuffers / Present1 / ResizeBuffers1 in the vtable that every swapchain shares, so the second swapchain also ran into the mod's hooks. `NvPresent64` called ResizeBuffers on it. The mod's "original" (dxgi's function, whose code the Steam overlay hooks) led back into the mod's hook, and so on until the stack ran out. The Steam overlay's crash handler then failed on the exhausted stack, which is why the crash was reported in `ntdll`. That the Steam overlay picked up the mod's hook from the shared vtable is inferred from the stack, not seen directly: the dump holds no code memory.
- **Fix:**
  - The game's swapchain gets a private copy of its vtable with only Present (8) and Present1 (22) replaced. The shared vtable is never written, so other layers' swapchains and anyone reading that vtable only see dxgi's own functions.
  - A swapchain created inside another `CreateSwapChain*` call (another layer's own) is left alone and logged. Precaution only: in the real game both Smooth Motion swapchains are created one after the other, and each gets its own copy.
  - No ResizeBuffers hooks any more: the overlay's backbuffer view is created and released within each frame it draws, so the game's resize never finds a reference of ours.
  - Safety net: a Present or factory hook re-entered more than 4 deep on one thread logs "hook cycle" once and drops the call instead of overflowing the stack.
  - The log names the module that created each swapchain and where its Present / Present1 lead ("starts with a jump" when someone has hooked that code).
- **Test:** `test\run_layer.cmd` runs the fake game in a new `layer` mode. A Smooth Motion / Steam overlay style layer hooks dxgi's CreateSwapChainForHwnd / ResizeBuffers / Present code, makes its own swapchain inside the game's, and forwards to whatever the swapchain vtable held when it saw each swapchain. The developer and release builds both pass: the layer's swapchain is left alone and the layer never ends up calling the mod. v20.1 (`run_layer.cmd old <dll>`) loops forever on the first Present (killed after 60 s); in the fake game that is a tail call, so it spins instead of overflowing.
- **Verified in game (RTX 5070 Ti, Smooth Motion on, Steam overlay on):** no crash; both swapchains created by `NvPresent64.dll` get their own vtable copy, the menu draws on the first one, DLSS Performance 1080p -> 4K runs, the menu opens. No "hook cycle" in the log.

## v20.3: DLSS sharpening, frame rate limit, NVIDIA Reflex, AMD Anti-Lag 2, upscaler GPU time

All new options are off by default and live in the menu and in `relink_hook.ini` (`[upscaler] dlss_sharpening`, new section `[latency]`: `fps_limit`, `reflex=off|on|boost`, `antilag2`).

- **DLSS sharpening** (`src/dlss.cpp`): an RCAS compute pass (AMD FSR1's robust contrast-adaptive sharpening, written from `ffx_fsr1.h` FsrRcasF: 0.1875 lobe limit, sharpness `exp2(-(2 - 2 * pct / 100))` as FSR's menu uses) from DLSS's output texture into a second texture, which is then copied over the game's target. It is compiled separately from the depth shader, so if it fails to compile only sharpening is lost. Compute UAV slots are cleared before the SRV is bound (NGX could leave the output bound as a UAV, which would make D3D11 bind a null SRV).
- **Latency** (`src/latency.cpp`), run after each Present of the game's own swapchain (not another layer's, not a failed or test Present):
  - **Frame limiter:** high-resolution waitable timer to 1 ms before the deadline, then a spin. No catch-up bursts: when the game runs slower than the cap the deadline restarts. Frame time is measured start to start.
  - **NVIDIA Reflex** through NVAPI (`nvapi64.dll` from System32, `nvapi_QueryInterface`): `NvAPI_D3D_SetSleepMode` (low latency, boost, minimum frame interval = the frame limit) and `NvAPI_D3D_Sleep` every frame. Latency markers were added later in v20.3 (see below). If the driver refuses SetSleepMode, the mod resets it to off and Reflex stays off for the session. A Sleep error makes the mod's own limiter pace that frame.
  - **AMD Anti-Lag 2** through AMD's DX11 SDK header (`AmdDxExtCreate11` in the driver's `amdxx64.dll`): `Update(enable, maxFPS)` every frame; its maxFPS is the frame limit. On an Update error the mod's own limiter takes over.
  - Both need the game's real D3D11 device (`Hook_RealDevice`, one reference held); without it (another tool wraps D3D11 and the upscalers are off) the menu does not offer them.
- **Upscaler GPU time** (`src/hook.cpp`): D3D11 timestamp queries around each upscaler run (4-slot ring, read back with DONOTFLUSH a few frames late, reset when the device or the upscaler changes). The built-in FSR port reports its own timer instead: when it does not need to keep the game's state it calls `ClearState` before its work, and a timestamp query begun before that read back as ~0.01 ms (seen in game and in the fake game on an RTX 5070 Ti; the D3D11 rule behind it is not confirmed, the measurement is).
- **Tests** (`test/run_latency.cmd`, `test/rcas_check.py`): the fake game without vsync (`FAKE_PRESENT_SYNC=0`), the GPU picked by name (`FAKE_ADAPTER`). Cases: no limit, CPU limit 90, Reflex 90, Reflex Boost, the GPU readout for DLSS / built-in FSR / AMD runtime FSR, sharpening 0 and 60 (the frames are compared with a NumPy reference of the filter: max difference 0.56/255 over 24 frames, sharpness x1.16), and on an AMD GPU a CPU limit of 45 and Anti-Lag 2 (SKIP when the driver does not offer it). The frame rate must be within 6 % of the limit. The windowed flip model still caps at the monitor's refresh rate (120 Hz here), so uncapped cases read 120 fps.
- **Review:** an independent read of the change found no crash, and led to: pacing only the game's own swapchain, holding a reference to the device, clearing compute UAVs before the RCAS SRV, falling back to the CPU limiter on Reflex / Anti-Lag 2 errors, resetting Reflex before giving up, and stronger tests (image check for sharpening, GPU picked by name, Anti-Lag 2 reported as SKIP rather than passed).
- **Verified in game** (RTX 5070 Ti, 120 Hz, DLSS Performance 1080p -> 4K, MSI Afterburner 4.6.6 running, in Seedhollow): 60 fps limit gives 16.67 ms frames; Reflex On and On + Boost accepted by the driver (status read back: low latency on, VRR on); Reflex off hands the limit back to the CPU timer; DLSS sharpening at 100 % doubles the mean edge contrast of the DLSS image (x2.03) with the same average brightness, while the other F8 images (not affected by DLSS sharpening) stay at x0.98 to x1.02; DLSS Quality and preset K, built-in FSR, AMD runtime FSR 3.1.6 and game TAA switch cleanly; 35,859 frames evaluated, 0 failed.
- **Verified in game with RTSS** (RivaTuner Statistics Server 7.3.5 at its default settings, Detours hooking off, plus MSI Afterburner 4.6.6; `RTSSHooks64.dll` loaded in the game; about 40 minutes in Seedhollow): no crash and no exception in the log; the menu draws; DLSS DLAA / Quality / Balanced / Performance / Ultra Performance, presets K / L / M, sharpening 0 / 50 / 100 % and 40+ F8 comparison runs; 60 fps limit via the CPU timer (16.68 ms), then Reflex On (SetSleepMode -> 0, driver status low latency on, limit handed to the driver). Not tested: RTSS's own frame limiter together with the mod's, RTSS's Detours option, whether RTSS's on-screen display shows (not checked).
- **Screenshot finding:** the F8 check compares only the camera; the player character's idle animations (turning away, raising the weapon) can still differ between the four images, so comparison images are picked from runs where the pose matches.
- **Not verified:** Anti-Lag 2 running (only an AMD integrated GPU here, whose driver answers E_NOINTERFACE: the mod reports it as not available and keeps its own limiter), Reflex under Proton (dxvk-nvapi), any input-latency numbers (no measuring hardware: the mod makes no latency claims).

## v20.3 (continued): Intel XeSS, Reflex latency markers, 16x anisotropic filtering, menu help and appearance

- **Intel XeSS** (`src/xess.cpp`, `[xess]` in the ini): XeSS Super Resolution 2.0.2 (`libxess.dll` from the XeSS SDK 3.0.2) through its **D3D12** API. Intel's D3D11 XeSS (`libxess_dx11.dll`) only runs on Intel Arc GPUs; the D3D12 one runs on any GPU with Shader Model 6.4 and DP4a. It runs on a private D3D12 device on the game's adapter, the same bridge as the AMD FSR runtime path: D3D11 copies colour / motion and converts depth into NT-handle shared textures, then D3D11 Signal -> D3D12 Wait, XeSS execute, Signal -> D3D11 Wait, optional RCAS sharpening on the D3D11 side, copy over the game's target. `libxess.dll` is loaded by full path from the mod's folder and must carry Intel's signature (`kVerXess`). Not offered under Wine / Proton (no D3D11 / D3D12 resource sharing there). A missing VC++ runtime (ERROR_MOD_NOT_FOUND) is reported in the menu as such.
  - **Jitter:** engine (x, y) -> XeSS (-x, +y) pixels, the same offset DLSS / FSR get. XeSS rejects jitter outside +-0.5 px with "invalid argument", and one failed execute switched XeSS off for the session. In game the jitter table yields exactly (+-0.5, +-0.5) every 63rd frame, and reading it back from the projection matrix lands a hair past 0.5. Values within 0.52 are now clamped to +-0.5; anything larger (seen on a render-size change) skips that frame and resets the history on the next one. Verified in game: 6,465 frames evaluated at Ultra Quality (2560x1440 -> 3840x2160), 0 skipped, 0 failed, XeSS GPU time 1.69 ms.
  - **GPU time:** for the D3D12-bridge upscalers (AMD FSR runtime, XeSS) the D3D11 timestamp interval also holds the cross-queue wait (measured: up to a whole frame), so the menu shows D3D12 queue timestamps taken around their own work instead.
  - **Tests:** `test/run_latency.cmd` cases `nv_xess` (Balanced, sharpening off), `nv_xess_sharp60`, `nv_xess_custom` (40 %), and an image check (`test/jit_psnr.py`): the XeSS output of the fake game matches its native reference with the best PSNR at zero shift (33.45 dB), so the jitter sign is right. DLSS's best match sits a quarter pixel off in the fake game; that check is report-only.
- **Reflex latency markers** (`src/latency.cpp`): while Reflex is on, `NvAPI_D3D_SetLatencyMarker` at the points the mod can see: SIMULATION_START after Sleep, INPUT_SAMPLE at the first DirectInput / XInput read, SIMULATION_END + RENDERSUBMIT_START at the first ExecuteCommandList on the immediate context (an approximation: the engine's own split isn't known), RENDERSUBMIT_END + PRESENT_START before Present, PRESENT_END after it. Frame IDs strictly increase. "Use markers to optimise" stays off because two of the points are approximate. An error turns the markers off for the session, Reflex stays on. Verified in game: "latency markers on", and the driver returned its latency report (NvAPI_D3D_GetLatency).
- **16x anisotropic filtering** (`[upscaler] anisotropic_16x`, off by default): rides on the mip-bias sampler copies. Material samplers that are already anisotropic (the game uses 2x to 8x) get 16x; trilinear ones become 16x anisotropic. Sampler variants are keyed `mipBias * 2 + af16`. Verified in game (log "16x anisotropic filtering on (material samplers)", F8 images).
- **Menu help and EXPERIMENTAL tags** (`src/overlay.cpp`): a "(?)" after each option with a plain-language tooltip (wrapped at 32 font sizes or 90 % of the screen, whichever is smaller). Options that couldn't be tested here (XeSS on non-NVIDIA cards, FSR 4, the built-in FSR, Anti-Lag 2) show "EXPERIMENTAL - not tested".
- **Menu appearance** (`[menu] text_size` 75..200, `theme` dark | light | classic | high_contrast): `ImGuiStyle::ScaleAllSizes` and `FontScaleDpi` at backbuffer scale x text size; High contrast is black / white / yellow with borders and an opaque background.
- **Menu always on screen:** the window's size is limited to the screen minus a margin (`SetNextWindowSizeConstraints`, horizontal scrollbar allowed), and after `Begin` its position is clamped back inside the screen (logged as "moved back inside the WxH screen"). `test/run_menukey.cmd` case `big` (text size 200 %, High contrast, 3840x2160 test window) checks both. Verified in game at 200 %, dragged to each corner.
- **Shift+F8:** the F8 set plus DLSS sharpening 50 / 100 %, mip bias off and 16x anisotropic filtering, all at the current DLSS level (`Overlay_ForceExtras`). The base images in that set use sharpening 0, mip bias on, the game's filtering.
- **Frame generation (not in the mod):** DLSS Frame Generation and FSR Frame Generation are DirectX 12 / Vulkan only. Tested alongside the mod: Lossless Scaling 3.3, LSFG 4.0 at 2x. RTSS does not hook Lossless Scaling's output window and screenshots don't capture it, so the output rate was counted from ETW instead (`logman` session on `Microsoft-Windows-DXGI`, Present start events per process, no admin rights needed): with the mod's limit at 60 the game presented 60.0 times per second and `LosslessScaling.exe` 120.0. In the same run DLSS evaluated every frame with no failures and the menu took mouse clicks through Lossless Scaling's window. AMD Fluid Motion Frames: not tested.

## Next version: DLSS model choice, NVIDIA app override detection, problem report

- **DLSS model choice** (`src/overlay.cpp`): the 7-entry preset list became two boxes: Model (Automatic, CNN, Transformer, Transformer 2) and Preset (the two presets of that model, the recommended one first). Families from the DLSS SDK 310.9.16 header (`nvsdk_ngx_defs.h`): CNN = E, F; Transformer = K, J; Transformer 2 = M, L. The ini key is unchanged (`dlss_preset=default|K|J|M|L|E|F`), so old settings keep working. The DLSS status line and the "feature created" log line name the model and preset.
- **NVIDIA app override** (`src/dlss.cpp`): a DLSS override in the NVIDIA app ("DLSS Override - Model presets") makes the driver ignore the app's preset hint. NGX reports it only through its log callback, at verbose level, when a feature is created: `Override Reported: ModelPreset, Value: 13, Requested: Yes, Applied: Yes` (driver 621.1). The mod now asks NGX for verbose messages in every build, parses that line (`Dlss_DriverOverridePreset`), shows "The NVIDIA app overrides this: it forces <model>, preset <x>" under the Model box and the real model in the status line, and writes one log line. The release build still writes no other NGX messages except errors. Measured: about 850 NGX messages while a feature is created, none per frame.
  - **Found on the test PC:** the NVIDIA app's global override forced preset M for every mode. With it on, CNN E, Transformer K and Transformer 2 M all measured 3.0 to 3.4 ms GPU at Quality 1440p -> 4K and gave the same image (static-area difference 0.9 of 255 between "CNN" and "Transformer" at Ultra Performance). Every DLSS test of earlier versions on this PC therefore ran preset M, whatever the mod asked for (the earlier "presets K, L and M tested" really means M three times).
  - **Measured with the override off** (NVIDIA app set back to "Use the 3D application setting"; the log then shows no override line), upscaler GPU time from the menu, 120 fps cap, Seedhollow stairs:

    | Model, preset | Quality 1440p -> 4K | Ultra Performance 720p -> 4K |
    |---|---|---|
    | Automatic | 1.52 ms (= Transformer K) | |
    | CNN E | 0.75 - 0.79 ms | 1.11 - 1.19 ms |
    | CNN F | 0.75 - 0.76 ms | |
    | Transformer K | 1.52 - 1.54 ms | 1.82 - 2.06 ms |
    | Transformer J | 1.50 - 1.54 ms | |
    | Transformer 2 M | 3.00 - 3.05 ms | 1.91 - 1.95 ms |
    | Transformer 2 L | 3.85 - 4.01 ms (frame rate fell to 111 - 115) | 1.92 - 2.33 ms |

    Image differences between the models were not judged: the captures were scaled down to about a third of 4K, where the four Ultra Performance images differ by only 1.3 to 1.6 of 255 on the stairs.
- **Problem report** (`src/overlay.cpp`, `SaveReport`): the "Save a problem report" button in Status writes `relink_hook_report.txt` in the game folder: a header (version, Wine/Proton version, GPU, engine sizes, frame rate, upscaler GPU time, DLSS / FSR / XeSS status), `relink_hook.ini`, `relink_hook.log` and `relink_hook.prev.log`. `%USERPROFILE%` (with \ and /), `%USERNAME%` and `%COMPUTERNAME%` are replaced case-insensitively (names shorter than 3 characters are left alone). "Show in folder" starts `explorer.exe /select,` (not offered under Wine / Proton).
  - **Verified in game:** the report was written (368 KB with a developer-build previous log); a test line with the user folder (both slash styles), user name and computer name came out as `<user folder>`, `<user>`, `<computer>`. "Show in folder" was not clicked in the test.
- **Changing the render scale during play** (test for an automatic-resolution feature, not built): DLSS Quality -> Ultra Performance -> Performance in game, frame times from Windows' DXGI present events (ETW). Each change gave two long frames of 19 to 28 ms (normal 8.3 ms), at the same moments as the two DLSS feature re-creations the log shows per change (first the new quality at the old size, then the new size). An automatic resolution would need DLSS created once at the largest size and fed the current size each frame, so nothing is re-created.
- **Ghosting in combat, second test** (Extreme survival quest "Assault Formation!", override off): Siegfried's sword attacks against a wall, DLSS Transformer K and the built-in FSR 3.1.4, both Quality. No visible trail or double image on the sword or the character with either; the swing arcs are the game's own effect. Captures at about half of 4K, single frames: subtle trails would not show. No evidence so far that FSR needs a reactive mask.
- **Ghosting in combat, first test** (quest "Bash the Goblin Hordes", Sundappled Grove): with DLSS (preset M forced by the NVIDIA app) and with the built-in FSR 3.1.4, floating damage numbers and "EXP +5" text showed a faint double image; fire and sword effects showed no obvious trails in the captures. Not determined: whether the game's own TAA does the same (no damage numbers were on screen during the game-TAA captures).
- **Ctrl+F8, everything for the comparison viewer** (`src/hook.cpp` `ShotsTick`, `Overlay_ForceDlssPreset`): 45 steps from the same view, extras fixed as in Shift+F8 (sharpening 0, mip bias on, the game's filtering): the game's TAA at 100 / 67 / 58 / 50 / 33 %, DLSS at each of the 5 levels with each of the 6 presets (CNN E, F, Transformer K, J, Transformer 2 M, L), FSR and XeSS at each level. Files `relink_shots\all__<upscaler>__<level>__<render %>__<variant>.png`. The camera check now keeps up to 64 views (was 4). Test switch `RELINK_HOOK_AUTOSHOTS=2` starts it in the fake game.
  - **Tested in the fake game** (`fake_game.exe dlss`, `RELINK_TEST_FRAMES=30000`): 45 of 45 images written as PNG in 2 min 40 s, none skipped; the log shows one DLSS feature per level and preset (30, each with the requested preset), then the menu's own setting back. Not yet run in the game.
  - **`tools/compare_viewer.py`** turns the set into a static page (`index.html` + WebP images, quality 90): two pickers grouped by upscaler, a draggable divider, step buttons and arrow keys (Shift for the left side), auto-play every 1.5 s, wheel zoom to 1600 % with pixel-sharp scaling from 200 %, drag to pan, the choice kept in the URL (`#l=..&r=..`). Tested over a local web server in the browser: pickers, stepping, play, divider and zoom work. Opened straight from disk the images load in normal browsers, but some embedded viewers block local files.
  - **`tools/compare_anim.py`** writes an animated WebP and GIF with a label per frame: `--set presets` (the six DLSS presets at one level), `upscalers` (game TAA, game upscaling, DLSS, FSR, XeSS at one level) or `levels` (one preset at every level); `--crop` for a detail area. The GIF uses a 256-colour palette per frame with dithering, so fine detail is better judged in the WebP or the viewer.
