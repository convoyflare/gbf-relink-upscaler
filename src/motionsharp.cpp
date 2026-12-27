// See motionsharp.h.
#include "motionsharp.h"
#include "rcas.h"
#include "hdrmod.h"
#include "overlay.h"
#include <d3dcompiler.h>
#include <cmath>
#include <string>

namespace {
// The filter is CSRcas (rcas.h) with a per-pixel strength. Speed is measured in pixels per frame on a 1080-line screen
// so that it means the same at every resolution: up to 0.5 = still, from 6 = moving, a straight blend between. The
// largest speed of the 3x3 render pixels around the output pixel counts, so the edge of a moving thing counts as moving.
const char* const kShader = R"(
Texture2D<float2> tMotion : register(t1);
cbuffer cbMotion : register(b1) { float gStill; float gMoving; uint2 gRender; };
float MotionStrength(int2 p)
{
    int2 r = int2((float2(p) + 0.5) * float2(gRender) / float2(gSize)), hi = int2(gRender) - 1;
    float best = 0;
    [unroll] for (int y = -1; y <= 1; ++y) [unroll] for (int x = -1; x <= 1; ++x) {
        float2 v = tMotion.Load(int3(clamp(r + int2(x, y), 0, hi), 0)) * float2(gSize) * (1080.0 / float(gSize.y));
        best = max(best, dot(v, v));
    }
    return lerp(gStill, gMoving, saturate((sqrt(best) - 0.5) / 5.5));
}
)";
ID3D11Device* g_dev = nullptr;                                  // compared only
bool g_failed = false;
ID3D11ComputeShader* g_cs = nullptr;
ID3D11Buffer* g_cb[2] = {};
ID3D11Texture2D *g_src = nullptr, *g_dst = nullptr; UINT g_w = 0, g_h = 0;
ID3D11ShaderResourceView* g_srcSrv = nullptr; ID3D11UnorderedAccessView* g_dstUav = nullptr;
struct View { ID3D11Texture2D* t; ID3D11ShaderResourceView* v; } g_color{}, g_motion{}; // t is kept alive by v

template <class T> void Drop(T*& p) { if (p) { p->Release(); p = nullptr; } }

ID3D11ShaderResourceView* ViewOf(ID3D11Device* dev, View& c, ID3D11Texture2D* t)
{
    if (c.t == t && c.v) return c.v;
    Drop(c.v); c.t = t;
    if (FAILED(dev->CreateShaderResourceView(t, nullptr, &c.v))) c.t = nullptr;
    return c.v;
}

bool Fail(const char* what) { Log("sharpening while moving: %s - not available", what); g_failed = true; MotionSharp_Release(); return false; }

bool Init(ID3D11Device* dev)
{
    if (g_dev == dev) return !g_failed;
    MotionSharp_Release(); Drop(g_cs); Drop(g_cb[0]); Drop(g_cb[1]);
    g_dev = dev; g_failed = false;
    std::string src = RcasSource();                             // same filter text; only the strength line differs
    const std::string from = "* gSharp;", entry = "[numthreads(8, 8, 1)]";
    const size_t a = src.find(from), b = src.find(entry);
    if (a == std::string::npos || b == std::string::npos) return Fail("filter text changed");
    src.replace(a, from.size(), "* MotionStrength(p);");
    src.insert(b, kShader);
    ID3DBlob *code = nullptr, *err = nullptr;
    if (FAILED(D3DCompile(src.data(), src.size(), "relink_motionsharp", nullptr, nullptr, "CSRcas", "cs_5_0", 0, 0, &code, &err))) {
        Log("sharpening while moving: %s", err ? (const char*)err->GetBufferPointer() : "?"); Drop(err);
        return Fail("shader compile failed");
    }
    Drop(err);
    dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &g_cs); code->Release();
    D3D11_BUFFER_DESC bd{}; bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    dev->CreateBuffer(&bd, nullptr, &g_cb[0]); dev->CreateBuffer(&bd, nullptr, &g_cb[1]);
    return g_cs && g_cb[0] && g_cb[1] ? true : Fail("shader setup failed");
}

