// Mimics the game's D3D11 usage closely enough to exercise relink_hook:
// imports dinput8!DirectInput8Create and d3d11!D3D11CreateDevice, then issues a
// fullscreen Draw(4) with the TAA binding pattern (2 RTVs, 2 depth SRVs, 1 RG16F SRV).
#include <windows.h>
#include <d3d11_3.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <xinput.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <vector>
#include <algorithm>
#include <string>
#include <atomic>
#include <thread>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "Xinput9_1_0.lib") // the DLL the game uses

// FAKE_PRESENT_SYNC=0: present without vsync (frame limiter tests); default 1
static int ResizeAt() { static const char* e = getenv("FAKE_RESIZE"); static const int at = e ? atoi(e) : 5; return at; } // before which frame the swapchain gets its real size
// FAKE_RESIZE_EVERY=<n>: the window's picture gets another size every n frames (full, three quarters, full, ...)
static int ResizeEvery() { static const char* e = getenv("FAKE_RESIZE_EVERY"); static const int n = e ? atoi(e) : 0; return n; }
// The window is not shown, so a test never covers what somebody is doing on this PC (then about 60 pictures a second). TEST_HIDDEN=0 shows it.
static bool Hidden() { const char* e = getenv("TEST_HIDDEN"); return !e || *e != '0'; }
static UINT PresentSync() { static int v = -1; if (v < 0) { char e[4] = ""; v = GetEnvironmentVariableA("FAKE_PRESENT_SYNC", e, 4) && e[0] == '0' ? 0 : 1; } return (UINT)v; }

// FAKE_PAD: controllers (test\fake_xinput.cpp next to this program). All four places are read in every frame; what the game gets goes
// into pad_seen.txt, one line for each change. FAKE_PAD_READS=<frame>: it stops reading there. FAKE_PAD_THREAD=1: reads all the time on
// a thread of its own. FAKE_PAD_PAUSE=<frame>:<ms>: it stands still for so long before that frame. The last line has the time at which each picture began, in milliseconds from the first one.
static std::atomic<int> g_padFrame{ 0 }, g_padReads{ 0 }; static std::atomic<bool> g_padStop{ false }; static FILE* g_padFile = nullptr;
static void ReadPads()
{
    static XINPUT_STATE last[4]{}; static DWORD was[4] = { 1, 1, 1, 1 };
    for (DWORD i = 0; i < 4; ++i) {
        XINPUT_STATE s{}; const DWORD r = XInputGetState(i, &s); ++g_padReads;
        const bool changed = r != was[i] || (!r && memcmp(&s.Gamepad, &last[i].Gamepad, sizeof(s.Gamepad)));
        // the packet number has to say so too: games may skip a state whose number they know
        if (changed && !r && !was[i] && s.dwPacketNumber == last[i].dwPacketNumber) fprintf(g_padFile, "SAME NUMBER at frame %d\n", g_padFrame.load());
        if (changed) { const XINPUT_GAMEPAD& g = s.Gamepad; if (r) { if (was[i] != 1) fprintf(g_padFile, "%d %lu gone\n", g_padFrame.load(), i); }
            else fprintf(g_padFile, "%d %lu %04X %d %d %d %d %d %d\n", g_padFrame.load(), i, g.wButtons, g.bLeftTrigger, g.bRightTrigger, g.sThumbLX, g.sThumbLY, g.sThumbRX, g.sThumbRY); }
        was[i] = r; last[i] = s;
    }
}
static void PadFrame(int fr, int frames)
{
    static const bool on = getenv("FAKE_PAD") != nullptr; if (!on) return;
    static const char *re = getenv("FAKE_PAD_READS"), *te = getenv("FAKE_PAD_THREAD"); static const int until = re ? atoi(re) : 1 << 30; static const bool thread = te && *te == '1';
    static const HMODULE dll = GetModuleHandleW(L"xinput9_1_0.dll");
    static const auto setFrame = (void(*)(int))GetProcAddress(dll, "FakePadFrame"); static const auto calls = (int(*)())GetProcAddress(dll, "FakePadCalls");
    if (!g_padFile) { fopen_s(&g_padFile, "pad_seen.txt", "w"); if (!setFrame) { printf("FAKE_PAD without the pretend DLL\n"); exit(3); } }
    static int pauseAt = -1, pause = 0; static const char* pe = getenv("FAKE_PAD_PAUSE"); if (pe && pauseAt < 0) sscanf_s(pe, "%d:%d", &pauseAt, &pause);
    if (fr == pauseAt) Sleep(pause);
    static std::vector<ULONGLONG> when; when.resize(fr + 1, GetTickCount64());
    g_padFrame = fr; setFrame(fr);
    static std::thread t; if (thread && fr == 0) t = std::thread([] { while (!g_padStop) { ReadPads(); if (g_padFrame % 2) Sleep(0); } });
    if (!thread && fr < until) ReadPads();
    if (fr == frames - 1) { g_padStop = true; if (t.joinable()) t.join(); fprintf(g_padFile, "game read %d times, the DLL was asked %d times\ntimes", g_padReads.load(), calls());
        for (const ULONGLONG w : when) fprintf(g_padFile, " %llu", w - when[0]);
        fprintf(g_padFile, "\n"); fclose(g_padFile); }
}

static const char* kHlsl = R"(
Texture2D<float4> tCol : register(t0); Texture2D<float4> tHis : register(t1);
Texture2D<float>  tZ0  : register(t2); Texture2D<float>  tZ1  : register(t3);
Texture2D<float2> tMv  : register(t4);
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
struct O { float4 a : SV_Target0; float4 b : SV_Target1; };
O PS(float4 p : SV_Position) {
    int3 c = int3(p.xy, 0);
    O o; o.a = tHis.Load(c) + float4(tMv.Load(c), tZ0.Load(c) - tZ1.Load(c), 0);
    o.b = tCol.Load(c); return o;
}
O PSNoTex(float4 p : SV_Position) { O o; o.a = 0; o.b = 1; return o; }
)";

static ID3DBlob* Compile(const char* entry, const char* target)
{
    ID3DBlob* b = nullptr; ID3DBlob* err = nullptr;
    if (FAILED(D3DCompile(kHlsl, strlen(kHlsl), "fake", nullptr, nullptr, entry, target, 0, 0, &b, &err))) {
        printf("shader %s failed: %s\n", entry, err ? (const char*)err->GetBufferPointer() : "?"); exit(2);
    }
    return b;
}

extern "C" HRESULT WINAPI DirectInput8Create(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);

static ID3D11Texture2D* Tex(ID3D11Device* d, DXGI_FORMAT f, UINT bind, UINT w = 64, UINT h = 32)
{
    D3D11_TEXTURE2D_DESC t{}; t.Width = w; t.Height = h; t.MipLevels = 1; t.ArraySize = 1; t.Format = f;
    t.SampleDesc.Count = 1; t.Usage = D3D11_USAGE_DEFAULT; t.BindFlags = bind;
    ID3D11Texture2D* r = nullptr; d->CreateTexture2D(&t, nullptr, &r); return r;
}

// dlss mode: the game's frame structure at small scale. On a deferred context: TAA-shaped draw at 960x540
// (RTVs: R11G11B10 history + RGBA8 output B), then the "TUP" draw reading B into a 1920x1080 target C, then a
// HUD quad on C. The list runs on the immediate context, C is copied to a 1920x1080 flip swapchain.
static const char* kHlslDlss = R"(
Texture2D<float4> tCol : register(t0); Texture2D<float4> tHis : register(t1);
Texture2D<float>  tZ0  : register(t2); Texture2D<float>  tZ1  : register(t3);
Texture2D<float2> tMv  : register(t4); Texture2D<float4> tTup : register(t8);
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
struct O { float4 a : SV_Target0; float4 b : SV_Target1; };
O PSTaa(float4 p : SV_Position) { int3 c = int3(p.xy, 0); O o; o.a = tHis.Load(c) * 0 + tZ0.Load(c) * 0 + tZ1.Load(c) * 0 + float4(tMv.Load(c), 0, 0) * 0; o.b = tCol.Load(c); return o; }
float4 PSTup(float4 p : SV_Position) : SV_Target { return tTup.Load(int3(p.xy * 0.5, 0)); }
float4 VSHud(uint id : SV_VertexID) : SV_Position { float2 uv = float2(id & 1, id >> 1); return float4(uv * 0.2 + float2(0.75, 0.75), 0, 1); }
float4 PSHud(float4 p : SV_Position) : SV_Target { return float4(1, 0.8, 0.2, 1); }
// FAKE_HUD: a box with digit-sized strokes (VSHud's own triangles face away from the camera and are never drawn)
float4 VSHudF(uint i : SV_VertexID) : SV_Position { return float4(i & 1 ? 1 : -0.2, i & 2 ? -1 : 1, 0, 1); }
float4 VSHudJ(uint id : SV_VertexID) : SV_Position { float2 uv = float2(id >> 1, id & 1); return float4(uv * 0.4 + float2(0.5, 0.5), 0, 1); }
// FAKE_HUD=2: only thin strokes, like letters straight on the scene
float4 PSHudT(float4 p : SV_Position) : SV_Target { const float2 q = fmod(p.xy, float2(12, 26)); if (q.y > 18 || !(q.x < 2 || (q.y >= 8 && q.y < 10 && q.x < 8))) discard; return float4(1, 0.95, 0.85, 1); }
// FAKE_HUD=3: one flat colour (with VSHudF over about 60 % of the picture), like a big menu
float4 PSHudF() : SV_Target { return float4(0.2, 0.25, 0.4, 1); }
float4 PSHudJ(float4 p : SV_Position) : SV_Target { return any(fmod(p.xy, float2(14, 22)) < 4) ? float4(1, 0.8, 0.2, 1) : float4(0.1, 0.05, 0.3, 1); }
// jit mode: the scene, aliased on purpose, rendered with the jitter of the view record (row 32, NDC) exactly as the
// game's projection applies it: proj[0][2] = Jx, w = -z, so the content moves by (-Jx, +Jy) render pixels (y down).
cbuffer View : register(b0) { float4 vrow[48]; };
float4 PSPattern(float4 p : SV_Position) : SV_Target {
    float2 J = vrow[32].xy * float2(960, 540) * 0.5;
    float2 q = p.xy * vrow[42].xy + float2(J.x, -J.y);     // 42.xy: scene units (960x540) per render pixel, 1 by default
    // FAKE_GHOST: a white object (row 40: x, y, width, on; row 41: height, outline stroke or 0 = solid) that moves but
    // writes no motion of its own (an object without motion vectors, e.g. particles; NOT the game's damage numbers, which
    // F10 dumps showed are drawn after the upscaler)
    if (vrow[40].w > 0) {
        float2 o = q - vrow[40].xy, sz = float2(vrow[40].z, vrow[41].x);
        if (all(o >= 0) && all(o < sz)) {
            float st = vrow[41].y;
            if (st <= 0 || any(o < st) || any(o >= sz - st)) return float4(1, 1, 1, 1);
        }
    }
    // FAKE_PAN: the background scrolls right by row 41.z render pixels in total (motion texture carries it)
    const float pan = vrow[41].w > 0 && q.x < 480 ? 0 : vrow[41].z; // 41.w: only the right half does
    q.x -= pan;
    float rr = length(q - float2(480, 270));
    bool ln = fmod(q.x + q.y + 96600.0, 23.0) < 2.0, ring = fmod(rr, 31.0) < 1.5;
    float gx = pan != 0 ? fmod(q.x + 96000.0, 960.0) : q.x;
    float c = ln ? 230.0 / 255 : ring ? 180.0 / 255 : (40 + gx * 60 / 960) / 255;
    if (vrow[43].y > 0) {                                  // FAKE_HDR_BAD=1: a spot that is not a number and one below 0
        if (all(abs(q - float2(200, 200)) < 6)) return float4(asfloat(0x7FC00000u).xxx, 1);
        if (all(abs(q - float2(300, 200)) < 6)) return float4(-2, 0.3, 0.3, 1);
    }
    const float hdr = vrow[43].x > 0 ? vrow[43].x : 1;       // FAKE_HDR: brighter than white, as with an HDR mod
    return float4(float3(ln ? 60.0 / 255 : c, ring ? 1 : c, c) * hdr, 1);
}
)";

#include "fake_engine.h" // FAKE_ENGINE: an "updated game" that the mod has to search

