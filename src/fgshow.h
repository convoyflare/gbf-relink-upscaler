// relink_hook frame generation with a generator that only makes the picture in between, NVIDIA's (dlssg.cpp) or AMD's
// (fsrfg.cpp): everything around it, see fgshow.cpp. Used by framegen.cpp.
#pragma once
#include "framegen.h"
#include <d3d12.h>
#include <dxgi1_6.h>
#include <cstdint>

// How long to wait for a graphics card that gives no answer. Another program can keep it busy for seconds (one that loads a scene to render took
// it for 2.3 s in a play session): no reason to stop. A lost device is noticed at once.
constexpr DWORD kFgPatience = 10000;

struct FgFrame {
    ID3D12Resource *final, *depth, *motion, *hudless; // all in state COMMON; hudless may be null
    ID3D12Resource* solid;                       // how solid the HUD is, see fgunder.h; may be null
    UINT w, h; DXGI_FORMAT fmt;                  // size and format of the picture (R10G10B10A2: HDR10); filled in by FgShow_Evaluate
    UINT renderW, renderH, maxW, maxH;           // the used part of depth / motion (top left); the whole of them, the largest render size
    float mvX, mvY;                              // motion * this = pixels of the render size, from this frame to the one before
    float jx, jy, frameMs; bool reset;           // frameMs: time since the frame before; reset: does not follow on from it
    const float *view, *proj;                    // row vectors, without jitter; null = not known
    bool anySize;                                // the render size will change often (automatic resolution)
    int depthReversed;                           // 0 / 1, -1 = take it from proj
    bool still;                                  // the game shows its last frame again: nothing moves, whatever the motion vectors say
};
struct FgCamera {
    bool known, reversed;                        // known: from the frame's matrices, else placeholders; reversed: depth 1 is near
    float right[3], up[3], fwd[3], pos[3], zNear, zFar, fovV, aspect;
    float viewToClip[4][4], clipToView[4][4], clipToPrev[4][4], prevToClip[4][4]; // row vectors; the last two: this frame <-> the one before
};

// A generator. NVIDIA's shares its library with DLSS: see NgxGuard in dlss.h.
struct FgMaker {
    const char* name;                            // for the log
    // Its file, its library, can the card do it. Once per session, on any thread.
    bool (*init)(ID3D12Device* dev, ID3D12CommandQueue* q, char* why, size_t n, FgWhy* plain);
    // Records one picture between the last call's and this one's into cl. color, depth and motion are readable by compute
    // shaders, out is writable. *reset, in: this frame follows on from nothing; out: also when the generator was made anew.
    bool (*make)(ID3D12GraphicsCommandList* cl, const FgFrame& f, ID3D12Resource* color, ID3D12Resource* out, bool* reset, char* why, size_t n);
    // Makes it for frames of these sizes, on any thread, so that the first of them does not have to wait for it.
    bool (*prepare)(const FgFrame& f, char* why, size_t n);
    void (*release)(bool off);                   // lets go of it, the card is done with it; off: switched off, else made again with the next frame
};
extern const FgMaker kMakeDlss, kMakeFsr;
bool FgDlss_Kept();                              // NVIDIA's is still there although it is switched off, see Release in dlssg.cpp
void FgDlss_Forget();                            // lets go of it; NGX is busy for up to 0.1 s
struct FgShowStats { uint64_t shown, added; double lagMs; int lagN; double lateMs; int lateN; }; // since the last call; lag: frame start to its real picture; late: picture against its planned time

bool FgShow_Ready(ID3D12Device* dev, char* why, size_t n); // what every start needs and can be made before; FgShow_Start does it otherwise
bool FgShow_Start(const FgMaker* m, ID3D12Device* dev, ID3D12CommandQueue* q, ID3D12Fence* qFence, FgCreateFn create, IDXGIFactory2* f, HWND w, const DXGI_SWAP_CHAIN_DESC1& d,
                  int slots, IDXGISwapChain3** sc, char* why, size_t n);
bool FgShow_Prepare(FgFrame f, char* why, size_t n); // see FgMaker
bool FgShow_Resize(UINT w, UINT h, DXGI_FORMAT f);              // everything idle: the added pictures' textures; the generator is made again with the next frame
// Records the making of slot's added picture into cl.
bool FgShow_Evaluate(ID3D12GraphicsCommandList* cl, int slot, FgFrame f, bool* added, char* why, size_t n); // added: it follows on from the frame before, show it
// The pictures of a slot are ready when qFence reaches ready: show the added one (if any), half a frame later the real one.
void FgShow_Queue(int slot, ID3D12Resource* final, UINT64 ready, bool added, UINT sync, UINT flags, double frameMs, double startMs);
bool FgShow_WaitSlot(int slot, DWORD ms);        // its pictures have been shown
double FgShow_ReadyAt(UINT64 ready);             // when the card was done with it (ms, as NowMs), 0 = not known
bool FgShow_WaitIdle(DWORD ms);
HRESULT FgShow_Result();                         // the first failed Present, else S_OK
void FgShow_Stats(FgShowStats* s);
void FgShow_Stop();
#ifdef RELINK_DEV
void FgShow_DumpNext(ID3D12Resource* readback);      // the next added picture also goes there
void FgTrace_Add(int kind, IDXGISwapChain* sc);      // after a Present: 0 the game's own, 1 added, 2 real
void FgTrace_Write(const wchar_t* path);
#endif                              // before the swapchain is released
// for the generators
bool FgShow_Drain();                             // waits until the card has done everything framegen.cpp's queue got so far
void FgShow_Camera(const FgFrame& f, bool reset, FgCamera* c); // once per frame
