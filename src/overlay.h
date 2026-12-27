// relink_hook overlay: in-game settings menu (Dear ImGui) drawn in the swapchain's Present.
// hook.cpp owns the D3D11 context hooks and the render-scale writer; this file owns DXGI/input hooks,
// the menu, and the settings in relink_hook.ini.
#pragma once
#include <windows.h>
#include <d3d11.h>
#include <cstdint>

// Test switches (RELINK_* environment variables) and debug keys (F9 audit, F10 dumps, F11 trace) exist only in the
// developer build (RELINK_DEV, bin\dev\). The release build compiles them to constant false.
#ifdef RELINK_DEV
inline bool DevEnv(const wchar_t* name, wchar_t* buf, DWORD n) { return GetEnvironmentVariableW(name, buf, n) != 0; }
inline bool DevKey(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
#else
inline bool DevEnv(const wchar_t*, wchar_t* buf, DWORD n) { if (buf && n) buf[0] = 0; return false; }
inline bool DevKey(int) { return false; }
#endif

#define RELINK_VERSION "v23.3"

enum Upscaler { kUpDLSS = 0, kUpGameTAA = 1, kUpOff = 2, kUpFSR = 3, kUpAuto = 4, kUpXeSS = 5 }; // Auto: DLSS, else FSR, else game TAA at native (never XeSS)
enum DlssMode { kDlssDLAA = 0, kDlssQuality, kDlssBalanced, kDlssPerformance, kDlssUltraPerf, kDlssCustom, kDlssModeCount };

// Provided by hook.cpp
void Log(const char* fmt, ...);
// Per-frame trace lines: developer build only (the release log stays short enough to attach to a report).
#ifdef RELINK_DEV
#define LogDev(...) Log(__VA_ARGS__)
#else
#define LogDev(...) ((void)0)
#endif
extern wchar_t g_dir[MAX_PATH];
struct HookStatus {
    int renderW, renderH, outputW, outputH;  // engine sizes (0 when the build check failed)
    bool buildOk;                            // render-scale control available
    bool buildRejected;                      // another build of the game, and the mod could not find its way in it: upscalers disabled
    int buildOff;                            // the same because of bad starts. 1: only this time, 2: until there is a new version or the settings are reset, 3: this time, and one of the next starts tries again
    bool buildFound;                         // another build, and the mod has adapted itself (gamefind.cpp)
    bool buildChecking;                      // another build, and the mod does not know yet
    unsigned exeStamp, exeSize;              // which build it is: from the exe's header, 0 when it is the one the mod knows
    bool wrapped;                            // another tool (ReShade, ...) wraps D3D11: upscalers disabled
    wchar_t wrapper[96];                     // its file name, e.g. "dxgi.dll (ReShade)"
    wchar_t under[96];                       // ReShade wraps D3D11 and DLSS / FSR run underneath it (its file name), else empty
    unsigned long long taaDraws;            // TAA draws seen so far
    bool offActive;                          // "Off" is currently replacing the TAA draw
    wchar_t adapter[128];
};
void Hook_GetStatus(HookStatus* s);
unsigned Hook_KnownBuild();                     // the exe's time stamp of the build the mod was made for
void Hook_ForgetTries();                        // after a game update: try again at the next start, even if the last starts ended early
bool Hook_CameraFollows();                      // the game's camera gets the new size at once when the render size changes
void Hook_UpscalerCannot();                     // an upscaler leaves this picture to the game for a reason of its own (no memory, a size it does not take): in an updated game that says nothing against the places found
void Hook_Closing(unsigned message);            // the game's window is being closed (0: the game ends itself)
#ifdef RELINK_DEV
struct ID3D11DeviceContext;
void Hook_ProfFrame(ID3D11DeviceContext* imm);   // developer build: frame boundary for gpuprof.cpp
void Hook_ProfMenu(bool begin);
#else
inline void Hook_ProfMenu(bool) {}
#endif
void Hook_OnPresent();                          // overlay: called at each Present (frame map timing)
const char* Hook_WineVersion();
bool Hook_OlderRtx();                           // the game's GPU is an RTX 20 / 30 card (Turing / Ampere), by its name
unsigned Hook_AdapterVendor();                  // PCI vendor of the game's GPU (0 until the device exists)                 // Wine / Proton version, or nullptr on Windows
bool Hook_WriteDDS(const wchar_t* path, DXGI_FORMAT fmt, UINT w, UINT h, const uint8_t* data, UINT rowPitch);
unsigned long long Hook_EngineFrames();          // frames the game has started (to tell frames added by Smooth Motion)
float Hook_UpscalerGpuMs();                    // upscaler GPU time per frame, ms (smoothed; 0 until measured)
bool Hook_OutputSize(UINT* w, UINT* h);            // the size of the finished picture as the game has it; false: not known
ID3D11Device* Hook_RealDevice();               // the game's D3D11 device once created (real one under ReShade), else null
// Frame generation underneath ReShade: it takes the finished picture from the real swapchain, after ReShade's effects and an HDR
// mod's last step. That swapchain is only touched once frame generation is chosen or was used before (or an HDR mod is there:
// its colour space is set once, at the start). Without any of these, ReShade and the game run as if this did not exist.
bool Hook_FgUnder();                             // ReShade is there and has told us its real objects
void Hook_RsWatch(bool on);                     // this thread's next device: note the real one under ReShade's
void* Hook_RsSeen();
void Overlay_UnderSwapChain(IDXGISwapChain* real, bool gone);
bool Overlay_UnderReady();                       // that swapchain is known and ours
bool Overlay_UnderHdr10();                       // an HDR mod has set that swapchain to HDR10
bool Hook_D3DWrapped();                         // another tool (ReShade, ...) wraps the game's D3D11 objects: no upscaling
bool Hook_D3DBetween();                         // that, or ReShade with the upscalers running underneath it: no frame generation. The game's
                                                // swapchain is ReShade's then, the frame's inputs are not: the generator would get none

// Provided by overlay.cpp
void   Overlay_Init();                          // DllMain: load settings
void   Overlay_TickIatHooks();
void   Overlay_SetPluginMode(bool plugin);      // loaded by another mod loader: reach DirectInput through the game's imports                  // monitor thread: (re)arm exe IAT hooks (dxgi, input)
void   Overlay_OnDevice(ID3D11Device* dev);     // game's real device created: hook its DXGI factory class
HRESULT Overlay_WrapDirectInput(HRESULT hr, LPVOID* out); // DirectInput8Create result: hook device reads
int    Overlay_Upscaler();                      // Upscaler
double Overlay_RenderScale();                   // effective internal render scale (0.33..1) for the current settings
bool   Overlay_AutoRes();                       // automatic resolution is running (DLSS, FSR or XeSS, nothing forced)
bool   Overlay_AutoResConfig(int* targetFps, int* minPct, int* maxPct, double* startScale); // its settings; false = off
float  Overlay_MipBias();                       // texture LOD bias for the current render scale (0 = none)
bool   Overlay_Anisotropic16();                 // 16x anisotropic filtering on the game's material samplers
int    Overlay_DlssPresetValue();               // NVSDK_NGX_DLSS_Hint_Render_Preset_* value (0 = default)
int    Overlay_DlssMode();                      // DlssMode
int    Overlay_DlssSharpenPct();                // sharpening after DLSS: 0 = off, 1..100
int    Overlay_MovingSharpenPct();              // sharpening on moving parts, all upscalers: -1 = same as still, 0..100
int    Overlay_FramesShown();                   // frames shown per game frame: 2 with NVIDIA Smooth Motion, else 1
bool   Overlay_SkipGamePasses();                // [upscaler] skip_game_passes
void   Overlay_OwnSwapChains(bool on);          // this thread makes swapchains for frame generation now: the creation hooks leave them alone
void   Overlay_PassThroughThread();             // this thread presents for frame generation: the Present hooks do nothing on it
double Overlay_RefreshHz();                      // of the screen the game's window is on
int    Overlay_FpsLimit();                      // frame rate limit, 0 = off
int    Overlay_ReflexMode();                    // ReflexMode (latency.h)
bool   Overlay_AntiLag2();                      // AMD Anti-Lag 2 on
void   Overlay_ForceDlssMode(int mode);         // resolution audit: temporary DLSS mode (-1 = the menu setting); not saved
// comparison screenshots: temporary upscaler (-1 = the menu setting), its quality level (DlssMode values, also
// used for FSR) and the game-TAA render scale in percent; not saved
void   Overlay_ForceUpscaler(int upscaler, int level, int taaPct);
void   Overlay_ForceExtras(int dlssSharpPct, int mipBias, int af16); // with Shift: temporary sharpening / mip bias / 16x filtering (-1 = menu)
void   Overlay_ForceDlssPreset(int idx);       // with Ctrl: temporary DLSS preset, ini index 0..6 (default,K,J,L,M,F,E); -1 = menu
int    Overlay_MenuQualityLevel();              // DlssMode of the menu's DLSS / FSR quality (Quality if neither is selected)
double Overlay_LevelScale(int upscaler, int level); // render scale of a quality level for DLSS / FSR / XeSS
struct DlssCalib {                              // menu "DLSS calibration" switches
    bool flipJitX, flipJitY, flipMvX, flipMvY, noJitter;
    int depthMode;                              // 0 auto-detect, 1 standard, 2 reversed
    int jitterFrameOffset;                      // added to the engine's jitter index (-1..1)
};
void   Overlay_GetDlssCalib(DlssCalib* c);       // shared by DLSS and FSR
struct FsrSettings {
    int mode;                                   // DlssMode indices (kDlssDLAA = FSR Native AA)
    int sharpenPct;                             // 0 = off, 1..100 = RCAS sharpness
    char version[48];                           // "auto" or a version name offered by the AMD runtime
    bool srgb;                                  // colour input is perceptual (gamma) rather than linear
    float camNear, camFar, fovDeg;              // the game's camera in normal play (0.1, 30000, 50), not read live
    int backend;                                // kFsrBackend*
    float shadingChangeScale;                   // "Reduce ghosting": FSR 3.1 fShadingChangeScale (1 = AMD's default)
};
enum { kFsrBackendAuto, kFsrBackendAmd, kFsrBackendBuiltin };
int    Overlay_FsrBackend();                    // the [fsr] backend setting alone (does not resolve the automatic upscaler)
void   Overlay_GetFsrSettings(FsrSettings* s);
bool   Overlay_MenuOpen();
void   Overlay_AvoidMenuKey(int vk);            // ReShade's menu key (no modifiers): the mod's menu uses another key this session
int    Overlay_ShotKey(const char** label);   // [menu] screenshot_key: virtual key of the comparison screenshots and its name; 0 = none
const char* Overlay_MenuKeyName();              // [menu] menu_key as shown to the user, e.g. "Insert" or "Insert or Home"

// Hook of one function the game's exe imports (its IAT slot). Used by overlay.cpp, hook.cpp and steptrace.cpp.
struct IatHook { const char* dll; const char* func; void* hook; void* orig; bool logged; };
bool   PatchExeIat(IatHook& h);                 // true when the slot points to the hook