// FAKE_HDR=<factor>: the 8-bit pictures are made TYPELESS like the game's (HDR mods such as RenoDX look for exactly that and
// make them 16-bit float when they are as large as the window), the scene is that many times brighter, and at the end the
// formats and the brightest value of each picture are printed.
static float Hdr() { static const char* e = getenv("FAKE_HDR"); static const float v = e ? (float)atof(e) : 0.0f; return v; }
static ID3D11RenderTargetView* Rtv(ID3D11Device* dev, ID3D11Texture2D* t, DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM)
{
    D3D11_RENDER_TARGET_VIEW_DESC d{}; d.Format = f; d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    ID3D11RenderTargetView* v = nullptr; const HRESULT hr = dev->CreateRenderTargetView(t, Hdr() > 0 ? &d : nullptr, &v); if (FAILED(hr)) printf("rtv failed 0x%08lX\n", hr); return v;
}
static ID3D11ShaderResourceView* Srv(ID3D11Device* dev, ID3D11Texture2D* t, DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM)
{
    D3D11_SHADER_RESOURCE_VIEW_DESC d{}; d.Format = f; d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; d.Texture2D.MipLevels = 1;
    ID3D11ShaderResourceView* v = nullptr; const HRESULT hr = dev->CreateShaderResourceView(t, Hdr() > 0 ? &d : nullptr, &v); if (FAILED(hr)) printf("srv failed 0x%08lX\n", hr); return v;
}
// FAKE_DRAW=1: the finished picture is drawn onto the back buffer, as the game does it (a copy fails when an HDR mod gave both another
// format). =pq: a 10-bit back buffer gets HDR10 values, white at 203 nits (RenoDX turns plain values into those itself).
static void DrawOut(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* from, ID3D11Texture2D* bb)
{
    static const char* hlsl = "Texture2D<float4> t:register(t0); float4 V(uint i:SV_VertexID):SV_Position{float2 u=float2((i<<1)&2,i&2);return float4(u*float2(2,-2)+float2(-1,1),0,1);} float4 P(float4 p:SV_Position):SV_Target{return t.Load(int3(p.xy,0));}"
        "float4 Q(float4 p:SV_Position):SV_Target{float3 c=pow(max(t.Load(int3(p.xy,0)).rgb,0),2.2); c=mul(float3x3(.6274,.3293,.0433,.0691,.9195,.0114,.0164,.0880,.8956),c)*203/10000; float3 y=pow(saturate(c),.1593017578); return float4(pow((.8359375+18.8515625*y)/(1+18.6875*y),78.84375),1);}";
    static ID3D11VertexShader* vs = nullptr; static ID3D11PixelShader* ps[2] = {}; static const bool pq = [] { const char* e = getenv("FAKE_DRAW"); return e && *e == 'p'; }();
    if (!vs) {
        ID3DBlob* b = nullptr; D3DCompile(hlsl, strlen(hlsl), "out", nullptr, nullptr, "V", "vs_5_0", 0, 0, &b, nullptr); dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &vs); b->Release();
        for (int i = 0; i < 2; ++i) { D3DCompile(hlsl, strlen(hlsl), "out", nullptr, nullptr, i ? "Q" : "P", "ps_5_0", 0, 0, &b, nullptr); dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &ps[i]); b->Release(); }
    }
    D3D11_TEXTURE2D_DESC d{}; bb->GetDesc(&d); ID3D11RenderTargetView* rtv = nullptr; ID3D11ShaderResourceView* srv = Srv(dev, from);
    static int said = 0; const HRESULT hr = dev->CreateRenderTargetView(bb, nullptr, &rtv); if (!said++) printf("FAKE_DRAW: back buffer format %d, view 0x%08lX\n", (int)d.Format, hr);
    const D3D11_VIEWPORT vp{ 0, 0, (float)d.Width, (float)d.Height, 0, 1 };
    ctx->ClearState(); ctx->OMSetRenderTargets(1, &rtv, nullptr); ctx->RSSetViewports(1, &vp); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs, nullptr, 0); ctx->PSSetShader(ps[pq && d.Format == DXGI_FORMAT_R10G10B10A2_UNORM], nullptr, 0); ctx->PSSetShaderResources(0, 1, &srv); ctx->Draw(3, 0); ctx->ClearState();
    if (rtv) rtv->Release(); if (srv) srv->Release();
}
// The picture is copied into a second one made exactly as the game would make it, drawn from there into a plain float one and read back.
static void Brightest(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* t, const char* name)
{
    static const char* hlsl = "Texture2D<float4> t:register(t0); float4 V(uint i:SV_VertexID):SV_Position{float2 u=float2((i<<1)&2,i&2);return float4(u*float2(2,-2)+float2(-1,1),0,1);} float4 P(float4 p:SV_Position):SV_Target{return t.Load(int3(p.xy,0));}";
    D3D11_TEXTURE2D_DESC d{}; t->GetDesc(&d); const DXGI_FORMAT was = d.Format;
    ID3D11Texture2D *twin = nullptr, *wide = nullptr, *s = nullptr; ID3D11RenderTargetView* rtv = nullptr; ID3D11ShaderResourceView* srv = nullptr;
    ID3DBlob *vb = nullptr, *pb = nullptr; ID3D11VertexShader* vs = nullptr; ID3D11PixelShader* ps = nullptr; D3D11_MAPPED_SUBRESOURCE m; float top = -1, topTwin = -1, low = 1000; double sum = 0; int bad = 0;
    D3DCompile(hlsl, strlen(hlsl), "bright", nullptr, nullptr, "V", "vs_5_0", 0, 0, &vb, nullptr); D3DCompile(hlsl, strlen(hlsl), "bright", nullptr, nullptr, "P", "ps_5_0", 0, 0, &pb, nullptr);
    dev->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &vs); dev->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &ps);
    D3D11_TEXTURE2D_DESC g{ d.Width, d.Height, 1, 1, DXGI_FORMAT_R8G8B8A8_TYPELESS, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0 };
    dev->CreateTexture2D(&g, nullptr, &twin); ctx->CopyResource(twin, t);
    g.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; dev->CreateTexture2D(&g, nullptr, &wide); dev->CreateRenderTargetView(wide, nullptr, &rtv);
    g.Usage = D3D11_USAGE_STAGING; g.BindFlags = 0; g.CPUAccessFlags = D3D11_CPU_ACCESS_READ; dev->CreateTexture2D(&g, nullptr, &s);
    for (int k = 0; k < 2; ++k) {                                       // the picture, then its copy
        srv = Srv(dev, k ? twin : t); const D3D11_VIEWPORT vp{ 0, 0, (float)d.Width, (float)d.Height, 0, 1 };
        ctx->ClearState(); ctx->OMSetRenderTargets(1, &rtv, nullptr); ctx->RSSetViewports(1, &vp); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs, nullptr, 0); ctx->PSSetShader(ps, nullptr, 0); ctx->PSSetShaderResources(0, 1, &srv); ctx->Draw(3, 0); ctx->ClearState();
        ctx->CopyResource(s, wide); float& best = k ? topTwin : top;
        if (SUCCEEDED(ctx->Map(s, 0, D3D11_MAP_READ, 0, &m))) {
            for (UINT y = 0; y < d.Height; ++y) for (UINT x = 0; x < d.Width; ++x) for (int c = 0; c < 3; ++c) {
                const float v = ((const float*)((const UINT8*)m.pData + y * m.RowPitch))[x * 4 + c]; best = v > best ? v : best; if (!k) { if (v != v) ++bad; else { sum += v; low = v < low ? v : low; } }
            }
            ctx->Unmap(s, 0);
        }
        if (srv) srv->Release();
    }
    printf("HDR %s: %ux%u format %d, brightest %.3f, average %.4f, brightest of a copy %.3f, darkest %.3f, not a number %d\n", name, d.Width, d.Height, (int)was, top, sum / (3.0 * d.Width * d.Height), topTwin, low, bad);
}

static float HaltonF(int i, int b) { float f = 1, r = 0; while (i) { f /= b; r += f * (i % b); i /= b; } return r; }

