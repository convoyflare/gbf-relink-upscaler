// relink_hook DLSS: NGX (DLSS Super Resolution) on the game's immediate context.
// hook.cpp marks two points in the game's command stream (see hook.cpp "DLSS markers"); both run on the
// immediate context in execution order:
//   right after the TAA draw  -> Dlss_Capture: copy colour / motion, convert depth, remember jitter
//   right after the TUP draw  -> Dlss_Run: evaluate with the last capture and overwrite the TUP output
//   (native render size: both right after the TAA draw, the output being the TAA output)
#pragma once
#include <windows.h>
#include <d3d11.h>

struct DlssCapture {
    ID3D11Resource* color;              // TAA colour input (RGBA8, render size)
    ID3D11ShaderResourceView* depthSrv; // current depth (R32_FLOAT_X8X24 view), converted to R32_FLOAT here
    ID3D11Resource* motion;             // R16G16 float, render size, UV units (prev = cur - mv)
    UINT renderW, renderH;
    float jitterX, jitterY;             // engine jitter in render pixels = view-cb NDC jitter * size / 2 (table: Halton - 0.5)
    bool reset;
    UINT maxW, maxH;                    // largest render size (the output size; 0 = unknown). With automatic resolution the
                                        // upscalers size their inputs to it once, so a render-size change re-creates nothing
};

// NGX is not thread-safe, and DLSS-FG starts on a thread of its own while the game loads: every start and every use of DLSS
// takes this, after the immediate context's lock.
struct NgxGuard { NgxGuard(); ~NgxGuard(); NgxGuard(const NgxGuard&) = delete; NgxGuard& operator=(const NgxGuard&) = delete; };
void Dlss_StepAside(bool on);                               // for a start that keeps NGX busy for seconds: the game's TAA shows the picture meanwhile
bool Dlss_Aside();                                         // that is so now: do not start or let go of DLSS, it would wait
bool Dlss_Tried();                                         // Dlss_EnsureInit has run
bool Dlss_EnsureInit(ID3D11Device* dev);                   // NGX init on first use; false if unavailable
bool Dlss_Ready();
bool Dlss_Failed();                                        // tried and unavailable (no RTX GPU, driver, NGX error)                                         // init succeeded and no runtime failure
// preserveState: run inside a private device-context state (the caller needs the immediate state kept); otherwise
// the immediate context is left cleared (ClearState), as after ExecuteCommandList(..., FALSE).
bool Dlss_Capture(ID3D11DeviceContext* imm, const DlssCapture& c, bool preserveState);
bool Dlss_Run(ID3D11DeviceContext* imm, ID3D11Resource* output, bool preserveState); // false: no capture or failure
void Dlss_ReleaseFeature();                                // free the feature (DLSS not selected any more)
bool Dlss_AutoRange(double* minScale, double* maxScale);   // render-scale range the automatic-resolution feature accepts
void Dlss_GetStatus(char* buf, size_t n);                  // one-line status for the menu
int  Dlss_AutoPreset();                                    // what the menu's Automatic model uses here (0 = left to NVIDIA)
int  Dlss_DriverOverridePreset();                         // preset forced by the NVIDIA app's DLSS override (0 = none)
