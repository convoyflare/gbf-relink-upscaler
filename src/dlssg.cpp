// relink_hook DLSS Frame Generation ([framegen] mode=dlssg): NVIDIA's nvngx_dlssg.dll through NGX. GeForce RTX 40 and newer. NGX
// only makes the picture in between; fgshow.cpp does the rest.
#define WIN32_LEAN_AND_MEAN
#include "fgshow.h"
#include "overlay.h"
#include "verify.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#pragma warning(push, 3)
#include "nvsdk_ngx.h"
#include "nvsdk_ngx_helpers_dlssg_d3d.h"
#pragma warning(pop)

namespace {
NVSDK_NGX_Parameter* g_params = nullptr;
NVSDK_NGX_Handle* g_feature = nullptr;
struct Key { UINT w, h, rw, rh; bool dyn; DXGI_FORMAT fmt; } g_key{};
int g_sizes = 0;                                 // changes of the render size: from the first on, one generator for every size
ID3D12Device* g_dev = nullptr;
double VideoMb()                                 // what this program uses of the card's memory
{
    static IDXGIAdapter3* a = [] { IDXGIFactory4* f = nullptr; IDXGIAdapter3* r = nullptr; if (SUCCEEDED(CreateDXGIFactory2(0, __uuidof(IDXGIFactory4), (void**)&f))) { f->EnumAdapterByLuid(g_dev->GetAdapterLuid(), __uuidof(IDXGIAdapter3), (void**)&r); f->Release(); } return r; }();
    DXGI_QUERY_VIDEO_MEMORY_INFO i{}; if (a) a->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &i);
    return (double)i.CurrentUsage / 1048576.0;
}
ID3D12CommandQueue* g_q = nullptr;               // framegen.cpp's
ID3D12CommandAllocator* g_alloc = nullptr; ID3D12GraphicsCommandList* g_cl = nullptr; // for the making of the generator

// Developer build only: NGX looks in many places and calls each miss an error, with the whole path.
void NVSDK_CONV NgxNote(const char* msg, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature)
{
    static std::atomic<int> n{ 0 };
    if (!msg || (!strstr(msg, "rror") && !strstr(msg, "ail")) || n++ >= 12) return;
    LogDev("DLSS-FG NGX: %.300s", msg);
}

void ReleaseFeature()
{
    if (!g_feature) return;
    FgShow_Drain();
    NVSDK_NGX_D3D12_ReleaseFeature(g_feature); g_feature = nullptr;
}

bool MakeFeature(const Key& k, char* why, size_t n)
{
    LARGE_INTEGER t0, t1, qf; QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&t0);
    ReleaseFeature();
    const double mb = VideoMb();
    HRESULT hr = S_OK;
    if (!g_cl) {                                 // kept for the session
        if (!g_alloc) hr = g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&g_alloc);
        if (SUCCEEDED(hr)) hr = g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc, nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&g_cl);
        if (SUCCEEDED(hr)) hr = g_cl->Close();
    }
    if (SUCCEEDED(hr)) hr = FgShow_Drain() ? g_alloc->Reset() : E_FAIL;
    if (SUCCEEDED(hr)) hr = g_cl->Reset(g_alloc, nullptr);
    if (FAILED(hr)) { snprintf(why, n, "DLSS-FG start list (0x%08X)", (unsigned)hr); return false; }
    NVSDK_NGX_DLSSG_Create_Params cp{};
    cp.Width = k.w; cp.Height = k.h; cp.NativeBackbufferFormat = k.fmt; cp.RenderWidth = k.rw; cp.RenderHeight = k.rh; cp.DynamicResolutionScaling = k.dyn;
    const NVSDK_NGX_Result r = NGX_D3D12_CREATE_DLSSG(g_cl, 1, 1, &g_feature, g_params, &cp);
    hr = g_cl->Close();
    if (NVSDK_NGX_FAILED(r) || !g_feature || FAILED(hr)) { g_feature = nullptr; snprintf(why, n, "DLSS-FG could not be created (0x%08X)", (unsigned)r); return false; }
    ID3D12CommandList* l[] = { g_cl }; g_q->ExecuteCommandLists(1, l);
    g_key = k;
    QueryPerformanceCounter(&t1);
    Log("frame generation: DLSS-FG made for %ux%u, render size %ux%u%s, in %.0f ms, %.0f MB", k.w, k.h, k.rw, k.rh, k.dyn ? " (any size)" : "", (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)qf.QuadPart, VideoMb() - mb);
    return true;
}