static int RunDlssMode(ID3D11Device* dev, ID3D11DeviceContext* ctx, bool jit)
{
    auto compile = [](const char* entry, const char* target) {
        ID3DBlob* b = nullptr; ID3DBlob* err = nullptr;
        if (FAILED(D3DCompile(kHlslDlss, strlen(kHlslDlss), "fake_dlss", nullptr, nullptr, entry, target, 0, 0, &b, &err))) {
            printf("shader %s failed: %s\n", entry, err ? (const char*)err->GetBufferPointer() : "?"); exit(2);
        }
        return b;
    };
    ID3D11Device3* d3 = nullptr; ID3D11DeviceContext3* rec = nullptr;
    if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device3), (void**)&d3)) || FAILED(d3->CreateDeferredContext3(0, &rec))) { printf("no Device3\n"); return 1; }
    ID3D11DeviceContext3* rec2 = nullptr; d3->CreateDeferredContext3(0, &rec2); // TUP sometimes recorded here (the game does)
    d3->Release();

    // FAKE_RENDER=<w>x<h> / FAKE_OUT=<w>x<h>: other sizes than 960x540 -> 1920x1080 (jit mode; the scene stays the same)
    auto size = [](const char* var, UINT w, UINT h) { const char* e = getenv(var); UINT a = 0, b = 0; if (e && sscanf_s(e, "%ux%u", &a, &b) == 2 && a && b) { w = a; h = b; } return SIZE{ (LONG)w, (LONG)h }; };
    SIZE rs = size("FAKE_RENDER", 960, 540), os = size("FAKE_OUT", 1920, 1080);
    // FAKE_4K=1: 1920x1080 -> 3840x2160 instead of 960x540 -> 1920x1080 (jit mode)
    const char* bigEnv = getenv("FAKE_4K"); const bool big = jit && bigEnv && *bigEnv == '1';
    if (big) { rs = { 1920, 1080 }; os = { 3840, 2160 }; }
    const char* engEnv = getenv("FAKE_ENGINE"); const bool engine = jit && engEnv && *engEnv && *engEnv != '0'; if (engine) rs = os; // native size first, the mod asks for less
    const bool hidden = Hidden();
    const UINT RW = (UINT)rs.cx, RH = (UINT)rs.cy, OW = (UINT)os.cx, OH = (UINT)os.cy;
    WNDCLASSEXW wc{ sizeof(wc) }; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"fake_game_dlss";
    RegisterClassExW(&wc);
    RECT r{ 0, 0, 960, 540 }; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND wnd = CreateWindowExW(0, wc.lpszClassName, L"fake_game dlss test", WS_OVERLAPPEDWINDOW, 40, 40, r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hidden) ShowWindow(wnd, SW_SHOWNOACTIVATE);
    IDXGIFactory2* f = nullptr; CreateDXGIFactory2(0, __uuidof(IDXGIFactory2), (void**)&f);
    DXGI_SWAP_CHAIN_DESC1 sd{}; sd.Width = OW; sd.Height = OH; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 2; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    // FAKE_GAMESC=1: the swapchain as the game makes it (3 buffers, waitable), another size at first, resized before frame 5 (or FAKE_RESIZE),
    // its waitable object waited for before every frame. FAKE_HUD=1: jit mode draws a HUD quad over the upscaled picture.
    const char* gscEnv = getenv("FAKE_GAMESC"); const bool gameSc = gscEnv && *gscEnv == '1';
    const char* hudEnv = getenv("FAKE_HUD"); const bool jitHud = hudEnv && (*hudEnv >= '1' && *hudEnv <= '3');
    if (gameSc) { sd.Width = 1280; sd.Height = 720; sd.BufferCount = 3; sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT; }
    IDXGISwapChain1* sc = nullptr;
    HRESULT hr = f->CreateSwapChainForHwnd(dev, wnd, &sd, nullptr, nullptr, &sc);
    const char* recEnv = getenv("FAKE_RECREATE"); // =1: the first swapchain is released unused and made again for the same window
    if (SUCCEEDED(hr) && recEnv && *recEnv == '1') {
        const ULONG left = sc->Release(); sc = nullptr; ctx->ClearState(); ctx->Flush();
        hr = f->CreateSwapChainForHwnd(dev, wnd, &sd, nullptr, nullptr, &sc);
        printf("swapchain made again 0x%08lX (%lu references were left)\n", hr, left);
    }
    f->Release();
    printf("dlss mode: swapchain 0x%08lX\n", hr);
    if (FAILED(hr)) return 1;
    HANDLE scWait = nullptr; int scTimeouts = 0;
    if (gameSc) {
        IDXGISwapChain2* s2 = nullptr; sc->QueryInterface(__uuidof(IDXGISwapChain2), (void**)&s2);
        if (s2) { printf("SetMaximumFrameLatency 0x%08lX\n", s2->SetMaximumFrameLatency(1)); scWait = s2->GetFrameLatencyWaitableObject(); s2->Release(); }
        printf("waitable object %s\n", scWait ? "ok" : "MISSING");
    }

    // colour: thin diagonal lines + rings (aliasing-heavy), so the upscaled result is recognisable
    std::vector<UINT32> px((size_t)RW * RH);
    for (UINT y = 0; y < RH; ++y) for (UINT x = 0; x < RW; ++x) {
        float dx = x - RW / 2.0f, dy = y - RH / 2.0f; float rr = sqrtf(dx * dx + dy * dy);
        bool line = ((x + y) % 23) < 2, ring = fmodf(rr, 31.0f) < 1.5f;
        UINT8 c = line ? 230 : ring ? 180 : (UINT8)(40 + (x * 60) / RW);
        px[(size_t)y * RW + x] = 0xFF000000u | (c << 16) | ((ring ? 255 : c) << 8) | (line ? 60 : c);
    }
    auto tex = [&](DXGI_FORMAT fm, UINT bind, UINT w, UINT h, const void* data, UINT pitch) {
        if (Hdr() > 0 && fm == DXGI_FORMAT_R8G8B8A8_UNORM && (bind & D3D11_BIND_RENDER_TARGET)) fm = DXGI_FORMAT_R8G8B8A8_TYPELESS;
        D3D11_TEXTURE2D_DESC t{}; t.Width = w; t.Height = h; t.MipLevels = 1; t.ArraySize = 1; t.Format = fm;
        t.SampleDesc.Count = 1; t.Usage = D3D11_USAGE_DEFAULT; t.BindFlags = bind;
        D3D11_SUBRESOURCE_DATA s{ data, pitch, 0 }; ID3D11Texture2D* o = nullptr;
        HRESULT h2 = dev->CreateTexture2D(&t, data ? &s : nullptr, &o); if (FAILED(h2)) printf("tex fmt %d failed 0x%08lX\n", (int)fm, h2);
        return o;
    };
    auto col = tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, RW, RH, px.data(), RW * 4);
    auto his = tex(DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, RW, RH, nullptr, 0);
    auto hisOut = tex(DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, RW, RH, nullptr, 0);
    auto z0 = tex(DXGI_FORMAT_R32G8X24_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, RW, RH, nullptr, 0);
    auto z1 = tex(DXGI_FORMAT_R32G8X24_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, RW, RH, nullptr, 0);
    auto mot = tex(DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, RW, RH, nullptr, 0);
    auto B = tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, RW, RH, nullptr, 0);
    const bool otherFormat = engine && !strcmp(engEnv, "format");
    auto C = tex(otherFormat ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, OW, OH, nullptr, 0);
    ID3D11RenderTargetView *rtvTaa[2], *rtvC, *rtvMot;
    rtvTaa[0] = Rtv(dev, hisOut, DXGI_FORMAT_R11G11B10_FLOAT); rtvTaa[1] = Rtv(dev, B);
    rtvC = Rtv(dev, C); dev->CreateRenderTargetView(mot, nullptr, &rtvMot);
    D3D11_DEPTH_STENCIL_VIEW_DESC dsd{}; dsd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT; dsd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    ID3D11DepthStencilView* dsv; dev->CreateDepthStencilView(z0, &dsd, &dsv);
    D3D11_SHADER_RESOURCE_VIEW_DESC dv{}; dv.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS; dv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; dv.Texture2D.MipLevels = 1;
    ID3D11ShaderResourceView* srv[5]; ID3D11ShaderResourceView* srvB;
    dev->CreateShaderResourceView(col, nullptr, &srv[0]); srv[1] = Srv(dev, his, DXGI_FORMAT_R11G11B10_FLOAT);
    dev->CreateShaderResourceView(z0, &dv, &srv[2]); dev->CreateShaderResourceView(z1, &dv, &srv[3]);
    dev->CreateShaderResourceView(mot, nullptr, &srv[4]); srvB = Srv(dev, B);
    ID3D11VertexShader *vs, *vsHud; ID3D11PixelShader *psTaa, *psTup, *psHud;
    ID3DBlob* b = compile("VS", "vs_5_0"); dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &vs);
    b = compile("VSHud", "vs_5_0"); dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &vsHud);
    b = compile("PSTaa", "ps_5_0"); dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &psTaa);
    b = compile("PSTup", "ps_5_0"); dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &psTup);
    b = compile("PSHud", "ps_5_0"); dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &psHud);
    ID3D11PixelShader *psPat = nullptr, *psHudJ = nullptr; ID3D11VertexShader* vsHudJ = nullptr;
    b = compile(hudEnv && *hudEnv == '3' ? "VSHudF" : "VSHudJ", "vs_5_0"); dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &vsHudJ);
    b = compile(hudEnv && *hudEnv == '2' ? "PSHudT" : hudEnv && *hudEnv == '3' ? "PSHudF" : "PSHudJ", "ps_5_0"); dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &psHudJ);
    b = compile("PSPattern", "ps_5_0"); dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &psPat);
    // jit mode: colour rendered every frame (srvJ[0]); view record in a 64 KB ring like the game's (Map on the immediate
    // context, 768-byte window bound with VSSetConstantBuffers1 on the recording context)
    auto colJ = tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, RW, RH, nullptr, 0);
    ID3D11RenderTargetView* rtvJ = Rtv(dev, colJ);
    ID3D11ShaderResourceView* srvJ[5]; for (int i = 0; i < 5; ++i) srvJ[i] = srv[i];
    srvJ[0] = Srv(dev, colJ);
    // FAKE_VIEWBINDS=<n>: before the scene draw, n more binds of 48-constant windows with an empty draw after each, in the
    // game's mix: mostly this frame's view window, in between per-object data, a view without jitter in its projection
    // (rejected) and another camera with its own jitter (accepted, but this frame's view follows it). The ring then has the game's 32 MB.
    const char* vbEnv = getenv("FAKE_VIEWBINDS"); const int viewBinds = vbEnv ? atoi(vbEnv) : 0;
    D3D11_BUFFER_DESC rbd{ viewBinds ? 32u << 20 : 65536u, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
    ID3D11Buffer* ring = nullptr; dev->CreateBuffer(&rbd, nullptr, &ring);
    const char* nojitEnv = getenv("FAKE_NOJIT"); const bool contentJit = !(nojitEnv && *nojitEnv == '1');
    // FAKE_GHOST=<render px per frame>: a 48x48 white square moving right with no motion vectors (ghosting test)
    const char* ghostEnv = getenv("FAKE_GHOST"); const float ghostSpeed = ghostEnv ? (float)atof(ghostEnv) : 0.0f;
    // FAKE_GHOST_SHAPE=glyph: a 16x24 outline with 3 px strokes (like one digit) instead of the 48x48 solid square
    const char* shapeEnv = getenv("FAKE_GHOST_SHAPE"); const bool ghostGlyph = shapeEnv && !strcmp(shapeEnv, "glyph");
    // FAKE_PAN=<render px per frame>: the background scrolls right with matching motion vectors (UV, prev = cur - mv)
    const char* panEnv = getenv("FAKE_PAN"); const float panSpeed = panEnv ? (float)atof(panEnv) : 0.0f;
    // FAKE_PAN_HALF=1: only the right half of the picture scrolls, the left half stands still (picture and motion texture)
    const char* halfEnv = getenv("FAKE_PAN_HALF"); const bool panHalf = halfEnv && *halfEnv == '1';
    const char* fgEnv = getenv("FAKE_FRAMEGEN"); const bool frameGen = fgEnv && *fgEnv == '1';
    // FAKE_STRIP=1: JIT_OUT saves a full-width strip (output rows 432..599) instead of the centre crop (ghosting test)
    const char* stripEnv = getenv("FAKE_STRIP"); const bool stripOut = stripEnv && *stripEnv == '1', wholeOut = stripEnv && *stripEnv == '2'; // =2: the whole last picture
    int frames = jit ? 200 : 150;
    { char ev[16]; if (GetEnvironmentVariableA("RELINK_TEST_FRAMES", ev, sizeof(ev)) && atoi(ev) > 0) frames = atoi(ev); } // longer runs (F8 sequence test)
    UINT sceneW = RW, sceneH = RH, jitW = RW, jitH = RH; // an "updated game": the size drawn at, and the one the camera has (it scales the jitter)
    auto writeRing = [&](int f) -> UINT {
        const UINT slot = f % 64;
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(ring, 0, slot ? D3D11_MAP_WRITE_NO_OVERWRITE : D3D11_MAP_WRITE_DISCARD, 0, &m))) { printf("ring Map failed\n"); return 0; }
        float* v = (float*)((UINT8*)m.pData + slot * 1024); memset(v, 0, 768);
        const int i = f & 63, ip = (f - 1) & 63;
        const float jx = contentJit ? HaltonF(i, 2) - 0.5f : 0, jy = contentJit ? HaltonF(i, 3) - 0.5f : 0; // engine table, pixels (y up)
        v[16] = 1.2f; v[21] = 2.1f; v[26] = -1; v[27] = -0.1f; v[30] = -1; // proj like the game's (w = -z)
        v[128] = 2 * jx / jitW; v[129] = 2 * jy / jitH; v[18] = v[128]; v[22] = v[129];
        if (engine && (g_engine.kind == "nojit" || g_engine.kind == "camdata" || g_engine.kind == "stops")) v[18] = v[22] = 0;
        if (engine && g_engine.kind == "latecam" && f < 1000) v[18] = v[22] = v[128] = v[129] = 0;
        v[130] = 2 * (HaltonF(ip, 2) - 0.5f) / RW; v[131] = 2 * (HaltonF(ip, 3) - 0.5f) / RH;
        // camera: drifts 0.02 units per frame, then cuts at frame 120 (jumps 30 units and turns 90 degrees)
        auto cam = [](int k, float* pos, float* fwd) {
            pos[0] = 10 + 0.02f * k + (k >= 120 ? 30.0f : 0.0f); pos[1] = 2; pos[2] = 5;
            fwd[0] = k >= 120 ? 1.0f : 0.0f; fwd[1] = 0; fwd[2] = k >= 120 ? 0.0f : 1.0f; };
        float cp[3], cf[3], pp[3], pf[3]; cam(f, cp, cf); cam(f - 1, pp, pf);
        const float rt[3] = { cf[2], 0, -cf[0] }, upv[3] = { 0, 1, 0 };                            // right, up: forward stays level
        const float* const ax[3] = { rt, upv, cf };
        for (int r = 0; r < 3; ++r) for (int k = 0; k < 3; ++k) { v[r * 4 + k] = ax[r][k]; v[r * 4 + 3] -= ax[r][k] * cp[k]; v[48 + k * 4 + r] = ax[r][k]; } // view, invView
        v[15] = v[63] = 1; v[51] = cp[0]; v[55] = cp[1]; v[59] = cp[2];
        v[115] = f == 120 ? cp[0] : pp[0]; v[119] = pp[1]; v[123] = pp[2];                        // prevInvView
        if (ghostSpeed > 0) { // rows 40/41: moving object; its left edge loops over 1000 render px and is at x 880 on the last frame
            v[160] = 880.0f - fmodf(ghostSpeed * (float)(frames - 1 - f), 1000.0f); v[161] = 246;
            v[162] = ghostGlyph ? 16.0f : 48.0f; v[163] = 1; v[164] = ghostGlyph ? 24.0f : 48.0f; v[165] = ghostGlyph ? 3.0f : 0.0f; }
        v[166] = panSpeed * (float)f; v[167] = panHalf ? 1.0f : 0.0f; v[168] = 960.0f / sceneW; v[169] = 540.0f / sceneH; v[172] = Hdr(); v[173] = getenv("FAKE_HDR_BAD") ? 1.0f : 0.0f;
        if (viewBinds) { // the other windows of this frame: 65536 + slot * 4096
            float* o = (float*)((UINT8*)m.pData + 65536 + slot * 4096);
            float w[192] = {};
            for (int k = 0; k < 192; ++k) w[k] = 1.0f + k;                       // per-object data
            memcpy(o, w, 768);
            memset(w, 0, 768); w[16] = 1.2f; w[21] = 2.1f; w[30] = -1; w[128] = 2 * jx / RW; w[129] = 2 * jy / RH;
            memcpy(o + 256, w, 768);                                             // same jitter, projection without it
            w[128] = w[18] = 0.0011f; w[129] = w[22] = -0.0017f; w[50] = 1; w[51] = 500;
            memcpy(o + 512, w, 768);                                             // another camera
        }
        ctx->Unmap(ring, 0);
        return slot * 64; // first constant (1024 bytes = 64 constants)
    };
    // an "updated game": the scene's textures are made again at every size the engine draws at, as the game does it
    UINT curW = RW, curH = RH; DXGI_FORMAT colF = DXGI_FORMAT_R8G8B8A8_UNORM;
    auto resizeScene = [&](UINT w, UINT h) {
        curW = w; curH = h;
        for (IUnknown* v : { (IUnknown*)rtvTaa[0], (IUnknown*)rtvTaa[1], (IUnknown*)rtvMot, (IUnknown*)dsv, (IUnknown*)rtvJ, (IUnknown*)srvB }) v->Release();
        for (auto v : srvJ) v->Release();
        for (auto t : { his, hisOut, z0, z1, mot, B, colJ }) t->Release();
        const UINT rt = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, ds = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        his = tex(DXGI_FORMAT_R11G11B10_FLOAT, rt, w, h, nullptr, 0); hisOut = tex(DXGI_FORMAT_R11G11B10_FLOAT, rt, w, h, nullptr, 0);
        z0 = tex(DXGI_FORMAT_R32G8X24_TYPELESS, ds, w, h, nullptr, 0); z1 = tex(DXGI_FORMAT_R32G8X24_TYPELESS, ds, w, h, nullptr, 0);
        mot = tex(DXGI_FORMAT_R16G16_FLOAT, rt, w, h, nullptr, 0); B = tex(DXGI_FORMAT_R8G8B8A8_UNORM, rt, w, h, nullptr, 0); colJ = tex(colF, rt, w, h, nullptr, 0);
        rtvTaa[0] = Rtv(dev, hisOut, DXGI_FORMAT_R11G11B10_FLOAT); rtvTaa[1] = Rtv(dev, B); dev->CreateRenderTargetView(mot, nullptr, &rtvMot);
        rtvJ = Rtv(dev, colJ); dev->CreateDepthStencilView(z0, &dsd, &dsv);
        srvJ[0] = Srv(dev, colJ); srvJ[1] = Srv(dev, his, DXGI_FORMAT_R11G11B10_FLOAT); dev->CreateShaderResourceView(z0, &dv, &srvJ[2]);
        dev->CreateShaderResourceView(z1, &dv, &srvJ[3]); dev->CreateShaderResourceView(mot, nullptr, &srvJ[4]); srvB = Srv(dev, B);
    };
    const char* outDir = getenv("JIT_OUT");
    ID3D11Texture2D* stg = nullptr;
    { D3D11_TEXTURE2D_DESC t{}; t.Width = OW; t.Height = OH; t.MipLevels = 1; t.ArraySize = 1; t.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      t.SampleDesc.Count = 1; t.Usage = D3D11_USAGE_STAGING; t.CPUAccessFlags = D3D11_CPU_ACCESS_READ; dev->CreateTexture2D(&t, nullptr, &stg); }
    UINT16 idx[6] = { 0, 1, 2, 2, 1, 3 };
    D3D11_BUFFER_DESC bd{ sizeof(idx), D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER, 0, 0, 0 };
    D3D11_SUBRESOURCE_DATA ibd{ idx, 0, 0 }; ID3D11Buffer* ib; dev->CreateBuffer(&bd, &ibd, &ib);
    D3D11_VIEWPORT vpR{ 0, 0, (float)RW, (float)RH, 0, 1 }, vpO{ 0, 0, (float)OW, (float)OH, 0, 1 };

    // the engine's view constant buffer (768 B): row 32 = jitter in NDC, also in proj[0][2]/[1][2]. The jitter
    // encodes the frame number so the log shows whether each capture got its own frame's value.
    D3D11_BUFFER_DESC cbd{ 768, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
    ID3D11Buffer* viewCb = nullptr; dev->CreateBuffer(&cbd, nullptr, &viewCb);
    auto writeView = [&](ID3D11DeviceContext* c, int f) {
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(c->Map(viewCb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { printf("view cb Map failed\n"); return; }
        float* v = (float*)m.pData; memset(v, 0, 768);
        float jx = ((f % 16) - 7.5f) / 16.0f, jy = ((f % 8) - 3.5f) / 8.0f; // pixels
        v[128] = 2 * jx / RW; v[129] = 2 * jy / RH; v[18] = v[128]; v[22] = v[129];
        c->Unmap(viewCb, 0);
        c->VSSetConstantBuffers(0, 1, &viewCb);
    };
    const char* dynEnv = getenv("FAKE_DYN"); const bool dyn = dynEnv && *dynEnv == '1'; // render size changes every 120 frames
    // FAKE_COMPUTE=<uav slot>: each frame starts with a dispatch into a 512x256 texture in that slot, with a buffer in slot 0
    // (the game's lighting steps look like that; for the sizes in the developer build's profile)
    const char* csEnv = getenv("FAKE_COMPUTE"); const int csSlot = csEnv ? atoi(csEnv) : 0; ID3D11ComputeShader* csFill = nullptr; ID3D11UnorderedAccessView* csOut[2] = {};
    if (csSlot > 0) {
        char src[256]; snprintf(src, sizeof(src), "RWByteAddressBuffer b : register(u0); RWTexture2D<float4> o : register(u%d); [numthreads(8, 8, 1)] void c(uint3 i : SV_DispatchThreadID) { o[i.xy] = 1; b.Store(0, 1); }", csSlot);
        ID3DBlob* cb = nullptr; ID3D11Texture2D* ct = nullptr; ID3D11Buffer* bb = nullptr;
        if (SUCCEEDED(D3DCompile(src, strlen(src), nullptr, nullptr, nullptr, "c", "cs_5_0", 0, 0, &cb, nullptr))) { dev->CreateComputeShader(cb->GetBufferPointer(), cb->GetBufferSize(), nullptr, &csFill); cb->Release(); }
        const D3D11_TEXTURE2D_DESC td{ 512, 256, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
        if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &ct))) { dev->CreateUnorderedAccessView(ct, nullptr, &csOut[1]); ct->Release(); }
        const D3D11_BUFFER_DESC xb{ 256, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0 };
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{}; ud.Format = DXGI_FORMAT_R32_TYPELESS; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = 64; ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        if (SUCCEEDED(dev->CreateBuffer(&xb, nullptr, &bb))) { dev->CreateUnorderedAccessView(bb, &ud, &csOut[0]); bb->Release(); }
        printf("FAKE_COMPUTE: %s\n", csFill && csOut[0] && csOut[1] ? "ready" : "FAILED");
    }
    if (engine && !g_engine.Start(engEnv, (int)OW, (int)OH)) { printf("engine FAILED\n"); return 1; }
    for (int fr = 0; fr < frames; ++fr) {
        PadFrame(fr, frames);
        if (hidden && PresentSync()) Sleep(15); // Windows does not wait for the display then
        if (engine) {
            g_engine.Frame(&vpR.Width, &vpR.Height);
            if (g_engine.kind == "stops" && fr == 400) { colF = DXGI_FORMAT_R16G16B16A16_FLOAT; curW = 0; }
            if (curW != (UINT)vpR.Width || curH != (UINT)vpR.Height) resizeScene((UINT)vpR.Width, (UINT)vpR.Height);
            sceneW = curW; sceneH = curH; g_engine.Camera(&jitW, &jitH);
        }
        const bool native = engine && vpR.Width == (float)OW; // no TUP pass then: the TAA's picture is the finished one
        if (scWait && WaitForSingleObject(scWait, 1000) != WAIT_OBJECT_0) ++scTimeouts;
        if (gameSc && fr == ResizeAt()) printf("ResizeBuffers %ux%u 0x%08lX\n", OW, OH, sc->ResizeBuffers(0, OW, OH, DXGI_FORMAT_UNKNOWN, sd.Flags));
        static UINT bbW = OW, bbH = OH;
        if (gameSc && ResizeEvery() && fr > 60 && fr % ResizeEvery() == 0) {
            bbW = bbW == OW ? OW * 3 / 4 : OW; bbH = bbH == OH ? OH * 3 / 4 : OH;
            const HRESULT rr = sc->ResizeBuffers(0, bbW, bbH, DXGI_FORMAT_UNKNOWN, sd.Flags); if (FAILED(rr)) printf("ResizeBuffers failed 0x%08lX\n", rr);
        }
        if (gameSc && fr == frames - 1) printf("waitable object: %d timeouts\n", scTimeouts);
        if (dyn) { static const float sz[3][2] = { { 960, 540 }, { 768, 432 }, { 640, 360 } }; const int k = (fr / 120) % 3; vpR.Width = sz[k][0]; vpR.Height = sz[k][1]; }
        if (jit) {
            const UINT first = writeRing(fr), num = 48;
            rec->ClearState();
            if (csFill && csOut[0] && csOut[1]) {
                rec->CSSetUnorderedAccessViews(0, 1, &csOut[0], nullptr); rec->CSSetUnorderedAccessViews(csSlot, 1, &csOut[1], nullptr);
                rec->CSSetShader(csFill, nullptr, 0); rec->Dispatch(64, 32, 1);
                ID3D11UnorderedAccessView* none = nullptr; rec->CSSetUnorderedAccessViews(csSlot, 1, &none, nullptr); // unbound again: the size has to be read at the dispatch
            }
            rec->VSSetConstantBuffers1(0, 1, &ring, &first, &num);
            rec->PSSetConstantBuffers1(0, 1, &ring, &first, &num);
            rec->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
            const float z[4] = { panSpeed / 960.0f, 0, 0, 0 }; rec->ClearRenderTargetView(rtvMot, z);
            if (panHalf) { const float none[4] = {}; const D3D11_RECT left{ 0, 0, (LONG)RW / 2, (LONG)RH }; rec->ClearView(rtvMot, none, &left, 1); }
            rec->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            rec->VSSetShader(vs, nullptr, 0);
            rec->OMSetRenderTargets(1, &rtvJ, nullptr); rec->RSSetViewports(1, &vpR);
            rec->PSSetShader(psPat, nullptr, 0);
            for (int i = 0; i < viewBinds; ++i) { // the last one is the frame's own view
                const UINT other = 4096 + (fr % 64) * 256, at = i == 0 || i % 50 == 3 ? other + 128 : i % 50 == 1 ? other : i % 50 == 2 ? other + 64 : first;
                rec->VSSetConstantBuffers1(0, 1, &ring, &at, &num);
                rec->Draw(0, 0);
            }
            // The game's frame is many lists: this one ends here, another context's list has the other camera, then the first
            // context goes on with the same window as before (its new list must bring its own jitter again).
            if (viewBinds) {
                const UINT other = 4096 + (fr % 64) * 256 + 128;
                ID3D11CommandList* part = nullptr; rec->FinishCommandList(TRUE, &part);
                if (part) { ctx->ExecuteCommandList(part, FALSE); part->Release(); }
                rec2->VSSetConstantBuffers1(0, 1, &ring, &other, &num);
                part = nullptr; rec2->FinishCommandList(FALSE, &part);
                if (part) { ctx->ExecuteCommandList(part, FALSE); part->Release(); }
                rec->VSSetConstantBuffers1(0, 1, &ring, &first, &num);
            }
            rec->Draw(3, 0);                                        // "G-buffer": the jittered scene
            rec->OMSetRenderTargets(2, rtvTaa, nullptr);
            rec->PSSetShaderResources(0, 5, srvJ);
            if (engine && (g_engine.kind == "blind" || g_engine.away)) { ID3D11ShaderResourceView* none = nullptr; rec->PSSetShaderResources(1, 1, &none); }
            rec->PSSetShader(psTaa, nullptr, 0);
            rec->Draw(4, 0);                                        // TAA
            ID3D11ShaderResourceView* nul5[5] = {}; rec->PSSetShaderResources(0, 5, nul5);
            if (!native) {
                rec->OMSetRenderTargets(1, &rtvC, nullptr);
                rec->PSSetShaderResources(8, 1, &srvB);
                rec->PSSetShader(psTup, nullptr, 0); rec->RSSetViewports(1, &vpO);
                rec->Draw(engine && g_engine.kind == "nopass" ? 6 : 4, 0); // TUP (DLSS replaces its result)
            }
            if (jitHud) {
                ID3D11ShaderResourceView* nul1 = nullptr; rec->PSSetShaderResources(8, 1, &nul1);
                rec->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 0);
                rec->VSSetShader(vsHudJ, nullptr, 0); rec->PSSetShader(psHudJ, nullptr, 0);
                rec->DrawIndexed(6, 0, 0);
            }
            ID3D11CommandList* cl = nullptr; rec->FinishCommandList(FALSE, &cl);
            if (cl) { ctx->ExecuteCommandList(cl, FALSE); cl->Release(); }
            if (Hdr() > 0 && fr == frames - 1) { Brightest(dev, ctx, colJ, "scene"); Brightest(dev, ctx, B, "after TAA"); Brightest(dev, ctx, C, "finished"); }
            if (outDir && fr >= frames - (wholeOut ? 1 : 24) && stg) { // centre crop 640x640 of the upscaled image
                ctx->CopyResource(stg, C);
                D3D11_MAPPED_SUBRESOURCE m;
                if (SUCCEEDED(ctx->Map(stg, 0, D3D11_MAP_READ, 0, &m))) {
                    char path[MAX_PATH]; snprintf(path, sizeof(path), "%s\\jt_%03d.raw", outDir, fr);
                    FILE* fo = fopen(path, "wb");
                    if (stripOut || wholeOut) for (UINT y = wholeOut ? 0 : 432; fo && y < (wholeOut ? OH : 600); ++y) fwrite((UINT8*)m.pData + y * m.RowPitch, 4, OW, fo);
                    else for (UINT y = (OH - 640) / 2; fo && y < (OH + 640) / 2; ++y) fwrite((UINT8*)m.pData + y * m.RowPitch + (OW - 640) / 2 * 4, 4, 640, fo);
                    if (fo) fclose(fo);
                    ctx->Unmap(stg, 0);
                }
            }
            if (engine && !otherFormat && fr % 20 == 19 && stg) { // the finished picture: is there one, also while the mod is still searching?
                ctx->CopyResource(stg, native ? B : C);
                D3D11_MAPPED_SUBRESOURCE m; if (SUCCEEDED(ctx->Map(stg, 0, D3D11_MAP_READ, 0, &m))) { g_engine.Picture((const uint8_t*)m.pData, m.RowPitch); ctx->Unmap(stg, 0); }
            }
            ID3D11Texture2D* bb = nullptr; sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb);
            static const bool drawOut = [] { const char* e = getenv("FAKE_DRAW"); return e && (*e == '1' || *e == 'p'); }();
            if (drawOut) DrawOut(dev, ctx, native ? B : C, bb);
            else if (bbW == OW && bbH == OH) ctx->CopyResource(bb, native ? B : C);
            else { const D3D11_BOX part{ 0, 0, 0, bbW, bbH, 1 }; ctx->CopySubresourceRegion(bb, 0, 0, 0, 0, C, 0, &part); }
            bb->Release();
            sc->Present(PresentSync(), 0);
            if (frameGen) sc->Present(0, 0); // FAKE_FRAMEGEN=1: like Smooth Motion, a second frame right after each one
            MSG m; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
            continue;
        }
        if (fr % 6 == 1) { // TUP + HUD recorded FIRST on another context, TAA afterwards; executed TAA list first (the game does this)
            ID3D11ShaderResourceView* nb = nullptr;
            rec2->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            rec2->VSSetShader(vs, nullptr, 0);
            rec2->OMSetRenderTargets(1, &rtvC, nullptr);
            rec2->PSSetShaderResources(8, 1, &srvB);
            rec2->PSSetShader(psTup, nullptr, 0); rec2->RSSetViewports(1, &vpO);
            rec2->Draw(4, 0);
            rec2->PSSetShaderResources(8, 1, &nb);
            rec2->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 0);
            rec2->VSSetShader(vsHud, nullptr, 0); rec2->PSSetShader(psHud, nullptr, 0);
            rec2->DrawIndexed(6, 0, 0);
            ID3D11CommandList* clTup = nullptr; rec2->FinishCommandList(FALSE, &clTup);
            rec->ClearState();
            writeView(rec, fr);
            rec->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
            const float z[4] = {}; rec->ClearRenderTargetView(rtvMot, z);
            rec->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            rec->VSSetShader(vs, nullptr, 0);
            rec->OMSetRenderTargets(2, rtvTaa, nullptr);
            rec->PSSetShaderResources(0, 5, srv);
            rec->PSSetShader(psTaa, nullptr, 0); rec->RSSetViewports(1, &vpR);
            rec->Draw(4, 0);
            ID3D11CommandList* clTaa = nullptr; rec->FinishCommandList(FALSE, &clTaa);
            if (clTaa) { ctx->ExecuteCommandList(clTaa, FALSE); clTaa->Release(); }
            if (clTup) { ctx->ExecuteCommandList(clTup, FALSE); clTup->Release(); }
            ID3D11Texture2D* bb = nullptr; sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb);
            ctx->CopyResource(bb, C); bb->Release();
            sc->Present(PresentSync(), 0);
            MSG m; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
            continue;
        }
        rec->ClearState();
        writeView(rec, fr);
        // "scene": depth and motion written like a G-buffer pass would
        rec->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, (fr & 1) ? 1.0f : 1.0f, 0);
        const float zero[4] = {}; rec->ClearRenderTargetView(rtvMot, zero);
        rec->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        rec->VSSetShader(vs, nullptr, 0);
        // TAA
        rec->OMSetRenderTargets(2, rtvTaa, nullptr);
        rec->PSSetShaderResources(0, 5, srv);
        rec->PSSetShader(psTaa, nullptr, 0); rec->RSSetViewports(1, &vpR);
        rec->Draw(4, 0);
        ID3D11ShaderResourceView* nul5[5] = {}; rec->PSSetShaderResources(0, 5, nul5);
        ID3D11DeviceContext3* cur = rec;
        if (fr % 3 == 2) { // the game sometimes ends its list right after TAA; TUP lands in the next list
            ID3D11CommandList* early = nullptr;
            hr = rec->FinishCommandList(FALSE, &early);
            if (early) { ctx->ExecuteCommandList(early, FALSE); early->Release(); }
            if (fr % 6 == 5) cur = rec2;
            cur->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            cur->VSSetShader(vs, nullptr, 0);
        }
        if (fr & 1) { // another draw between TAA and TUP on alternate frames (seen in quests)
            cur->OMSetRenderTargets(1, &rtvMot, nullptr);
            cur->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 0);
            cur->VSSetShader(vsHud, nullptr, 0); cur->PSSetShader(psHud, nullptr, 0);
            cur->DrawIndexed(6, 0, 0);
            cur->VSSetShader(vs, nullptr, 0);
        }
        // TUP: B -> C
        cur->OMSetRenderTargets(1, &rtvC, nullptr);
        cur->PSSetShaderResources(8, 1, &srvB);
        cur->PSSetShader(psTup, nullptr, 0); cur->RSSetViewports(1, &vpO);
        cur->Draw(4, 0);
        // HUD
        ID3D11ShaderResourceView* nul1 = nullptr; cur->PSSetShaderResources(8, 1, &nul1);
        cur->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 0);
        cur->VSSetShader(vsHud, nullptr, 0); cur->PSSetShader(psHud, nullptr, 0);
        cur->DrawIndexed(6, 0, 0);
        ID3D11CommandList* cl = nullptr;
        hr = cur->FinishCommandList(FALSE, &cl);
        if (cl) { ctx->ExecuteCommandList(cl, FALSE); cl->Release(); } else printf("FinishCommandList 0x%08lX\n", hr);
        ID3D11Texture2D* bb = nullptr; sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb);
        ctx->CopyResource(bb, C); bb->Release();
        sc->Present(PresentSync(), 0);
        MSG m; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
        if (fr == 2 || fr == frames - 1) printf("frame %d device removed reason 0x%08lX\n", fr, dev->GetDeviceRemovedReason());
    }
    {   // this process's video memory (supersampling test)
        IDXGIDevice* xd = nullptr; IDXGIAdapter* ad = nullptr; IDXGIAdapter3* a3 = nullptr; DXGI_QUERY_VIDEO_MEMORY_INFO mi{};
        if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&xd)) && SUCCEEDED(xd->GetAdapter(&ad)) && SUCCEEDED(ad->QueryInterface(__uuidof(IDXGIAdapter3), (void**)&a3))
            && SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi))) printf("video memory in use: %llu MB\n", (unsigned long long)mi.CurrentUsage >> 20);
        if (a3) a3->Release(); if (ad) ad->Release(); if (xd) xd->Release();
    }
    if (engine) g_engine.Report();
    { char ev[8]; // FAKE_END=close: the player closes the window; quit: leaves by the menu (the real game ends itself like that); crash
      if (GetEnvironmentVariableA("FAKE_END", ev, sizeof(ev))) { fflush(stdout); if (ev[0] == 'c' && ev[1] == 'l') DestroyWindow(wnd); else TerminateProcess(GetCurrentProcess(), ev[0] == 'q' ? 0 : 0xC0000005); } }
    printf("dlss mode done\n");
    Sleep(5600);
    return 0;
}

