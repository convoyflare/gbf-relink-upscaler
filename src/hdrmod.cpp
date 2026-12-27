// See hdrmod.h.
#include "hdrmod.h"
#include "overlay.h"
#include <d3d11_3.h>
#include <d3dcompiler.h>
#include <psapi.h>
#include <atomic>
#include <cmath>
#include <cstring>

namespace {
std::atomic<bool> g_on{ false };
bool g_failed = false;
ID3D11Device* g_dev = nullptr;                                  // compared only
ID3D11VertexShader* g_vs = nullptr; ID3D11PixelShader *g_fold = nullptr, *g_unfold = nullptr; ID3D11ComputeShader* g_linear = nullptr;
ID3DDeviceContextState* g_state = nullptr;
constexpr int kPeaks = 8;                                       // the brightest value of each of the last frames' input, one after the other
ID3D11Buffer* g_peak = nullptr; ID3D11UnorderedAccessView* g_peakUav[kPeaks] = {}; ID3D11ShaderResourceView* g_peakSrv = nullptr; int g_peakAt = 0;
struct Pic { ID3D11Texture2D* t = nullptr; ID3D11ShaderResourceView* srv = nullptr; ID3D11RenderTargetView* rtv = nullptr; UINT w = 0, h = 0; } g_in[2], g_out; // two inputs: automatic resolution goes back and forth between neighbouring sizes
int g_inLast = 0; ULONGLONG g_retryAt = 0;

template <class T> void Drop(T*& p) { if (p) { p->Release(); p = nullptr; } }
void Free(Pic& p) { Drop(p.srv); Drop(p.rtv); Drop(p.t); p.w = p.h = 0; }
bool Fail(const char* what) { if (!g_failed) Log("HDR mod: %s - the game's own anti-aliasing stays", what); g_failed = true; return false; }

// m = the brightest of the three channels. Up to 0.5 nothing changes; above, m becomes 1 - 0.25 / m (0.5 -> 0.5, 1 -> 0.75,
// 2 -> 0.875), smooth at the joint, and all channels are scaled alike so that the hue stays. 6 is more than 10000 nits over a
// white of 203 nits in gamma 2.2. Unfolding makes an upscaler's small overshoot (and the sharpening's) much larger: in the real
// game single dots came out three times as bright as anything in the input. So nothing gets brighter than the brightest value
// of the last eight frames' input (not only this one's: a light smaller than a pixel is not hit in every frame); Fold finds it
// (the plain read first keeps the slow "interlocked" writes rare). Below 0 there is nothing, as in the game's 8-bit pictures.
const char* const kShader = R"(
Texture2D<float4> tIn : register(t0);
RWTexture2D<float4> uOut : register(u0);
RWBuffer<uint> uPeak : register(u1);
Buffer<uint> tPeak : register(t1);
float4 VS(uint id : SV_VertexID) : SV_Position { float2 uv = float2((id << 1) & 2, id & 2); return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); }
float4 Fold(float4 p : SV_Position) : SV_Target
{
    float4 c = tIn.Load(int3(p.xy, 0));
    c.rgb = min(max(c.rgb, 0.0), 6.0);                          // "not a number" becomes 0 here
    float m = max(c.r, max(c.g, c.b));
    if (m > 1.0 && asuint(m) > uPeak[0]) InterlockedMax(uPeak[0], asuint(m));
    if (m > 0.5) c.rgb *= (1.0 - 0.25 / m) / m;
    return c;
}
float4 Unfold(float4 p : SV_Position) : SV_Target
{
    float4 c = tIn.Load(int3(p.xy, 0));
    float f = max(c.r, max(c.g, c.b));
    if (f > 0.5) {
        uint top = 0; [unroll] for (uint i = 0; i < 8; ++i) top = max(top, tPeak[i]);
        c.rgb *= 0.25 / (1.0 - min(f, 1.0 - 0.25 / clamp(asfloat(top), 1.0, 6.0))) / f;
    }
    return float4(max(c.rgb, 0.0), c.a);
}
[numthreads(8, 8, 1)] void Linear(uint3 id : SV_DispatchThreadID)
{
    float4 c = tIn.Load(int3(id.xy, 0));
    float3 v = saturate(c.rgb);
    uOut[id.xy] = float4(v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4), c.a);
}
)";