ID3D11Texture2D* Make(ID3D11Device* dev, UINT w, UINT h, UINT bind)
{
    D3D11_TEXTURE2D_DESC d{}; d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = HdrMod_Format();
    d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = bind;
    ID3D11Texture2D* t = nullptr; dev->CreateTexture2D(&d, nullptr, &t);
    return t;
}

float Strength(int pct) { return pct <= 0 ? 0.0f : exp2f(-(2.0f - 2.0f * (pct > 100 ? 100 : pct) / 100.0f)); } // as the Sharpening sliders
} // namespace

void MotionSharp_Release()
{
    Drop(g_srcSrv); Drop(g_dstUav); Drop(g_src); Drop(g_dst); Drop(g_color.v); Drop(g_motion.v);
    g_color.t = g_motion.t = nullptr; g_w = g_h = 0;
}

bool MotionSharp_Run(ID3D11Device* dev, ID3D11DeviceContext* imm, const MotionSharpIn& in, ID3D11Resource* output)
{
    if (!dev || !in.motion || !in.renderW || !in.renderH || !Init(dev)) return false;
    if (g_w != in.outW || g_h != in.outH) {
        MotionSharp_Release();
        g_dst = Make(dev, in.outW, in.outH, D3D11_BIND_UNORDERED_ACCESS);
        if (!g_dst || FAILED(dev->CreateUnorderedAccessView(g_dst, nullptr, &g_dstUav))) return Fail("texture could not be created");
        g_w = in.outW; g_h = in.outH;
    }
    if (!in.color && !g_src) {
        g_src = Make(dev, in.outW, in.outH, D3D11_BIND_SHADER_RESOURCE);
        if (!g_src || FAILED(dev->CreateShaderResourceView(g_src, nullptr, &g_srcSrv))) return Fail("texture could not be created");
    }
    ID3D11ShaderResourceView* srv[2] = { in.color ? ViewOf(dev, g_color, in.color) : g_srcSrv, ViewOf(dev, g_motion, in.motion) };
    if (!srv[0] || !srv[1]) return Fail("view could not be created");
    if (!in.color) imm->CopySubresourceRegion(g_src, 0, 0, 0, 0, output, 0, nullptr);

    const struct { float sharp; UINT w, h; float pad; } c0{ 0, in.outW, in.outH, 0 };
    const struct { float still, moving; UINT rw, rh; } c1{ Strength(in.stillPct), Strength(in.movingPct), in.renderW, in.renderH };
    imm->UpdateSubresource(g_cb[0], 0, nullptr, &c0, 0, 0);
    imm->UpdateSubresource(g_cb[1], 0, nullptr, &c1, 0, 0);
    ID3D11UnorderedAccessView* noUav[8] = {}; imm->CSSetUnorderedAccessViews(0, 8, noUav, nullptr); // the upscaler may leave its output bound
    imm->CSSetShader(g_cs, nullptr, 0);
    imm->CSSetConstantBuffers(0, 2, g_cb);
    imm->CSSetShaderResources(0, 2, srv);
    imm->CSSetUnorderedAccessViews(0, 1, &g_dstUav, nullptr);
    imm->Dispatch((in.outW + 7) / 8, (in.outH + 7) / 8, 1);
    ID3D11ShaderResourceView* noSrv[2] = {}; ID3D11Buffer* noCb[2] = {};
    imm->CSSetShaderResources(0, 2, noSrv); imm->CSSetUnorderedAccessViews(0, 1, noUav, nullptr);
    imm->CSSetConstantBuffers(0, 2, noCb); imm->CSSetShader(nullptr, nullptr, 0);
    imm->CopySubresourceRegion(output, 0, 0, 0, 0, g_dst, 0, nullptr);

    static int still = -1, moving = -1;
    if (still != in.stillPct || moving != in.movingPct) {
        still = in.stillPct; moving = in.movingPct;
        Log("sharpening while moving: on, %d%% still, %d%% moving (%ux%u -> %ux%u)", still, moving, in.renderW, in.renderH, in.outW, in.outH);
    }
    return true;
}