// ---------------------------------------------------------------- layer mode
// Models what NVIDIA Smooth Motion and the Steam overlay do around the game's swapchain (v20.1 crashed a few
// seconds after launch with Smooth Motion on: an endless ResizeBuffers loop between the mod and the Steam overlay).
// Both hook dxgi's code itself; here a 14-byte jump is written over the start of dxgi's CreateSwapChainForHwnd,
// ResizeBuffers and Present, and the original is called by putting the bytes back around the call.
//  - driver part: inside the game's CreateSwapChainForHwnd it first makes a swapchain of its own (hidden window)
//    through the factory's public method, then the game's. At start it resizes its own swapchain, and it presents
//    it after every game frame.
//  - overlay part: for each new swapchain it notes what the swapchain's vtable holds for ResizeBuffers and Present,
//    and later forwards to that when it is not dxgi's own function (chaining to whoever hooked the vtable).
// With the old class-wide vtable patch the value noted for the game's swapchain was the mod's hook (patched in when
// the driver part's swapchain was made), whose "original" is dxgi's function, i.e. this layer again.
struct InlineHook {
    uint8_t* at = nullptr; uint8_t saved[14] = {}; void* to = nullptr;
    void set(bool en)
    {
        DWORD old; VirtualProtect(at, 14, PAGE_EXECUTE_READWRITE, &old);
        if (en) { uint8_t j[14] = { 0xFF, 0x25, 0, 0, 0, 0 }; memcpy(j + 6, &to, 8); memcpy(at, j, 14); }
        else memcpy(at, saved, 14);
        VirtualProtect(at, 14, old, &old); FlushInstructionCache(GetCurrentProcess(), at, 14);
    }
    void install(void* target, void* hook) { at = (uint8_t*)target; to = hook; memcpy(saved, at, 14); set(true); }
};
static InlineHook g_lhCreate, g_lhResize, g_lhPresent;
struct LayerNoted { void* sc; void* resize; void* present; };
static LayerNoted g_noted[8]; static int g_nNoted = 0;
static HWND g_layerWnd = nullptr; static IDXGISwapChain1* g_layerSc = nullptr;
static int g_layerDepth = 0, g_layerChained = 0, g_layerCalls = 0;