ID3DBlob* Compile(const char* entry, const char* target)
{
    ID3DBlob *b = nullptr, *e = nullptr;
    if (FAILED(D3DCompile(kShader, strlen(kShader), "relink_hdrmod", nullptr, nullptr, entry, target, 0, 0, &b, &e))) Log("HDR mod: %s", e ? (const char*)e->GetBufferPointer() : "?");
    Drop(e); return b;
}

bool Init(ID3D11DeviceContext* imm)
{
    ID3D11Device* dev = nullptr; imm->GetDevice(&dev); if (!dev) return false;
    dev->Release();                                             // the context keeps it
    if (dev == g_dev) return !g_failed;
    HdrMod_Release(); Drop(g_vs); Drop(g_fold); Drop(g_unfold); Drop(g_linear); Drop(g_state); for (auto*& u : g_peakUav) Drop(u); Drop(g_peakSrv); Drop(g_peak);
    g_dev = dev; g_failed = false; g_retryAt = 0;
    if (ID3DBlob* b = Compile("VS", "vs_5_0")) { dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_vs); b->Release(); }
    if (ID3DBlob* b = Compile("Fold", "ps_5_0")) { dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_fold); b->Release(); }
    if (ID3DBlob* b = Compile("Unfold", "ps_5_0")) { dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_unfold); b->Release(); }
    if (ID3DBlob* b = Compile("Linear", "cs_5_0")) { dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_linear); b->Release(); }
    const D3D11_BUFFER_DESC bd{ kPeaks * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, 0, 0, 0 };
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{}; ud.Format = DXGI_FORMAT_R32_UINT; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = 1;
    D3D11_SHADER_RESOURCE_VIEW_DESC vd{}; vd.Format = DXGI_FORMAT_R32_UINT; vd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; vd.Buffer.NumElements = kPeaks;
    const UINT zero[kPeaks] = {}; const D3D11_SUBRESOURCE_DATA start{ zero, 0, 0 }; bool peaks = SUCCEEDED(dev->CreateBuffer(&bd, &start, &g_peak)) && SUCCEEDED(dev->CreateShaderResourceView(g_peak, &vd, &g_peakSrv));
    for (UINT i = 0; i < kPeaks && peaks; ++i) { ud.Buffer.FirstElement = i; peaks = SUCCEEDED(dev->CreateUnorderedAccessView(g_peak, &ud, &g_peakUav[i])); }
    ID3D11Device1* d1 = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D11Device1), (void**)&d1))) {
        D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel(), got;
        d1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), &got, &g_state); d1->Release();
    }
    return g_vs && g_fold && g_unfold && g_linear && g_state && peaks ? true : Fail("setup failed");
}

bool Describe(ID3D11Resource* r, D3D11_TEXTURE2D_DESC* d)
{
    ID3D11Texture2D* t = nullptr; if (!r || FAILED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t))) return false;
    t->GetDesc(d); t->Release(); return d->SampleDesc.Count == 1;
}

// developer build, RELINK_TEST_HDRFAIL=<n>: the first <n> tries fail
bool TestNoPicture() { static int n = [] { wchar_t e[8]; return DevEnv(L"RELINK_TEST_HDRFAIL", e, 8) ? _wtoi(e) : 0; }(); return n > 0 && n-- > 0; }