bool Fresh(const Key& k) { return !g_feature || k.fmt != g_key.fmt || k.w != g_key.w || k.h != g_key.h || (!g_key.dyn && (k.dyn || k.rw != g_key.rw || k.rh != g_key.rh)); } // another one is needed

bool Prepare(const FgFrame& f, char* why, size_t n)
{
    const Key k{ f.w, f.h, f.renderW, f.renderH, f.anySize || g_sizes > 0, f.fmt };
    if (!Fresh(k)) return true;                  // still there
    Dlss_StepAside(true);                        // up to 0.25 s at 4K; whoever asked for the start ends it
    NgxGuard g;
    return MakeFeature(k, why, n);
}

bool Make(ID3D12GraphicsCommandList* cl, const FgFrame& f, ID3D12Resource* color, ID3D12Resource* out, bool* reset, char* why, size_t n)
{
    NgxGuard ngx;                                // DLSS may run at the same time: NVIDIA wants every call into NGX synchronized
    Key k{ f.w, f.h, f.renderW, f.renderH, f.anySize || g_sizes > 0, f.fmt };
    if (g_feature && (k.rw != g_key.rw || k.rh != g_key.rh) && !g_key.dyn) { ++g_sizes; k.dyn = true; } // making it takes up to 0.1 s: not at every change
    const bool fresh = Fresh(k);
    if (fresh && !MakeFeature(k, why, n)) return false;
    *reset |= fresh;
    FgCamera c; FgShow_Camera(f, *reset, &c);
    NVSDK_NGX_D3D12_DLSSG_Eval_Params e{}; e.pBackbuffer = color; e.pDepth = f.depth; e.pMVecs = f.motion; e.pOutputInterpFrame = out;
    NVSDK_NGX_DLSSG_Opt_Eval_Params p{};         // everything else 0
    p.multiFrameCount = p.multiFrameIndex = 1; p.minRelativeLinearDepthObjectSeparation = 40.0f;
    memcpy(p.cameraViewToClip, c.viewToClip, sizeof(c.viewToClip)); memcpy(p.clipToCameraView, c.clipToView, sizeof(c.clipToView));
    memcpy(p.clipToPrevClip, c.clipToPrev, sizeof(c.clipToPrev)); memcpy(p.prevClipToClip, c.prevToClip, sizeof(c.prevToClip));
    for (int i = 0; i < 4; ++i) p.clipToLensClip[i][i] = 1;
    memcpy(p.cameraRight, c.right, sizeof(c.right)); memcpy(p.cameraUp, c.up, sizeof(c.up)); memcpy(p.cameraFwd, c.fwd, sizeof(c.fwd)); memcpy(p.cameraPos, c.pos, sizeof(c.pos));
    p.cameraNear = c.zNear; p.cameraFar = c.zFar; p.cameraFOV = c.fovV; p.cameraAspectRatio = c.aspect; p.depthInverted = c.reversed;
    p.mvecScale[0] = f.still ? 0 : f.mvX; p.mvecScale[1] = f.still ? 0 : f.mvY; p.jitterOffset[0] = f.jx; p.jitterOffset[1] = f.jy;
    p.colorBuffersHDR = f.fmt == DXGI_FORMAT_R10G10B10A2_UNORM;
    p.cameraMotionIncluded = true; p.reset = *reset;
    p.mvecsSubrectSize.Width = p.depthSubrectSize.Width = f.renderW; p.mvecsSubrectSize.Height = p.depthSubrectSize.Height = f.renderH;
    const NVSDK_NGX_Result r = NGX_D3D12_EVALUATE_DLSSG(cl, g_feature, g_params, &e, &p);
    if (NVSDK_NGX_FAILED(r)) { snprintf(why, n, "DLSS-FG refused a frame (0x%08X)", (unsigned)r); return false; }
    return true;
}