typedef HRESULT(STDMETHODCALLTYPE* LCreateFn)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*,
                                              IDXGIOutput*, IDXGISwapChain1**);
typedef HRESULT(STDMETHODCALLTYPE* LResizeFn)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* LPresentFn)(IDXGISwapChain*, UINT, UINT);

static void LayerNote(IUnknown* sc)
{
    void** vt = *(void***)sc;
    if (g_nNoted < 8) g_noted[g_nNoted++] = { sc, vt[13], vt[8] };
    printf("layer: noted swapchain %p (ResizeBuffers %s, Present %s)\n", sc, vt[13] == g_lhResize.at ? "dxgi" : "hooked",
           vt[8] == g_lhPresent.at ? "dxgi" : "hooked");
}
static LayerNoted* LayerFind(void* sc) { for (int i = 0; i < g_nNoted; ++i) if (g_noted[i].sc == sc) return &g_noted[i]; return nullptr; }

static HRESULT STDMETHODCALLTYPE L_Create(IDXGIFactory2* f, IUnknown* dev, HWND w, const DXGI_SWAP_CHAIN_DESC1* d,
                                          const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fd, IDXGIOutput* o, IDXGISwapChain1** out)
{
    if (g_layerDepth == 0 && !g_layerSc) { // the game's call: the driver part's own swapchain first, via the public method
        ++g_layerDepth;
        DXGI_SWAP_CHAIN_DESC1 d2 = *d; d2.Width = 320; d2.Height = 180;
        HRESULT h = f->CreateSwapChainForHwnd(dev, g_layerWnd, &d2, nullptr, nullptr, &g_layerSc);
        printf("layer: own swapchain %p 0x%08lX\n", g_layerSc, h);
        --g_layerDepth;
    }
    g_lhCreate.set(false);
    HRESULT r = ((LCreateFn)g_lhCreate.at)(f, dev, w, d, fd, o, out);
    g_lhCreate.set(true);
    if (SUCCEEDED(r) && out && *out) LayerNote(*out);
    return r;
}
static HRESULT STDMETHODCALLTYPE L_Resize(IDXGISwapChain* sc, UINT n, UINT w, UINT h, DXGI_FORMAT fmt, UINT fl)
{
    ++g_layerCalls;
    LayerNoted* x = LayerFind(sc);
    if (x && x->resize != g_lhResize.at) { ++g_layerChained; return ((LResizeFn)x->resize)(sc, n, w, h, fmt, fl); }
    g_lhResize.set(false);
    HRESULT r = ((LResizeFn)g_lhResize.at)(sc, n, w, h, fmt, fl);
    g_lhResize.set(true);
    return r;
}
static HRESULT STDMETHODCALLTYPE L_Present(IDXGISwapChain* sc, UINT sync, UINT fl)
{
    ++g_layerCalls;
    LayerNoted* x = LayerFind(sc);
    if (x && x->present != g_lhPresent.at) { ++g_layerChained; return ((LPresentFn)x->present)(sc, sync, fl); }
    g_lhPresent.set(false);
    HRESULT r = ((LPresentFn)g_lhPresent.at)(sc, sync, fl);
    g_lhPresent.set(true);
    return r;
}

static bool InDxgi(void* p)
{
    HMODULE m = nullptr;
    return GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)p, &m) &&
           m == GetModuleHandleA("dxgi.dll");
}

// Before the game-style device exists: find dxgi's own functions through a throwaway factory/device/swapchain made
// past the mod's import hooks, then hook their code. False (test skipped) if they cannot be found clean.
static bool LayerSetup()
{
    WNDCLASSEXW wc{ sizeof(wc) }; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"fake_layer";
    RegisterClassExW(&wc);
    g_layerWnd = CreateWindowExW(0, L"fake_layer", L"layer", WS_OVERLAPPEDWINDOW, 0, 0, 320, 180, nullptr, nullptr, wc.hInstance, nullptr);
    auto cf = (HRESULT(WINAPI*)(UINT, REFIID, void**))GetProcAddress(LoadLibraryA("dxgi.dll"), "CreateDXGIFactory2");
    auto cd = (decltype(&D3D11CreateDevice))GetProcAddress(GetModuleHandleA("d3d11.dll"), "D3D11CreateDevice");
    IDXGIFactory2* f = nullptr; ID3D11Device* dev = nullptr; IDXGISwapChain1* sc = nullptr;
    if (!cf || !cd || FAILED(cf(0, __uuidof(IDXGIFactory2), (void**)&f))) { printf("layer: SKIP (no factory)\n"); return false; }
    void* create = (*(void***)f)[15];
    if (FAILED(cd(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, nullptr))) { printf("layer: SKIP (no device)\n"); return false; }
    DXGI_SWAP_CHAIN_DESC1 d{}; d.Width = 64; d.Height = 64; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 2; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    HRESULT hr = ((LCreateFn)create)(f, dev, g_layerWnd, &d, nullptr, nullptr, &sc);
    if (FAILED(hr) || !sc) { printf("layer: SKIP (probe swapchain 0x%08lX)\n", hr); return false; }
    void* resize = (*(void***)sc)[13]; void* present = (*(void***)sc)[8];
    sc->Release(); dev->Release(); f->Release();
    if (!InDxgi(create) || !InDxgi(resize) || !InDxgi(present)) { printf("layer: SKIP (dxgi functions already hooked)\n"); return false; }
    g_lhCreate.install(create, (void*)&L_Create);
    g_lhResize.install(resize, (void*)&L_Resize);
    g_lhPresent.install(present, (void*)&L_Present);
    printf("layer: dxgi CreateSwapChainForHwnd / ResizeBuffers / Present hooked\n");
    return true;
}