bool Fit(Pic& p, UINT w, UINT h, UINT bind)
{
    if (p.t && p.w == w && p.h == h) return true;
    if (GetTickCount64() < g_retryAt) return false;
    Free(p);
    const D3D11_TEXTURE2D_DESC d{ w, h, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, { 1, 0 }, D3D11_USAGE_DEFAULT, bind | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, 0 };
    if (TestNoPicture() || FAILED(g_dev->CreateTexture2D(&d, nullptr, &p.t)) || FAILED(g_dev->CreateShaderResourceView(p.t, nullptr, &p.srv)) || FAILED(g_dev->CreateRenderTargetView(p.t, nullptr, &p.rtv))) {
        // most likely the graphics memory is full right now: not for good, unlike a failed setup
        static int logs = 0; if (logs++ < 5) Log("HDR mod: a %ux%u picture could not be created - the game's own anti-aliasing until it works (tried every second)", w, h);
        Free(p); g_retryAt = GetTickCount64() + 1000; return false;
    }
    p.w = w; p.h = h; return true;
}

DXGI_FORMAT ViewFormat(DXGI_FORMAT f) { return f == DXGI_FORMAT_R16G16B16A16_TYPELESS ? DXGI_FORMAT_R16G16B16A16_FLOAT : f == DXGI_FORMAT_R8G8B8A8_TYPELESS ? DXGI_FORMAT_R8G8B8A8_UNORM : f; }

void Draw(ID3D11DeviceContext* imm, ID3D11PixelShader* ps, ID3D11ShaderResourceView* from, ID3D11RenderTargetView* to, UINT w, UINT h, bool preserve)
{
    ID3D11DeviceContext1* c1 = nullptr; ID3DDeviceContextState* was = nullptr;
    if (preserve && SUCCEEDED(imm->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1))) c1->SwapDeviceContextState(g_state, &was);
    imm->ClearState();
    const D3D11_VIEWPORT vp{ 0, 0, (float)w, (float)h, 0, 1 };
    if (ps == g_fold) {
        g_peakAt = (g_peakAt + 1) % kPeaks;
        const UINT zero[4] = {}; imm->ClearUnorderedAccessViewUint(g_peakUav[g_peakAt], zero);
        imm->OMSetRenderTargetsAndUnorderedAccessViews(1, &to, nullptr, 1, 1, &g_peakUav[g_peakAt], nullptr);
    } else { imm->OMSetRenderTargets(1, &to, nullptr); imm->PSSetShaderResources(1, 1, &g_peakSrv); }
    imm->RSSetViewports(1, &vp);
    imm->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    imm->VSSetShader(g_vs, nullptr, 0); imm->PSSetShader(ps, nullptr, 0); imm->PSSetShaderResources(0, 1, &from);
    imm->Draw(3, 0);
    imm->ClearState();
    if (c1) { c1->SwapDeviceContextState(was, nullptr); Drop(was); c1->Release(); }
}

// ---- pictures smaller than the screen. RenoDX has seen the call already and left it alone; what the game gets back behaves
// like the texture it asked for, only that it keeps values above 1. Only what the game draws into, in the screen's shape and
// from a third of its size on: these are the frame's own pictures. A picture that comes with its content is never changed.
bool Small(const D3D11_TEXTURE2D_DESC& d)
{
    UINT ow = 0, oh = 0;
    if (d.Format != DXGI_FORMAT_R8G8B8A8_TYPELESS || !(d.BindFlags & D3D11_BIND_RENDER_TARGET) || d.MipLevels != 1 || d.ArraySize != 1 || d.SampleDesc.Count != 1
        || d.Usage != D3D11_USAGE_DEFAULT || d.CPUAccessFlags || d.MiscFlags || !Hook_OutputSize(&ow, &oh)) return false;
    if (d.Width > ow || d.Height > oh || (d.Width == ow && d.Height == oh) || d.Width * 100ull < ow * 32ull) return false;
    return fabs((double)d.Width / ow - (double)d.Height / oh) <= 2.5 / oh;
}
constexpr int kTex = 5, kTex1 = 54, kView[6] = { 7, 8, 9, 57, 58, 59 }; // ID3D11Device / ID3D11Device3: SRV, UAV, RTV
void* g_texWas[2]; void* g_viewWas[6];

