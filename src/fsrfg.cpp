// relink_hook AMD FSR frame generation ([framegen] mode=fsrfg): amd_fidelityfx_framegeneration_dx12.dll (FidelityFX SDK 2.4.0).
// It only makes the picture in between here; fgshow.cpp does the rest. AMD's own swapchain, which would show the pictures, is
// not used (NO_SWAPCHAIN_CONTEXT_NOTIFY). The file holds two generators and picks one for the card by itself:
//   3.1   calculated, for the cards of every maker
//   4.0   an AI model, for Radeon RX 9000 and newer. Never tried: no such card here
// AMD's loader is not used either: the file offers the same functions, and nothing is shared with the FSR upscaler (fsr.cpp).
#define WIN32_LEAN_AND_MEAN
#include "fgshow.h"
#include "overlay.h"
#include "verify.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#pragma warning(push, 3)
#include "ffx_api.h"
#include "dx12/ffx_api_dx12.h"
#include "ffx_framegeneration.h"
#pragma warning(pop)

namespace {
PfnFfxCreateContext pCreate = nullptr; PfnFfxDestroyContext pDestroy = nullptr; PfnFfxConfigure pConfigure = nullptr;
PfnFfxQuery pQuery = nullptr; PfnFfxDispatch pDispatch = nullptr;
ID3D12Device* g_dev = nullptr;
constexpr int kMaxVersions = 8;
uint64_t g_ids[kMaxVersions] = {}; const char* g_names[kMaxVersions] = {}; int g_versions = 0; // the generators this card can use
ffxContext g_ctx = nullptr;
struct Key { UINT w, h, rw, rh; uint32_t flags; DXGI_FORMAT fmt; bool operator==(const Key& o) const { return fmt == o.fmt && w == o.w && h == o.h && rw == o.rw && rh == o.rh && flags == o.flags; } } g_key{};
uint64_t g_frame = 0;                            // rises by one per picture, any other step counts as a break

#ifdef RELINK_DEV
void Note(uint32_t type, const wchar_t* msg)
{
    static std::atomic<int> n{ 0 };
    if (msg && n++ < 20) Log("FSR-FG, AMD's %s: %.300ls", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", msg);
}
#endif

void Release(bool)
{
    if (!g_ctx) return;
    FgShow_Drain();
    const ffxReturnCode_t r = pDestroy(&g_ctx, nullptr); g_ctx = nullptr;
    if (r != FFX_API_RETURN_OK) Log("frame generation: FSR-FG shutdown -> %u", r);
}

bool MakeContext(const Key& k, char* why, size_t n)
{
    Release(false);
    ffxCreateBackendDX12Desc be{}; be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12; be.device = g_dev;
    ffxCreateContextDescFrameGenerationVersion ver{}; ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION; ver.version = FFX_FRAMEGENERATION_VERSION; ver.header.pNext = &be.header;
    ffxOverrideVersion ov{}; ov.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION; ov.header.pNext = &ver.header;
    ffxCreateContextDescFrameGeneration cd{}; cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION; cd.header.pNext = &ver.header;
    cd.flags = k.flags; cd.displaySize = { k.w, k.h }; cd.maxRenderSize = { k.rw, k.rh }; cd.backBufferFormat = k.fmt == DXGI_FORMAT_R10G10B10A2_UNORM ? FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM : FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
    LARGE_INTEGER t0, t1, f; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
    const ffxReturnCode_t first = pCreate(&g_ctx, &cd.header, nullptr);
    if (first != FFX_API_RETURN_OK) {            // AMD's own choice does not work: the others in turn
        g_ctx = nullptr; cd.header.pNext = &ov.header;
        for (int i = 0; i < g_versions && !g_ctx; ++i) { ov.versionId = g_ids[i]; if (pCreate(&g_ctx, &cd.header, nullptr) != FFX_API_RETURN_OK) g_ctx = nullptr; }
        if (!g_ctx) { snprintf(why, n, "FSR-FG could not be created (%u)", first); return false; }
    }
    QueryPerformanceCounter(&t1);
    g_key = k;
    ffxQueryGetProviderVersion pv{}; pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    const bool named = pQuery(&g_ctx, &pv.header) == FFX_API_RETURN_OK && pv.versionName;
    FfxApiEffectMemoryUsage mem{}; ffxQueryDescFrameGenerationGetGPUMemoryUsage mq{}; mq.header.type = FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE; mq.gpuMemoryUsageFrameGeneration = &mem;
    if (pQuery(&g_ctx, &mq.header) != FFX_API_RETURN_OK) mem = {};
    Log("frame generation: FSR-FG %s made for %ux%u, render size up to %ux%u, in %.0f ms, %.0f MB%s", named ? pv.versionName : "?", k.w, k.h, k.rw, k.rh,
        (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart, (double)mem.totalUsageInBytes / 1048576.0, first != FFX_API_RETURN_OK ? " (not AMD's first choice, which failed)" : "");
    return true;
}

Key KeyFor(const FgFrame& f, const FgCamera& c)
{
    uint32_t flags = (c.reversed ? FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED : 0) | (c.known && c.zFar > 9e5f ? FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE : 0);
    if (g_ctx && !c.known && f.depthReversed < 0) flags = g_key.flags; // a frame without a camera says nothing about the depth
    flags &= ~(uint32_t)FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE; if (f.fmt == DXGI_FORMAT_R10G10B10A2_UNORM) flags |= FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE;
#ifdef RELINK_DEV
    static const bool check = [] { wchar_t ev[4]; return DevEnv(L"RELINK_TEST_FG_LOG", ev, 4) && ev[0] == L'1'; }();
    if (check) flags |= FFX_FRAMEGENERATION_ENABLE_DEBUG_CHECKING;
#endif
    return Key{ f.w, f.h, f.maxW, f.maxH, flags, f.fmt }; // any render size up to the largest one: no new generator for automatic resolution
}

bool Prepare(const FgFrame& f, char* why, size_t n)
{
    FgCamera c; FgShow_Camera(f, true, &c);
    return MakeContext(KeyFor(f, c), why, n);
}

bool Make(ID3D12GraphicsCommandList* cl, const FgFrame& f, ID3D12Resource* color, ID3D12Resource* out, bool* reset, char* why, size_t n)
{
    FgCamera c; FgShow_Camera(f, *reset, &c);
    const Key k = KeyFor(f, c);
    if (!g_ctx || !(k == g_key)) { if (!MakeContext(k, why, n)) return false; *reset = true; }
    ++g_frame;
    const FfxApiRect2D whole{ 0, 0, (int32_t)f.w, (int32_t)f.h };
    ffxConfigureDescFrameGeneration cfg{}; cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    cfg.frameGenerationEnabled = true; cfg.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY; cfg.generationRect = whole; cfg.frameID = g_frame;
    ffxReturnCode_t r = pConfigure(&g_ctx, &cfg.header);
    if (r != FFX_API_RETURN_OK) { snprintf(why, n, "FSR-FG refused its settings (%u)", r); return false; }
    ffxDispatchDescFrameGenerationPrepareV2 p{}; p.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    p.frameID = g_frame; p.commandList = cl; p.renderSize = { f.renderW, f.renderH }; p.jitterOffset = { f.jx, f.jy }; p.motionVectorScale = { f.still ? 0 : f.mvX, f.still ? 0 : f.mvY };
    p.frameTimeDelta = f.frameMs; p.reset = *reset; p.cameraNear = c.zNear; p.cameraFar = c.zFar; p.cameraFovAngleVertical = c.fovV; p.viewSpaceToMetersFactor = 1;
    p.depth = ffxApiGetResourceDX12(f.depth, FFX_API_RESOURCE_STATE_COMPUTE_READ); p.motionVectors = ffxApiGetResourceDX12(f.motion, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    memcpy(p.cameraPosition, c.pos, sizeof(c.pos)); memcpy(p.cameraUp, c.up, sizeof(c.up)); memcpy(p.cameraRight, c.right, sizeof(c.right)); memcpy(p.cameraForward, c.fwd, sizeof(c.fwd));
    r = pDispatch(&g_ctx, &p.header);
    if (r != FFX_API_RETURN_OK) { snprintf(why, n, "FSR-FG refused depth and motion (%u)", r); return false; }
    ffxDispatchDescFrameGeneration g{}; g.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
    g.commandList = cl; g.presentColor = ffxApiGetResourceDX12(color, FFX_API_RESOURCE_STATE_COMPUTE_READ); g.outputs[0] = ffxApiGetResourceDX12(out, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    g.numGeneratedFrames = 1; g.reset = *reset; g.backbufferTransferFunction = f.fmt == DXGI_FORMAT_R10G10B10A2_UNORM ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB; g.minMaxLuminance[0] = 0; g.minMaxLuminance[1] = f.fmt == DXGI_FORMAT_R10G10B10A2_UNORM ? 1000.0f : 0.0f; g.generationRect = whole; g.frameID = g_frame;
    r = pDispatch(&g_ctx, &g.header);
    if (r != FFX_API_RETURN_OK) { snprintf(why, n, "FSR-FG refused a frame (%u)", r); return false; }
    return true;
}

bool Load(char* why, size_t n, FgWhy* plain)
{
    HMODULE m = FrameGen_Load(kVerFsrFg, L"amd_fidelityfx_framegeneration_dx12.dll", why, n, plain);
    if (!m) return false;
    *plain = kFgVersion;
    pCreate = (PfnFfxCreateContext)GetProcAddress(m, "ffxCreateContext"); pDestroy = (PfnFfxDestroyContext)GetProcAddress(m, "ffxDestroyContext");
    pConfigure = (PfnFfxConfigure)GetProcAddress(m, "ffxConfigure"); pQuery = (PfnFfxQuery)GetProcAddress(m, "ffxQuery"); pDispatch = (PfnFfxDispatch)GetProcAddress(m, "ffxDispatch");
    if (!pCreate || !pDestroy || !pConfigure || !pQuery || !pDispatch) { snprintf(why, n, "amd_fidelityfx_framegeneration_dx12.dll is missing functions"); return false; }
#ifdef RELINK_DEV
    ffxConfigureDescGlobalDebug dbg{}; dbg.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG; dbg.fpMessage = Note; dbg.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_WARNINGS;
    pConfigure(nullptr, &dbg.header);
#endif
    *plain = kFgCard;
    uint64_t count = kMaxVersions;
    ffxQueryDescGetVersions q{}; q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS; q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    q.device = g_dev; q.outputCount = &count; q.versionIds = g_ids; q.versionNames = g_names;
    const ffxReturnCode_t r = pQuery(nullptr, &q.header);
    g_versions = r == FFX_API_RETURN_OK ? (int)(count < kMaxVersions ? count : kMaxVersions) : 0;
    if (!g_versions) { snprintf(why, n, "FSR-FG offers nothing for this graphics card (%u)", r); return false; }
    char list[200] = ""; size_t at = 0;
    for (int i = 0; i < g_versions && at < sizeof(list); ++i) at += snprintf(list + at, sizeof(list) - at, "%s%s", i ? ", " : "", g_names[i] ? g_names[i] : "?");
    Log("frame generation: FSR-FG versions for this graphics card: %s", list);
    return true;
}

bool Init(ID3D12Device* dev, ID3D12CommandQueue*, char* why, size_t n, FgWhy* plain)
{
    static int state = 0; static char failed[240] = ""; static FgWhy failedWhy = kFgCard; // 0 not tried, 1 ready, 2 failed: tried once
    if (state == 1) return true;
    *plain = kFgFiles;
    if (Verify_Missing(kVerFsrFg)) { snprintf(why, n, "amd_fidelityfx_framegeneration_dx12.dll is not next to the mod"); return false; }
    g_dev = dev;
    if (!state) { failedWhy = kFgSignature; state = Load(failed, sizeof(failed), &failedWhy) ? 1 : 2; }
    if (state == 2) { *plain = failedWhy; snprintf(why, n, "%s", failed); }
    return state == 1;
}
} // namespace

const FgMaker kMakeFsr = { "FSR-FG", Init, Make, Prepare, Release };