// modes: imm  - device from the IAT import, TAA drawn on the immediate context
//        dyn  - a throwaway IAT device first, then the real one via GetProcAddress (bypasses the IAT hook)
//        haz  - motion texture still bound as an RTV when set as SRV (runtime drops it)
//        win  - imm + a window and flip swapchain from CreateDXGIFactory2, presented every frame (overlay test)
//        layer - win with a Smooth Motion / Steam overlay style layer hooked into dxgi (see LayerSetup)
//        def3 - IAT device, TAA recorded on a CreateDeferredContext3 context and run via ExecuteCommandList
// mip mode: which mip level the GPU samples through three game-style samplers (anisotropic wrap, trilinear wrap,
// trilinear clamp), drawn on a deferred context. A 256x256 texture drawn into 64x64 pixels selects mip 2; each mip
// holds the value 10*level+5 so the result names the level. With the mod's mip bias of -1 (render scale 50%) the two
// material samplers should land on mip 1 and the clamped one stay on mip 2.
static void ProbeDevice() // like the game: a probe device (with a sampler) is created and released before the real one
{
    ID3D11Device* pd = nullptr; ID3D11DeviceContext* pc = nullptr; D3D_FEATURE_LEVEL fl;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &pd, &fl, &pc))) return;
    D3D11_SAMPLER_DESC sdp{}; sdp.Filter = D3D11_FILTER_ANISOTROPIC; sdp.MaxAnisotropy = 8; sdp.MaxLOD = D3D11_FLOAT32_MAX;
    sdp.AddressU = sdp.AddressV = sdp.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    ID3D11SamplerState* ps0 = nullptr; pd->CreateSamplerState(&sdp, &ps0);
    if (ps0) ps0->Release();
    pc->Release();
    printf("probe device released (refs left %lu)\n", pd->Release());
}

static int RunMipMode(ID3D11Device* dev, ID3D11DeviceContext* ctx)
{
    static const char* hlsl = R"(
Texture2D<float> t : register(t0); SamplerState s0 : register(s0), s1 : register(s1), s2 : register(s2);
float4 VS(uint id : SV_VertexID) : SV_Position { float2 uv = float2((id << 1) & 2, id & 2); return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); }
float4 PS(float4 p : SV_Position) : SV_Target { float2 uv = p.xy / 64; return float4(t.Sample(s0, uv), t.Sample(s1, uv), t.Sample(s2, uv), 1); }
)";
    ID3DBlob *vb = nullptr, *pb = nullptr;
    D3DCompile(hlsl, strlen(hlsl), "mip", nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vb, nullptr);
    D3DCompile(hlsl, strlen(hlsl), "mip", nullptr, nullptr, "PS", "ps_5_0", 0, 0, &pb, nullptr);
    ID3D11VertexShader* vs; ID3D11PixelShader* ps;
    dev->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &ps);
    D3D11_TEXTURE2D_DESC td{ 256, 256, 9, 1, DXGI_FORMAT_R8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
    static UINT8 lv[9][256 * 256]; D3D11_SUBRESOURCE_DATA sd[9];
    for (int m = 0; m < 9; ++m) { UINT w = 256 >> m; memset(lv[m], 10 * m + 5, w * w); sd[m] = { lv[m], w, 0 }; }
    ID3D11Texture2D* tx; dev->CreateTexture2D(&td, sd, &tx);
    ID3D11ShaderResourceView* srv; dev->CreateShaderResourceView(tx, nullptr, &srv);
    D3D11_SAMPLER_DESC a{}; a.Filter = D3D11_FILTER_ANISOTROPIC; a.MaxAnisotropy = 8; a.AddressU = a.AddressV = a.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    a.ComparisonFunc = D3D11_COMPARISON_NEVER; a.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_SAMPLER_DESC b = a; b.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; b.MaxAnisotropy = 1;
    D3D11_SAMPLER_DESC c = b; c.AddressU = c.AddressV = c.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    ID3D11SamplerState* smp[3]; dev->CreateSamplerState(&a, &smp[0]); dev->CreateSamplerState(&b, &smp[1]); dev->CreateSamplerState(&c, &smp[2]);
    D3D11_TEXTURE2D_DESC rd{ 64, 64, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0 };
    ID3D11Texture2D* rt; dev->CreateTexture2D(&rd, nullptr, &rt);
    ID3D11RenderTargetView* rtv; dev->CreateRenderTargetView(rt, nullptr, &rtv);
    rd.Usage = D3D11_USAGE_STAGING; rd.BindFlags = 0; rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* stg; dev->CreateTexture2D(&rd, nullptr, &stg);
    ID3D11DeviceContext* rec = nullptr; dev->CreateDeferredContext(0, &rec);
    D3D11_VIEWPORT vp{ 0, 0, 64, 64, 0, 1 };
    for (int f = 0; f < 60; ++f) { // ~1 s: the mod's monitor thread publishes the bias within 30 ms
        rec->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        rec->VSSetShader(vs, nullptr, 0); rec->PSSetShader(ps, nullptr, 0);
        rec->PSSetShaderResources(0, 1, &srv); rec->PSSetSamplers(0, 3, smp);
        rec->OMSetRenderTargets(1, &rtv, nullptr); rec->RSSetViewports(1, &vp);
        rec->Draw(3, 0);
        ID3D11CommandList* cl = nullptr; rec->FinishCommandList(FALSE, &cl);
        if (cl) { ctx->ExecuteCommandList(cl, FALSE); cl->Release(); }
        ctx->Flush(); Sleep(16);
    }
    ctx->CopyResource(stg, rt);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(stg, 0, D3D11_MAP_READ, 0, &m))) { printf("mip readback failed\n"); return 1; }
    const UINT8* px = (const UINT8*)m.pData + 32 * m.RowPitch + 32 * 4;
    auto lvl = [](UINT8 v) { return (v - 5) / 10.0; };
    printf("mip result: anisotropic+wrap -> mip %.1f, trilinear+wrap -> mip %.1f, trilinear+clamp -> mip %.1f\n", lvl(px[0]), lvl(px[1]), lvl(px[2]));
    ctx->Unmap(stg, 0);
    Sleep(5200); // let the status line report
    return 0;
}

// RELINK_TEST_PROFILE=1 (perf mode): a sampling profiler for the frame thread. Every ~100 us the thread is suspended
// and its instruction pointer recorded; at the end, time per module and the mod's top functions (needs its .pdb).
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")
static volatile bool g_profRun = false;
static std::vector<DWORD64>* g_profIps = nullptr;
static DWORD WINAPI ProfThread(LPVOID target)
{
    HANDLE th = (HANDLE)target;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    LARGE_INTEGER f, t0, t; QueryPerformanceFrequency(&f);
    while (g_profRun) {
        QueryPerformanceCounter(&t0);
        do { QueryPerformanceCounter(&t); } while ((t.QuadPart - t0.QuadPart) * 10000 < f.QuadPart && g_profRun);
        if (SuspendThread(th) == (DWORD)-1) break;
        CONTEXT c{}; c.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(th, &c)) g_profIps->push_back(c.Rip);
        ResumeThread(th);
    }
    return 0;
}
static HANDLE ProfStart()
{
    char ev[4]; if (!GetEnvironmentVariableA("RELINK_TEST_PROFILE", ev, 4) || ev[0] != '1') return nullptr;
    HANDLE me = nullptr; DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &me, 0, FALSE, DUPLICATE_SAME_ACCESS);
    g_profIps = new std::vector<DWORD64>(); g_profIps->reserve(1 << 20);
    g_profRun = true;
    return CreateThread(nullptr, 0, ProfThread, me, 0, nullptr);
}
static void ProfReport(HANDLE pt)
{
    if (!pt) return;
    g_profRun = false; WaitForSingleObject(pt, INFINITE);
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    struct Row { std::string name; size_t n; };
    std::vector<Row> mods, funcs;
    auto add = [](std::vector<Row>& v, const std::string& k) { for (auto& r : v) if (r.name == k) { ++r.n; return; } v.push_back({ k, 1 }); };
    HMODULE self = nullptr; GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, L"dinput8.dll", &self);
    for (DWORD64 ip : *g_profIps) {
        HMODULE m = nullptr; char name[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)ip, &m)) {
            GetModuleFileNameA(m, name, MAX_PATH);
        }
        const char* base = strrchr(name, '\\'); base = base ? base + 1 : name;
        add(mods, base);
        if (m && m == self) {
            char buf[sizeof(SYMBOL_INFO) + 256] = {}; auto* si = (SYMBOL_INFO*)buf; si->SizeOfStruct = sizeof(SYMBOL_INFO); si->MaxNameLen = 255;
            DWORD64 disp = 0;
            add(funcs, SymFromAddr(GetCurrentProcess(), ip, &disp, si) ? si->Name : "?");
        }
    }
    auto top = [](std::vector<Row>& v, const char* title, size_t total, int n) {
        std::sort(v.begin(), v.end(), [](const Row& a, const Row& b) { return a.n > b.n; });
        printf("profile %s (%zu samples):\n", title, total);
        for (int i = 0; i < n && i < (int)v.size(); ++i) printf("  %5.1f%%  %s\n", 100.0 * v[i].n / total, v[i].name.c_str());
    };
    const size_t total = g_profIps->size(); size_t inSelf = 0; for (auto& r : funcs) inSelf += r.n;
    top(mods, "by module", total, 8);
    if (inSelf) top(funcs, "inside the mod", total, 16);
}