template <int I, class Desc, class Tex> HRESULT STDMETHODCALLTYPE HookTexture(ID3D11Device* dev, const Desc* d, const D3D11_SUBRESOURCE_DATA* init, Tex** out)
{
    const auto was = (HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const Desc*, const D3D11_SUBRESOURCE_DATA*, Tex**))g_texWas[I];
    if (d && !init && out && Small(*(const D3D11_TEXTURE2D_DESC*)d)) { // Desc1 begins with the same members
        Desc wide = *d; wide.Format = DXGI_FORMAT_R16G16B16A16_TYPELESS;
        const HRESULT hr = was(dev, &wide, nullptr, out);
        static std::atomic<int> logs{ 0 };
        if (logs++ < 12) Log("HDR mod: the game's %ux%u picture made 16-bit (bind 0x%X)%s", d->Width, d->Height, d->BindFlags, SUCCEEDED(hr) ? "" : " - FAILED, left at 8-bit");
        if (SUCCEEDED(hr)) return hr;
    }
    return was(dev, d, init, out);
}

// An 8-bit view of a picture that is 16-bit now can only be meant for one of those above (it would be refused).
template <int I, class Desc, class View> HRESULT STDMETHODCALLTYPE HookView(ID3D11Device* dev, ID3D11Resource* r, const Desc* d, View** out)
{
    const auto was = (HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const Desc*, View**))g_viewWas[I];
    if (r && d && (d->Format == DXGI_FORMAT_R8G8B8A8_UNORM || d->Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)) {
        D3D11_TEXTURE2D_DESC t{};
        if (Describe(r, &t) && t.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS) {
            if (d->Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) { static std::atomic<int> logs{ 0 }; if (logs++ < 5) Log("HDR mod: an sRGB view of a %ux%u picture is now a plain one", t.Width, t.Height); }
            Desc wide = *d; wide.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            return was(dev, r, &wide, out);
        }
    }
    return was(dev, r, d, out);
}
} // namespace

void HdrMod_Release() { for (Pic& p : g_in) Free(p); Free(g_out); }

bool HdrMod_On() { return g_on.load(std::memory_order_relaxed); }

void HdrMod_HookDevice(ID3D11Device* dev, bool (*patch)(void**, int, void*))
{
    if (!g_on) {
        HMODULE mods[1024]; DWORD need = 0; wchar_t name[MAX_PATH] = L"";
        if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &need)) return;
        for (DWORD i = 0; i < need / sizeof(HMODULE) && i < 1024 && !g_on; ++i)
            if (K32GetModuleBaseNameW(GetCurrentProcess(), mods[i], name, MAX_PATH) && !_wcsnicmp(name, L"renodx-", 7)) g_on = true;
        if (!g_on) return;
        Log("HDR mod found (%ls): the upscalers work with its 16-bit pictures", name);
    }
    static void** done = nullptr; void** vt = *(void***)dev;    // once: rtkeep.cpp puts its own hook on top of ours, a second round would tie the two into a circle
    if (done) { if (done != vt) Log("HDR mod: another kind of device, not hooked"); return; }
    done = vt;
    void* const tex[2] = { (void*)&HookTexture<0, D3D11_TEXTURE2D_DESC, ID3D11Texture2D>, (void*)&HookTexture<1, D3D11_TEXTURE2D_DESC1, ID3D11Texture2D1> };
    void* const view[6] = { (void*)&HookView<0, D3D11_SHADER_RESOURCE_VIEW_DESC, ID3D11ShaderResourceView>, (void*)&HookView<1, D3D11_UNORDERED_ACCESS_VIEW_DESC, ID3D11UnorderedAccessView>,
                            (void*)&HookView<2, D3D11_RENDER_TARGET_VIEW_DESC, ID3D11RenderTargetView>, (void*)&HookView<3, D3D11_SHADER_RESOURCE_VIEW_DESC1, ID3D11ShaderResourceView1>,
                            (void*)&HookView<4, D3D11_UNORDERED_ACCESS_VIEW_DESC1, ID3D11UnorderedAccessView1>, (void*)&HookView<5, D3D11_RENDER_TARGET_VIEW_DESC1, ID3D11RenderTargetView1> };
    ID3D11Device3* d3 = nullptr; const bool has3 = SUCCEEDED(dev->QueryInterface(__uuidof(ID3D11Device3), (void**)&d3)); if (d3) d3->Release();
    bool ok = true;
    auto put = [&](int slot, void*& was, void* fn) { was = vt[slot]; ok &= patch(vt, slot, fn); };
    for (int i = 0; i < (has3 ? 6 : 3); ++i) put(kView[i], g_viewWas[i], view[i]); // the views first: a wide texture never meets an unhooked view call
    if (ok) for (int i = 0; i < (has3 ? 2 : 1); ++i) put(i ? kTex1 : kTex, g_texWas[i], tex[i]);
    if (!ok) Log("HDR mod: the device could not be hooked, pictures smaller than the screen stay 8-bit");
}

