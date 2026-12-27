// relink_hook frame generation (off by default, switched in the menu at any time; needs extra DLLs): see framegen.cpp.
#pragma once
#include "dlss.h"
#include "verify.h"
#include <dxgi1_5.h>

using FgCreateFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*,
                                               IDXGIOutput*, IDXGISwapChain1**);
enum FgKind { kFgOff, kFgXe, kFgDlss, kFgFsr, kFgKinds }; // Intel XeSS-FG / NVIDIA DLSS-FG / AMD FSR frame generation
const char* FrameGen_Key(int kind);              // its name in relink_hook.ini: off, xefg, dlssg, fsrfg
FgKind FrameGen_FromKey(const char* key);        // anything else: kFgOff
// Why it does not run, for the menu (overlay.cpp has the sentences). The log has the details.
enum FgWhy { kFgNone, kFgFiles, kFgSignature, kFgRuntime, kFgVersion, kFgProton, kFgWrapped, kFgSmoothMotion, kFgFullscreen, kFgFormat, kFgCard, kFgMemory, kFgError, kFgWhyCount };
struct FgStatus {
    bool active, generating;                     // it is on; it adds pictures now (not without an upscaler, while loading, ...)
    bool starting;                               // it gets ready on a thread of its own, the game goes on meanwhile
    bool exclusive;                              // exclusive full screen: nothing is added there
    float real, shown;                           // frames per second drawn by the game / shown, over about 2 s (0 = not known yet)
    float lagMs;                                 // DLSS-FG and FSR: start of a frame of the game to its picture handed to the display (0 = not measured)
    int most;                                    // the highest limit for the game's own frames that this screen (or the driver's own limit) can show, 0 = not known yet
    int hintFps;                                 // above 0: another limit or a busy card holds it below its own limit; this limit would mean less delay
    FgWhy why; FgKind kind;                      // not active although chosen: why, and for which one that holds
};
void FrameGen_Choose(int kind, int fpsLimit);    // overlay: the player's choice, when the settings file is read and at every Present; a change acts with that Present
void FrameGen_UsedLast(int kind);                // overlay, before the game makes its swapchain: gets ready while the game loads, so it comes at once when it is switched on
FgKind FrameGen_Kind();                          // the choice, whether it runs or not
bool FrameGen_Wanted();
bool FrameGen_FilesMissing(int kind);            // a file this generator needs is not next to the mod
// overlay: the game's CreateSwapChainForHwnd. False: create the normal one (always, unless RELINK_TEST_FG_LAYER=0; then true:
// *out is the stand-in swapchain, or a normal one that was made on the way). orig: the unhooked function.
bool FrameGen_CreateSwapChain(FgCreateFn orig, IDXGIFactory2* f, IUnknown* dev, HWND w, const DXGI_SWAP_CHAIN_DESC1* d,
                              const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fd, IDXGIOutput* o, IDXGISwapChain1** out);
// overlay: around the game's own Present. True: this frame was shown in the window over the game's (*hr), its own Present must not run.
bool FrameGen_Present(IDXGISwapChain* game, UINT sync, UINT flags, HRESULT* hr);
void FrameGen_BeforeEffects(IDXGISwapChain* sc);    // see fgunder.h: the game's finished picture, ReShade has not touched it yet
bool FrameGen_MayRun();                          // chosen, or used before and ready to be switched on again
void FrameGen_Presented();                       // its own Present has run
double FrameGen_RefreshHz(HWND w);               // of the screen this window is on
bool FrameGen_Active();                          // it is on (no Reflex / Anti-Lag 2 then)
bool FrameGen_Starting();                        // it will be in a moment
FgKind FrameGen_Running();                       // the one that is on, else kFgOff
int  FrameGen_RealLimit();                       // while it adds pictures: the limit for the game's own frames per second, else 0
float FrameGen_GpuMs();                          // its GPU time per frame of the game, outside Direct3D 11 (0 = none)
void FrameGen_GetStatus(FgStatus* s);            // menu
// hook: immediate context, in execution order (as Dlss_Capture / Dlss_Run). view / proj: the frame's matrices from the
// game's view constants (row by row, column vectors), or null.
void FrameGen_Capture(ID3D11DeviceContext* imm, const DlssCapture& c, const float* view, const float* proj, bool preserveState);
void FrameGen_HudLess(ID3D11DeviceContext* imm, ID3D11Resource* output); // the upscaler's output, before the HUD is drawn
void FrameGen_OnRenderSubmit();                  // hook: ExecuteCommandList on the immediate context
void FrameGen_OnFrameStart();                    // overlay: after Present and the frame rate limiter
// for the generators: loads one checked library next to the mod
HMODULE FrameGen_Load(VerifyFile f, const wchar_t* file, char* why, size_t n, FgWhy* plain);