// perf: CPU cost of a game-sized frame, to compare with and without the mod (run the same exe in a folder without
// dinput8.dll for the baseline). Per frame, on 3 deferred contexts like the game's workers, 600 times each: Map
// NO_OVERWRITE of a 64 KB constant-buffer ring + Unmap, VSSetConstantBuffers1 slot 0 (48 constants, the game's view
// window shape), PSSetShaderResources x4, PSSetSamplers x2 (one material sampler), a draw; OMSetRenderTargets every
// 25 draws. Then FinishCommandList and ExecuteCommandList on the immediate context. Prints median and mean CPU us/frame.
// perfmt: 400 of these draws on each of seven threads at once (the game records its command lists on about that many; FAKE_THREADS=<n>).
// Prints what all of them take together: work that several threads write to the same place costs more here than on one thread.
static int RunPerfMode(ID3D11Device* dev, ID3D11DeviceContext* imm, bool threads)
{
    ID3D11VertexShader* vs = nullptr; ID3D11PixelShader* ps = nullptr;
    ID3DBlob* b = Compile("VS", "vs_5_0"); dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &vs); b->Release();
    b = Compile("PSNoTex", "ps_5_0"); dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &ps); b->Release();
    ID3D11ShaderResourceView* srv[16] = {};
    for (auto& s : srv) { ID3D11Texture2D* t = Tex(dev, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 16, 16); dev->CreateShaderResourceView(t, nullptr, &s); t->Release(); }
    ID3D11RenderTargetView* rtv[2] = {};
    for (auto& r : rtv) { ID3D11Texture2D* t = Tex(dev, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, 64, 64); dev->CreateRenderTargetView(t, nullptr, &r); t->Release(); }
    ID3D11SamplerState* smp[2] = {};
    {
        D3D11_SAMPLER_DESC d{}; d.Filter = D3D11_FILTER_ANISOTROPIC; d.MaxAnisotropy = 8; d.AddressU = d.AddressV = d.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        d.MaxLOD = D3D11_FLOAT32_MAX; dev->CreateSamplerState(&d, &smp[0]); // material: gets the mip bias
        d.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; d.AddressU = d.AddressV = d.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; d.MaxAnisotropy = 1;
        dev->CreateSamplerState(&d, &smp[1]);                                // post-processing: unchanged
    }
    ID3D11Buffer* ring = nullptr;
    { D3D11_BUFFER_DESC d{}; d.ByteWidth = 65536; d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER; d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE; dev->CreateBuffer(&d, nullptr, &ring); }
    ID3D11DeviceContext1* defs[3] = {};
    for (auto& c : defs) { ID3D11DeviceContext* d = nullptr; dev->CreateDeferredContext(0, &d); d->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c); d->Release(); }
    D3D11_VIEWPORT vp{ 0, 0, 64, 64, 0, 1 };
    int frames = 600;
    { char ev[16]; if (GetEnvironmentVariableA("RELINK_TEST_FRAMES", ev, sizeof(ev)) && atoi(ev) > 0) frames = atoi(ev); }
    if (threads) {
        const char* tn = getenv("FAKE_THREADS"); const int n = tn && atoi(tn) > 0 && atoi(tn) < 8 ? atoi(tn) : 7;
        struct Worker { ID3D11DeviceContext1* c; ID3D11Buffer* ring; ID3D11CommandList* cl; std::vector<double> kc; std::thread t; } w[7]; std::atomic<int> go{ 0 }, done{ 0 };
        for (int k = 0; k < n; ++k) {
            ID3D11DeviceContext* d = nullptr; dev->CreateDeferredContext(0, &d); d->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&w[k].c); d->Release();
            D3D11_BUFFER_DESC bd{}; bd.ByteWidth = 65536; bd.Usage = D3D11_USAGE_DYNAMIC; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE; dev->CreateBuffer(&bd, nullptr, &w[k].ring);
            w[k].t = std::thread([&, k] {
                SetThreadAffinityMask(GetCurrentThread(), 1ull << (2 * k + 2)); SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
                ID3D11DeviceContext1* c = w[k].c;
                for (int fr = 1; fr <= frames; ++fr) {
                    while (go < fr) YieldProcessor();
                    ULONG64 c0 = 0, c1 = 0; QueryThreadCycleTime(GetCurrentThread(), &c0);
                    c->VSSetShader(vs, nullptr, 0); c->PSSetShader(ps, nullptr, 0); c->RSSetViewports(1, &vp); c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    UINT off = 0;
                    for (int i = 0; i < 400; ++i) {
                        if (i % 25 == 0) c->OMSetRenderTargets(1, &rtv[(i / 25) & 1], nullptr);
                        D3D11_MAPPED_SUBRESOURCE m{}; if (off + 768 > 65536) off = 0;
                        if (SUCCEEDED(c->Map(w[k].ring, 0, off ? D3D11_MAP_WRITE_NO_OVERWRITE : D3D11_MAP_WRITE_DISCARD, 0, &m))) { memset((char*)m.pData + off, 0, 768); c->Unmap(w[k].ring, 0); }
                        const UINT first = off / 16, num = 48; c->VSSetConstantBuffers1(0, 1, &w[k].ring, &first, &num); off += 768;
                        c->PSSetShaderResources(0, 4, &srv[(i * 4) & 15]);
                        ID3D11SamplerState* s2[2] = { smp[i & 1], smp[(i + 1) & 1] }; c->PSSetSamplers(0, 2, s2);
                        if (i & 1) c->Draw(36, 0); else c->DrawIndexed(36, 0, 0);
                    }
                    c->FinishCommandList(FALSE, &w[k].cl);
                    QueryThreadCycleTime(GetCurrentThread(), &c1); w[k].kc.push_back((c1 - c0) / 1000.0); ++done;
                }
            });
        }
        SetThreadAffinityMask(GetCurrentThread(), 3); HANDLE prof = ProfStart();
        for (int fr = 1; fr <= frames; ++fr) {
            done = 0; go = fr; while (done < n) YieldProcessor();
            for (int k = 0; k < n; ++k) { imm->ExecuteCommandList(w[k].cl, FALSE); w[k].cl->Release(); w[k].cl = nullptr; }
            imm->Flush();
            if ((fr & 7) == 7) { D3D11_QUERY_DESC qd{ D3D11_QUERY_EVENT, 0 }; ID3D11Query* q = nullptr; dev->CreateQuery(&qd, &q); imm->End(q); while (imm->GetData(q, nullptr, 0, 0) == S_FALSE) Sleep(0); q->Release(); }
        }
        ProfReport(prof);
        std::vector<double> v; for (auto& x : w) if (x.t.joinable()) x.t.join();
        for (int fr = frames / 6; fr < frames; ++fr) { double s = 0; for (int k = 0; k < n; ++k) s += w[k].kc[fr]; v.push_back(s); }
        std::sort(v.begin(), v.end());
        printf("perfmt: %d threads, %d frames, all threads together per frame: min %.0f kcycles, median %.0f kcycles, p95 %.0f kcycles (%d draws, Maps, view binds, SRV and sampler binds)\n", n, (int)v.size(), v[0], v[v.size() / 2], v[v.size() * 95 / 100], n * 400);
        return 0;
    }
    SetThreadAffinityMask(GetCurrentThread(), 1ull << 2); SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST); // less noise
    double* us = new double[frames];
    HANDLE prof = ProfStart();
    for (int fr = 0; fr < frames; ++fr) {
        ULONG64 c0 = 0; QueryThreadCycleTime(GetCurrentThread(), &c0);
        for (auto* c : defs) {
            c->VSSetShader(vs, nullptr, 0); c->PSSetShader(ps, nullptr, 0); c->RSSetViewports(1, &vp);
            c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            UINT off = 0;
            for (int i = 0; i < 600; ++i) {
                if (i % 25 == 0) c->OMSetRenderTargets(1, &rtv[(i / 25) & 1], nullptr);
                D3D11_MAPPED_SUBRESOURCE m{};
                if (off + 768 > 65536) off = 0;
                if (SUCCEEDED(c->Map(ring, 0, off ? D3D11_MAP_WRITE_NO_OVERWRITE : D3D11_MAP_WRITE_DISCARD, 0, &m))) { memset((char*)m.pData + off, 0, 768); c->Unmap(ring, 0); }
                const UINT first = off / 16, num = 48;
                c->VSSetConstantBuffers1(0, 1, &ring, &first, &num);
                off += 768;
                c->PSSetShaderResources(0, 4, &srv[(i * 4) & 15]);
                ID3D11SamplerState* s2[2] = { smp[i & 1], smp[(i + 1) & 1] };
                c->PSSetSamplers(0, 2, s2);
                if (i & 1) c->Draw(36, 0); else c->DrawIndexed(36, 0, 0);
            }
            ID3D11CommandList* cl = nullptr;
            c->FinishCommandList(FALSE, &cl);
            imm->ExecuteCommandList(cl, FALSE); cl->Release();
        }
        imm->Flush();
        ULONG64 c1 = 0; QueryThreadCycleTime(GetCurrentThread(), &c1);
        us[fr] = (c1 - c0) / 1000.0; // kcycles spent by this thread (no GPU waits, no preemption)
        if ((fr & 15) == 15) { // let the GPU drain now and then so queues do not grow without bound
            D3D11_QUERY_DESC qd{ D3D11_QUERY_EVENT, 0 }; ID3D11Query* q = nullptr; dev->CreateQuery(&qd, &q);
            imm->End(q); while (imm->GetData(q, nullptr, 0, 0) == S_FALSE) Sleep(0); q->Release();
        }
    }
    ProfReport(prof);
    const int skip = frames / 6; // warm-up (hook install, sampler copies)
    std::vector<double> v(us + skip, us + frames);
    std::sort(v.begin(), v.end());
    double mean = 0; for (double x : v) mean += x; mean /= v.size();
    printf("perf: %d frames, CPU per frame: min %.0f kcycles, median %.0f kcycles, mean %.0f kcycles, p95 %.0f kcycles (1800 draws, 1800 Map, 1800 SRV binds, 1800 sampler binds, 72 RT binds, 3 command lists)\n",
           (int)v.size(), v[0], v[v.size() / 2], mean, v[v.size() * 95 / 100]);
    delete[] us;
    return 0;
}

// NVIDIA's NGX starts ten nvngx_update.exe with every program that uses it; they work one after the other, about 6 s in all. Many tests
// side by side started them faster than that: 1,672 waited at once and held 45 GB. So this program may not start others;
// RELINK_TEST_UPDATER=1 leaves it as it is in a game.
static void NoOtherPrograms()
{
    char e[4] = ""; if (GetEnvironmentVariableA("RELINK_TEST_UPDATER", e, sizeof(e)) && e[0] == '1') return;
    const HANDLE j = CreateJobObjectW(nullptr, nullptr); // open until the program ends
    JOBOBJECT_BASIC_LIMIT_INFORMATION b{}; b.LimitFlags = JOB_OBJECT_LIMIT_ACTIVE_PROCESS; b.ActiveProcessLimit = 1;
    if (!j || !SetInformationJobObject(j, JobObjectBasicLimitInformation, &b, sizeof(b)) || !AssignProcessToJobObject(j, GetCurrentProcess()))
        printf("NOTE: other programs can still be started (%lu)\n", GetLastError());
}