ID3D11Resource* HdrMod_Fold(ID3D11DeviceContext* imm, ID3D11Resource* color, bool preserve)
{
    D3D11_TEXTURE2D_DESC d{};
    if (!Init(imm) || !Describe(color, &d)) return nullptr;
    if (g_in[g_inLast].w != d.Width || g_in[g_inLast].h != d.Height) g_inLast ^= 1; // the other one has this size or gives way
    Pic& in = g_in[g_inLast]; if (!Fit(in, d.Width, d.Height, 0)) return nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{}; sd.Format = ViewFormat(d.Format); sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1;
    ID3D11ShaderResourceView* v = nullptr; if (FAILED(g_dev->CreateShaderResourceView(color, &sd, &v))) return nullptr;
    static DXGI_FORMAT last = DXGI_FORMAT_UNKNOWN;
    if (last != d.Format) { last = d.Format; Log("HDR mod: upscaler input %ux%u is %s", d.Width, d.Height, HdrMod_Is16(d.Format) ? "16-bit" : "8-bit, nothing brighter than white is left in it"); }
    Draw(imm, g_fold, v, in.rtv, d.Width, d.Height, preserve);
    v->Release();
    return in.t;
}

ID3D11Resource* HdrMod_Target(ID3D11DeviceContext* imm, ID3D11Resource* output)
{
    D3D11_TEXTURE2D_DESC d{};
    if (!Init(imm) || !Describe(output, &d) || !(d.BindFlags & D3D11_BIND_RENDER_TARGET) || !Fit(g_out, d.Width, d.Height, 0)) return nullptr;
    return g_out.t;
}

bool HdrMod_Unfold(ID3D11DeviceContext* imm, ID3D11Resource* output, bool preserve)
{
    D3D11_TEXTURE2D_DESC d{}; if (!g_out.t || !Describe(output, &d) || d.Width != g_out.w || d.Height != g_out.h) return false;
    D3D11_RENDER_TARGET_VIEW_DESC rd{}; rd.Format = ViewFormat(d.Format); rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    ID3D11RenderTargetView* v = nullptr; if (FAILED(g_dev->CreateRenderTargetView(output, &rd, &v))) return false;
    Draw(imm, g_unfold, g_out.srv, v, d.Width, d.Height, preserve);
    v->Release();
    return true;
}

bool HdrMod_ToLinear(ID3D11DeviceContext* imm, ID3D11ShaderResourceView* from, ID3D11UnorderedAccessView* to, UINT w, UINT h)
{
    if (!from || !to || !Init(imm)) return false;
    imm->CSSetShader(g_linear, nullptr, 0); imm->CSSetShaderResources(0, 1, &from); imm->CSSetUnorderedAccessViews(0, 1, &to, nullptr);
    imm->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    ID3D11ShaderResourceView* ns = nullptr; ID3D11UnorderedAccessView* nu = nullptr;
    imm->CSSetShaderResources(0, 1, &ns); imm->CSSetUnorderedAccessViews(0, 1, &nu, nullptr); imm->CSSetShader(nullptr, nullptr, 0);
    return true;
}