// Making it takes 0.1 to 0.25 s and letting go of it nearly as long, and NGX must not be used by anybody else then: DLSS would have
// to step aside each time the player switches. So it stays when it is switched off, until DLSS pauses (FgDlss_Forget).
void Release(bool off) { if (off) g_sizes = 0; else FgDlss_Forget(); }

bool StartNgx(char* why, size_t n)
{
    Dlss_StepAside(true);                        // two seconds, once; whoever asked for the start ends it
    NgxGuard g;                                  // DLSS may start or run at the same time
    LARGE_INTEGER t0, t1, t2, qf; QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&t0);
    static const wchar_t* paths[1]; paths[0] = g_dir;
    NVSDK_NGX_FeatureCommonInfo fi{};
    fi.PathListInfo.Path = paths; fi.PathListInfo.Length = 1;
    fi.LoggingInfo.LoggingCallback = &NgxNote; fi.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON; fi.LoggingInfo.DisableOtherLoggingSinks = true;
    NVSDK_NGX_Result r = NVSDK_NGX_D3D12_Init_with_ProjectID("6d1b5c7e-1f0a-4c55-9a3e-2b7f4e8d9c01", NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", g_dir, g_dev, &fi);
    if (NVSDK_NGX_FAILED(r)) { snprintf(why, n, "NGX for Direct3D 12 did not start (0x%08X): an NVIDIA RTX card and a current driver are needed", (unsigned)r); return false; }
    QueryPerformanceCounter(&t1);
    r = NVSDK_NGX_D3D12_GetCapabilityParameters(&g_params);
    QueryPerformanceCounter(&t2);
    unsigned most = 0; if (!NVSDK_NGX_FAILED(r) && g_params) g_params->Get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &most);
    LogDev("DLSS-FG: NGX start %.0f ms, what the card can do %.0f ms; at most %u added pictures between two", (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)qf.QuadPart, (double)(t2.QuadPart - t1.QuadPart) * 1000.0 / (double)qf.QuadPart, most);
    int ok = 0, drv = 0, res = 0;
    if (!NVSDK_NGX_FAILED(r) && g_params) {
        NVSDK_NGX_Parameter_GetI(g_params, NVSDK_NGX_Parameter_FrameGeneration_Available, &ok);
        NVSDK_NGX_Parameter_GetI(g_params, NVSDK_NGX_Parameter_FrameGeneration_NeedsUpdatedDriver, &drv);
        NVSDK_NGX_Parameter_GetI(g_params, NVSDK_NGX_Parameter_FrameGeneration_FeatureInitResult, &res);
    }
    if (!ok) { snprintf(why, n, "DLSS Frame Generation is not available (0x%08X%s): it needs a GeForce RTX 40 or newer", (unsigned)res, drv ? ", driver update needed" : ""); return false; }
    return true;
}

bool Init(ID3D12Device* dev, ID3D12CommandQueue* q, char* why, size_t n, FgWhy* plain)
{
    static int state = 0; static char failed[240] = ""; // 0 not tried, 1 ready, 2 failed: tried once
    if (state == 1) return true;
    *plain = kFgFiles;
    if (Verify_Missing(kVerDlssg)) { snprintf(why, n, "nvngx_dlssg.dll is not next to the mod"); return false; }
    *plain = kFgSignature;
    { char v[200]; if (!Verify_Wait(kVerDlssg, v, sizeof(v))) { snprintf(why, n, "%s", v); return false; } }
    *plain = kFgCard;
    g_dev = dev; g_q = q;
    if (!state) state = StartNgx(failed, sizeof(failed)) ? 1 : 2;
    if (state == 2) snprintf(why, n, "%s", failed);
    return state == 1;
}
} // namespace

bool FgDlss_Kept() { return g_feature != nullptr; }
void FgDlss_Forget()
{
    if (!g_feature) return;
    FgShow_Drain();                              // before the lock: that can take a frame
    [[maybe_unused]] const double mb = VideoMb();
    { NgxGuard g; ReleaseFeature(); }
    LogDev("frame generation: DLSS-FG let go of, %.0f MB", mb - VideoMb());
}

const FgMaker kMakeDlss = { "DLSS-FG", Init, Make, Prepare, Release };