int main(int argc, char** argv)
{
    NoOtherPrograms();
    // keep the dinput8 import alive (this is what loads the proxy)
    volatile auto keep = &DirectInput8Create; (void)keep;
    const char* mode = argc > 1 ? argv[1] : "imm";
    printf("mode %s\n", mode);
    { // RELINK_TEST_LOADASI=<file>: load a DLL first thing, the way an ASI loader loads its plugins
        wchar_t asi[MAX_PATH];
        if (GetEnvironmentVariableW(L"RELINK_TEST_LOADASI", asi, MAX_PATH)) printf("loaded %ls as a plugin: %s\n", asi, LoadLibraryW(asi) ? "ok" : "FAILED");
    }
    { // RELINK_TEST_DINPUT=1: create DirectInput + a keyboard device through the game's import, like the game does
        wchar_t ev[4];
        if (GetEnvironmentVariableW(L"RELINK_TEST_DINPUT", ev, 4) && ev[0] == L'1') {
            static const GUID iid = { 0xBF798031, 0x483A, 0x4DA2, { 0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00 } }; // IID_IDirectInput8W
            static const GUID kb = { 0x6F1D2B61, 0xD5A0, 0x11CF, { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };  // GUID_SysKeyboard
            void* di = nullptr;
            HRESULT h = DirectInput8Create(GetModuleHandleW(nullptr), 0x0800, iid, &di, nullptr);
            void* dev = nullptr; HRESULT hd = E_FAIL;
            if (SUCCEEDED(h) && di) hd = ((HRESULT(STDMETHODCALLTYPE*)(void*, REFGUID, void**, void*))(*(void***)di)[3])(di, kb, &dev, nullptr);
            printf("DirectInput8Create 0x%08lX, keyboard device 0x%08lX\n", h, hd);
        }
    }

    const bool layer = !strcmp(mode, "layer");
    if (layer && !LayerSetup()) return 3;
    if (!strcmp(mode, "mip")) ProbeDevice(); // the game creates and releases probe devices first
    ID3D11Device* dev; ID3D11DeviceContext* ctx; D3D_FEATURE_LEVEL fl;
    // FAKE_D3D_DEBUG=1: D3D11 debug layer (needs the Windows "Graphics Tools" feature); dlss/jit modes print its
    // errors and warnings at the end, grouped by message
    UINT devFlags = 0;
    { char ev[4]; if (GetEnvironmentVariableA("FAKE_D3D_DEBUG", ev, 4) && ev[0] == '1') devFlags = D3D11_CREATE_DEVICE_DEBUG; }
    // FAKE_ADAPTER=<text>: create the device on the first GPU whose name contains <text> (e.g. "Radeon" for an AMD
    // integrated GPU next to an NVIDIA card), so the FSR runtime can be checked on that GPU
    IDXGIAdapter1* pick = nullptr;
    {
        char want[64] = "";
        if (GetEnvironmentVariableA("FAKE_ADAPTER", want, sizeof(want)) && want[0]) {
            IDXGIFactory1* fac = nullptr;
            if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&fac))) {
                IDXGIAdapter1* a = nullptr;
                for (UINT i = 0; !pick && fac->EnumAdapters1(i, &a) == S_OK; ++i) {
                    DXGI_ADAPTER_DESC1 d{}; a->GetDesc1(&d);
                    char name[128]; WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof(name), nullptr, nullptr);
                    if (strstr(name, want)) { pick = a; printf("FAKE_ADAPTER: using %s\n", name); } else a->Release();
                }
                fac->Release();
            }
            if (!pick) { printf("FAKE_ADAPTER: no GPU name contains \"%s\"\n", want); return 1; }
        }
    }
    const char* csEnv = getenv("FAKE_COMPUTE"); static const D3D_FEATURE_LEVEL want[] = { D3D_FEATURE_LEVEL_11_1 }; const bool l111 = csEnv && atoi(csEnv) > 7; // more than 8 UAV slots
    HRESULT hr = D3D11CreateDevice(pick, pick ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, devFlags, l111 ? want : nullptr, l111 ? 1 : 0,
                                   D3D11_SDK_VERSION, &dev, &fl, &ctx);
    if (pick) pick->Release();
    printf("D3D11CreateDevice 0x%08lX%s\n", hr, devFlags ? " (debug layer)" : "");
    if (FAILED(hr)) return 1;
    ID3D11InfoQueue* iq = nullptr;
    if (devFlags && SUCCEEDED(dev->QueryInterface(__uuidof(ID3D11InfoQueue), (void**)&iq))) iq->SetMessageCountLimit(100000);
    auto debugReport = [&](int rc) {
        if (!iq) return rc;
        std::vector<std::pair<int, std::string>> seen; // message id -> first text; count kept in a parallel vector
        std::vector<int> counts;
        int errors = 0, warnings = 0;
        const UINT64 n = iq->GetNumStoredMessages();
        for (UINT64 i = 0; i < n; ++i) {
            SIZE_T len = 0; iq->GetMessage(i, nullptr, &len);
            std::vector<char> buf(len); auto* msg = (D3D11_MESSAGE*)buf.data();
            if (FAILED(iq->GetMessage(i, msg, &len)) || msg->Severity > D3D11_MESSAGE_SEVERITY_WARNING) continue;
            (msg->Severity == D3D11_MESSAGE_SEVERITY_WARNING ? warnings : errors)++;
            size_t k = 0; while (k < seen.size() && seen[k].first != (int)msg->ID) ++k;
            if (k == seen.size()) { seen.emplace_back((int)msg->ID, std::string(msg->pDescription, msg->DescriptionByteLength ? msg->DescriptionByteLength - 1 : 0)); counts.push_back(0); }
            counts[k]++;
        }
        printf("debug layer: %d errors, %d warnings, %d distinct (of %llu stored messages)\n", errors, warnings, (int)seen.size(), n);
        for (size_t k = 0; k < seen.size() && k < 40; ++k) printf("  [%d x%d] %.400s\n", seen[k].first, counts[k], seen[k].second.c_str());
        iq->Release();
        return rc;
    };
    if (!strcmp(mode, "dlss")) return debugReport(RunDlssMode(dev, ctx, false));
    if (!strcmp(mode, "jit")) return debugReport(RunDlssMode(dev, ctx, true));
    if (!strcmp(mode, "mip")) return RunMipMode(dev, ctx);
    if (!strcmp(mode, "perf")) return RunPerfMode(dev, ctx, false);
    if (!strcmp(mode, "perfmt")) return RunPerfMode(dev, ctx, true);
    if (!strcmp(mode, "dyn")) {
        ctx->Release(); dev->Release();
        auto f = (decltype(&D3D11CreateDevice))GetProcAddress(GetModuleHandleA("d3d11.dll"), "D3D11CreateDevice");
        hr = f(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);
        printf("dynamic D3D11CreateDevice 0x%08lX\n", hr);
        if (FAILED(hr)) return 1;
    }
    ID3D11DeviceContext* rec = ctx; // context the frame is recorded on
    if (!strcmp(mode, "def3")) {
        ID3D11Device3* d3 = nullptr; ID3D11DeviceContext3* c3 = nullptr;
        if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device3), (void**)&d3)) || FAILED(d3->CreateDeferredContext3(0, &c3))) { printf("no Device3\n"); return 1; }
        rec = c3; d3->Release();
        printf("recording on deferred context %p\n", rec);
    }
    ID3D11DeviceContext* def = nullptr; dev->CreateDeferredContext(0, &def);

    // win: window + swapchain the way the game makes them (CreateDXGIFactory2 -> CreateSwapChainForHwnd)
    IDXGISwapChain1* sc = nullptr; ID3D11RenderTargetView* bbRtv = nullptr; HWND wnd = nullptr;
    if (!strcmp(mode, "win") || layer) {
        WNDCLASSEXW wc{ sizeof(wc) }; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"fake_game";
        RegisterClassExW(&wc);
        RECT r{ 0, 0, 960, 540 }; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        wnd = CreateWindowExW(0, L"fake_game", L"fake_game overlay test", WS_OVERLAPPEDWINDOW, 40, 40, r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
        if (!Hidden()) ShowWindow(wnd, SW_SHOWNOACTIVATE);
        IDXGIFactory2* f = nullptr;
        hr = CreateDXGIFactory2(0, __uuidof(IDXGIFactory2), (void**)&f);
        DXGI_SWAP_CHAIN_DESC1 d{}; d.Width = 960; d.Height = 540; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 2; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        hr = f->CreateSwapChainForHwnd(dev, wnd, &d, nullptr, nullptr, &sc);
        printf("CreateSwapChainForHwnd 0x%08lX\n", hr);
        f->Release();
        if (FAILED(hr)) return 1;
        if (g_layerSc) printf("layer: own swapchain ResizeBuffers 0x%08lX\n", g_layerSc->ResizeBuffers(0, 640, 360, DXGI_FORMAT_UNKNOWN, 0));
        ID3D11Texture2D* bb = nullptr; sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb);
        dev->CreateRenderTargetView(bb, nullptr, &bbRtv); bb->Release();
    }

    // RTVs
    auto rt0 = Tex(dev, DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    auto rt1 = Tex(dev, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET);
    ID3D11RenderTargetView* rtv[2]; dev->CreateRenderTargetView(rt0, nullptr, &rtv[0]); dev->CreateRenderTargetView(rt1, nullptr, &rtv[1]);

    // SRVs: colour, history, depth, prev depth, motion
    auto col = Tex(dev, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
    auto his = Tex(dev, DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_SHADER_RESOURCE);
    auto dz0 = Tex(dev, DXGI_FORMAT_R32G8X24_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
    auto dz1 = Tex(dev, DXGI_FORMAT_R32G8X24_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
    // motion texture with a known gradient so the dump can be verified
    D3D11_TEXTURE2D_DESC mt{}; mt.Width = 64; mt.Height = 32; mt.MipLevels = 1; mt.ArraySize = 1; mt.Format = DXGI_FORMAT_R16G16_FLOAT;
    mt.SampleDesc.Count = 1; mt.Usage = D3D11_USAGE_DEFAULT; mt.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    static UINT16 px[32][64][2];
    auto half = [](float f) { UINT32 b = *(UINT32*)&f; return (UINT16)(((b >> 16) & 0x8000) | ((((b >> 23) & 0xff) - 112) << 10) | ((b >> 13) & 0x3ff)); };
    for (int y = 0; y < 32; ++y) for (int x = 0; x < 64; ++x) { px[y][x][0] = half(0.25f + x / 256.0f); px[y][x][1] = half(0.25f + y / 256.0f); }
    D3D11_SUBRESOURCE_DATA sd{ px, 64 * 4, 0 };
    ID3D11Texture2D* mot; dev->CreateTexture2D(&mt, &sd, &mot);
    ID3D11RenderTargetView* rtvMot; dev->CreateRenderTargetView(mot, nullptr, &rtvMot);
    const bool haz = !strcmp(mode, "haz"); // motion still bound as an RTV when it is set as an SRV

    D3D11_SHADER_RESOURCE_VIEW_DESC dv{}; dv.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    dv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; dv.Texture2D.MipLevels = 1;
    ID3D11ShaderResourceView* srv[5];
    dev->CreateShaderResourceView(col, nullptr, &srv[0]);
    srv[1] = Srv(dev, his, DXGI_FORMAT_R11G11B10_FLOAT);
    dev->CreateShaderResourceView(dz0, &dv, &srv[2]);
    dev->CreateShaderResourceView(dz1, &dv, &srv[3]);
    dev->CreateShaderResourceView(mot, nullptr, &srv[4]);

    // real pipeline so the driver gets valid work
    ID3DBlob* vsb = Compile("VS", "vs_5_0"); ID3DBlob* psb = Compile("PS", "ps_5_0"); ID3DBlob* ps2b = Compile("PSNoTex", "ps_5_0");
    ID3D11VertexShader* vs; ID3D11PixelShader* ps; ID3D11PixelShader* ps2;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
    dev->CreatePixelShader(ps2b->GetBufferPointer(), ps2b->GetBufferSize(), nullptr, &ps2);
    UINT16 idx[6] = { 0, 1, 2, 0, 2, 1 };
    D3D11_BUFFER_DESC bd{ sizeof(idx), D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER, 0, 0, 0 };
    D3D11_SUBRESOURCE_DATA id{ idx, 0, 0 }; ID3D11Buffer* ib; dev->CreateBuffer(&bd, &id, &ib);
    D3D11_VIEWPORT vp{ 0, 0, 64, 32, 0, 1 };
    auto bindPipeline = [&](ID3D11DeviceContext* c, ID3D11PixelShader* p) {
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 0);
        c->VSSetShader(vs, nullptr, 0); c->PSSetShader(p, nullptr, 0); c->RSSetViewports(1, &vp);
    };

    void** vt = *(void***)ctx;
    HMODULE d3d = GetModuleHandleA("d3d11.dll"), me = GetModuleHandleA("dinput8.dll");
    auto who = [&](void* p) {
        HMODULE m = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)p, &m);
        return m == me ? "HOOK" : m == d3d ? "d3d11" : "other";
    };
#define PROBE(tag) printf("  %-28s vt=%p Draw[13]=%p(%s) DrawIndexed[12]=%p(%s)\n", tag, *(void**)ctx, vt[13], who(vt[13]), vt[12], who(vt[12]))
    int kFrames = sc ? 90 : 30;
    if (sc) { char ev[16]; if (GetEnvironmentVariableA("RELINK_TEST_FRAMES", ev, sizeof(ev)) && atoi(ev) > 0) kFrames = atoi(ev); } // longer overlay runs (frame-graph cost)
    for (int frame = 0; frame < kFrames; ++frame) {
        if (frame < 2) { printf("frame %d\n", frame); PROBE("start"); }
        rec->ClearState();               // runtime may toggle slots here too
        bindPipeline(rec, ps);
        if (haz) { rec->OMSetRenderTargets(1, &rtvMot, nullptr); rec->PSSetShaderResources(0, 5, srv); }
        rec->OMSetRenderTargets(2, rtv, nullptr);
        if (!haz) rec->PSSetShaderResources(0, 5, srv);
        if (haz && frame == 0) {
            ID3D11ShaderResourceView* chk = nullptr; rec->PSGetShaderResources(4, 1, &chk);
            printf("haz: t4 at draw time is %s\n", chk ? "BOUND" : "null (dropped by the runtime)");
            if (chk) chk->Release();
        }
        rec->Draw(4, 0);                 // TAA-shaped draw  -> match
        rec->Draw(3, 0);                 // same bindings    -> match
        rec->DrawIndexed(6, 0, 0);
        ID3D11ShaderResourceView* nul[5] = {}; rec->PSSetShaderResources(0, 5, nul);
        rec->PSSetShader(ps2, nullptr, 0);
        rec->OMSetRenderTargets(1, rtv, nullptr);
        rec->Draw(4, 0);                 // 1 RTV            -> no match
        if (rec != ctx) {
            ID3D11CommandList* cl = nullptr;
            HRESULT fh = rec->FinishCommandList(FALSE, &cl);
            if (cl) { ctx->ExecuteCommandList(cl, FALSE); cl->Release(); } else printf("FinishCommandList 0x%08lX\n", fh);
        }
        if (sc && frame == ResizeAt()) { // the game resizes its swapchain (1080p -> 4K) after the first presents
            bbRtv->Release(); bbRtv = nullptr;
            HRESULT rh = sc->ResizeBuffers(0, 3840, 2160, DXGI_FORMAT_UNKNOWN, 0);
            printf("ResizeBuffers 3840x2160 0x%08lX\n", rh);
            ID3D11Texture2D* bb = nullptr; sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb);
            dev->CreateRenderTargetView(bb, nullptr, &bbRtv); bb->Release();
        }
        if (sc) {
            const float bg[4] = { 0.15f, 0.35f, 0.55f, 1 };
            ctx->OMSetRenderTargets(1, &bbRtv, nullptr); ctx->ClearRenderTargetView(bbRtv, bg);
            sc->Present(PresentSync(), 0);
            if (g_layerSc) g_layerSc->Present(0, 0);
            MSG m; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
            if (frame == 60) { // menu is open (RELINK_HOOK_MENU=1): the game's key reads must come back empty
                auto realGetKeyState = (SHORT(WINAPI*)(int))GetProcAddress(GetModuleHandleA("user32.dll"), "GetKeyState");
                printf("frame 60: NumLock/CapsLock via game IAT %d/%d, direct %d/%d\n", GetKeyState(VK_NUMLOCK) & 1, GetKeyState(VK_CAPITAL) & 1,
                       realGetKeyState(VK_NUMLOCK) & 1, realGetKeyState(VK_CAPITAL) & 1);
            }
        } else ctx->Flush();             // stands in for Present's implicit flush
        if (frame < 2) PROBE("after Flush");
        if (frame < 3 || frame == kFrames - 1) printf("  frame %d device removed reason: 0x%08lX\n", frame, dev->GetDeviceRemovedReason());
        Sleep(10);
    }
    if (layer) printf("layer: %d calls, %d forwarded to a hook noted on the swapchain\n", g_layerCalls, g_layerChained);
    if (def) {
        bindPipeline(def, ps2);
        def->OMSetRenderTargets(1, rtv, nullptr);
        def->Draw(4, 0);
        ID3D11CommandList* cl = nullptr; def->FinishCommandList(FALSE, &cl);
        if (cl) { ctx->ExecuteCommandList(cl, FALSE); cl->Release(); }
        def->Release();
    }
    printf("issued: Draw %d (+1 deferred), DrawIndexed %d, expected TAA matches %d\n", kFrames * 3, kFrames, kFrames * 2);
    printf("draws issued; waiting for status line\n");
    Sleep(5600);
    return 0;
}
