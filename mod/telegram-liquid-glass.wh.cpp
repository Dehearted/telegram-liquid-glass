// ==WindhawkMod==
// @id              telegram-liquid-glass
// @name            Telegram Liquid Glass
// @description     Makes Telegram Desktop see-through frosted glass (needs the Liquid Glass theme and ANGLE = Direct3D 11)
// @version         1.0.0
// @author          Dehearted
// @github          https://github.com/Dehearted
// @homepage        https://github.com/Dehearted/telegram-liquid-glass
// @include         Telegram.exe
// @architecture    x86-64
// @compilerOptions -luser32 -lgdi32 -ldwmapi -ld3d11 -ldxgi -ldcomp
// @license         GPL-3.0
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Telegram Liquid Glass

Turns Telegram Desktop into real, GPU-rendered frosted glass: your wallpaper and
windows show through the chat list, the chat background, the message bubbles and
the dialogs, while photos, stickers, avatars and text stay fully solid.

**Setup (all three are required):**
1. Install and enable this mod.
2. In Telegram: *Settings > Advanced > ANGLE graphics backend* = **Direct3D 11**
   (Telegram restarts).
3. Apply the **Liquid Glass** Telegram theme from the project page, then restart
   Telegram once more.

Windows *Settings > Personalization > Colors > Transparency effects* must be on.

Full guide, theme file and troubleshooting:
https://github.com/Dehearted/telegram-liquid-glass

After enabling, disabling or changing the mod, restart Telegram.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- backdrop: acrylic
  $name: Background blur
  $options:
  - acrylic: Acrylic (strong, smooth blur)
  - blur: Light blur
  - clear: No blur (fully clear glass)
- transparency: 100
  $name: Transparency (%)
  $description: 100 = default. Higher = more see-through (up to 200), lower = more solid (0 = no transparency).
*/
// ==/WindhawkModSettings==

// How it works
// ------------
// The Liquid Glass theme paints every glass surface (chat list, chat background,
// bubbles, dialogs, ...) in a unique "key" colour. Telegram renders through ANGLE
// (Direct3D 11) into a swap chain for its window; DWM always shows such swap
// chains as opaque. So:
//   1. When Telegram creates the swap chain for its main window we hand it an
//      off-screen composition swap chain instead. The window itself then has no
//      opaque surface.
//   2. On every Present we copy the frame, run a small pixel shader that turns
//      the key colours into premultiplied glass colours with alpha, and present
//      the result through our own DirectComposition swap chain on the window.
//   3. DWM blurs whatever is behind the window (accent blur) and composites our
//      frame on top of it.
// Everything runs on the GPU; the cost is one full-window copy and draw per frame.
// The key table below must match the theme (see theme-src/make-theme.js).

#include <windows.h>
#include <dwmapi.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <d3dcompiler.h>
#include <atomic>
#include <mutex>
#include <vector>
#include <string.h>

// ---------------------------------------------------------------- key colours
struct GlassKey { uint8_t kr, kg, kb; uint8_t r, g, b; float alpha; };
static const GlassKey kKeys[] = {
    // key colour (theme)   glass colour      alpha
    {0x0d, 0x11, 0x17,      14,  17,  24,     0.42f},   // panels: chat list, header, compose area, menu
    {0x0b, 0x0e, 0x13,       8,  10,  14,     0.12f},   // chat background
    {0x09, 0x0c, 0x11,       6,   8,  12,     0.48f},   // folders side bar
    {0x1a, 0x21, 0x2c,      48,  54,  66,     0.58f},   // hover
    {0x1f, 0x4a, 0x7b,      38, 102, 200,     0.66f},   // selected chat, menu cover
    {0x15, 0x1c, 0x26,      46,  52,  64,     0.40f},   // incoming bubble
    {0x23, 0x4c, 0x7d,      42, 108, 214,     0.62f},   // outgoing bubble
    {0x14, 0x1a, 0x23,      30,  35,  46,     0.46f},   // input fields
    {0x0f, 0x14, 0x1c,      16,  20,  28,     0.46f},   // boxes / dialogs, emoji panel
    {0x12, 0x19, 0x24,      24,  28,  38,     0.48f},   // date / service pills
};
constexpr int kKeyCount = sizeof(kKeys) / sizeof(kKeys[0]);

struct GpuConsts { uint32_t key[16][4]; float tgt[16][4]; uint32_t cnt[4]; };

enum Backdrop { kAcrylic, kBlur, kClear };
static struct { Backdrop backdrop; int transparency; } g_set;
static std::atomic<int> g_constsVersion{1};
static std::atomic<bool> g_unloading{false};

static void LoadSettings() {
    PCWSTR b = Wh_GetStringSetting(L"backdrop");
    g_set.backdrop = !wcscmp(b, L"blur") ? kBlur : !wcscmp(b, L"clear") ? kClear : kAcrylic;
    Wh_FreeStringSetting(b);
    int t = Wh_GetIntSetting(L"transparency");
    g_set.transparency = t < 0 ? 0 : t > 200 ? 200 : t;
    g_constsVersion++;
}

static void FillConsts(GpuConsts& c) {
    memset(&c, 0, sizeof c);
    float k = g_set.transparency / 100.0f;
    for (int i = 0; i < kKeyCount; i++) {
        const GlassKey& s = kKeys[i];
        float a = 1.0f - (1.0f - s.alpha) * k;
        a = a < 0.02f ? 0.02f : a > 1.0f ? 1.0f : a;
        c.key[i][0] = s.kr; c.key[i][1] = s.kg; c.key[i][2] = s.kb;
        c.tgt[i][0] = s.r / 255.0f * a; c.tgt[i][1] = s.g / 255.0f * a; c.tgt[i][2] = s.b / 255.0f * a; c.tgt[i][3] = a;
    }
    c.cnt[0] = kKeyCount;
}

// ---------------------------------------------------------------- shader
static const char kShader[] = R"(
cbuffer K : register(b0) { uint4 key[16]; float4 tgt[16]; uint4 cnt; };
Texture2D<float4> src : register(t0);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
int findKey(float3 c) {
    uint3 ci = (uint3)(c * 255.0 + 0.5);
    [loop] for (uint i = 0; i < cnt.x; i++) if (all(ci == key[i].rgb)) return (int)i;
    return -1;
}
float4 ps(float4 pos : SV_Position) : SV_Target {
    int2 p = int2(pos.xy);
    float3 c = src.Load(int3(p, 0)).rgb;
    int k = findKey(c);
    if (k >= 0) return tgt[k];
    // Not a glass pixel. If glass is nearby, this is an antialiased edge (text,
    // icons, rounded corners): find up to two different neighbouring keys.
    int nk = -1, nk2 = -1;
    [loop] for (int dy = -2; dy <= 2; dy++) {
        [loop] for (int dx = -2; dx <= 2; dx++) {
            if (dx == 0 && dy == 0) continue;
            int q = findKey(src.Load(int3(p + int2(dx, dy), 0)).rgb);
            if (q < 0) continue;
            if (nk < 0) nk = q; else if (q != nk && nk2 < 0) nk2 = q;
        }
    }
    if (nk < 0) return float4(c, 1);                       // solid content
    if (nk2 >= 0) {                                        // edge between two glass surfaces
        float3 a3 = key[nk].rgb / 255.0, b3 = key[nk2].rgb / 255.0, d = b3 - a3;
        float tt = saturate(dot(c - a3, d) / max(dot(d, d), 1e-6));
        if (length(c - (a3 + d * tt)) * 255.0 < 4.0) return lerp(tgt[nk], tgt[nk2], tt);
    }
    // colour-to-alpha against the neighbouring key, composited over its glass
    float3 kc = key[nk].rgb / 255.0;
    float3 up = saturate((c - kc) / max(1.0 - kc, 1e-4));
    float3 dn = saturate((kc - c) / max(kc, 1e-4));
    float3 v = c > kc ? up : dn;
    float al = max(v.r, max(v.g, v.b));
    float ia = 1 - al;
    float4 t = tgt[nk];
    float a = al + ia * t.a;
    float3 rgb = saturate(c - ia * kc + ia * t.rgb);
    return float4(min(rgb, a), a);
}
)";
static ID3DBlob* g_vsBlob;
static ID3DBlob* g_psBlob;

static bool CompileShaders() {
    using D3DCompile_t = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
    D3DCompile_t compile = m ? (D3DCompile_t)GetProcAddress(m, "D3DCompile") : nullptr;
    if (!compile) { Wh_Log(L"d3dcompiler_47.dll not available"); return false; }
    ID3DBlob* err = nullptr;
    if (FAILED(compile(kShader, sizeof kShader - 1, "glass", nullptr, nullptr, "vs", "vs_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &g_vsBlob, &err)) ||
        FAILED(compile(kShader, sizeof kShader - 1, "glass", nullptr, nullptr, "ps", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &g_psBlob, &err))) {
        Wh_Log(L"shader compile failed: %S", err ? (const char*)err->GetBufferPointer() : "?");
        if (err) err->Release();
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- windows
static std::mutex g_wndMx;
static std::vector<HWND> g_glassWnds, g_otherWnds;

static bool IsMainWindow(HWND h) {
    if (!h || GetAncestor(h, GA_ROOT) != h) return false;
    DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId()) return false;
    LONG st = GetWindowLongW(h, GWL_STYLE), ex = GetWindowLongW(h, GWL_EXSTYLE);
    if (!(st & WS_CAPTION) || (st & WS_CHILD) || (ex & (WS_EX_LAYERED | WS_EX_TOOLWINDOW))) return false;
    wchar_t cls[64] = {};
    GetClassNameW(h, cls, 64);
    return wcsncmp(cls, L"Qt", 2) == 0;
}

static bool Contains(const std::vector<HWND>& v, HWND h) {
    for (HWND x : v) if (x == h) return true;
    return false;
}
static bool IsGlassWindow(HWND h) { std::lock_guard<std::mutex> l(g_wndMx); return Contains(g_glassWnds, h); }

using DwmExtend_t = decltype(&DwmExtendFrameIntoClientArea); static DwmExtend_t DwmExtend_orig;
using DwmSetAttr_t = decltype(&DwmSetWindowAttribute); static DwmSetAttr_t DwmSetAttr_orig;

struct ACCENTPOLICY { int AccentState; int AccentFlags; DWORD GradientColor; int AnimationId; };
struct WINCOMPATTRDATA { int Attribute; PVOID Data; SIZE_T SizeOfData; };
static void SetAccent(HWND h, int state) {
    using SWCA_t = BOOL(WINAPI*)(HWND, WINCOMPATTRDATA*);
    static SWCA_t swca = (SWCA_t)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute");
    if (!swca) return;
    ACCENTPOLICY ap = {state, 0, state == 4 ? 0x01000000u : 0u, 0};   // 3 = blur, 4 = acrylic
    WINCOMPATTRDATA d = {19 /*WCA_ACCENT_POLICY*/, &ap, sizeof ap};
    swca(h, &d);
}

static void ApplyWindowGlass(HWND h, bool on) {
    MARGINS m = on ? MARGINS{-1, -1, -1, -1} : MARGINS{0, 0, 0, 0};
    DwmExtend_orig(h, &m);
    if (on) {
        BOOL dark = TRUE;
        DwmSetAttr_orig(h, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof dark);
        int none = 1;   // DWMSBT_NONE: the accent blur below does the work
        DwmSetAttr_orig(h, 38 /*DWMWA_SYSTEMBACKDROP_TYPE*/, &none, sizeof none);
    }
    SetAccent(h, !on ? 0 : g_set.backdrop == kAcrylic ? 4 : g_set.backdrop == kBlur ? 3 : 0);
    // Per-pixel alpha for the window: blur-behind with an empty region.
    DWM_BLURBEHIND bb = {};
    bb.dwFlags = DWM_BB_ENABLE | DWM_BB_BLURREGION;
    bb.fEnable = on;
    HRGN rgn = CreateRectRgn(0, 0, -1, -1);
    bb.hRgnBlur = rgn;
    DwmEnableBlurBehindWindow(h, &bb);
    DeleteObject(rgn);
}

static bool EnsureGlass(HWND h) {
    {
        std::lock_guard<std::mutex> l(g_wndMx);
        if (Contains(g_glassWnds, h)) return true;
        if (Contains(g_otherWnds, h)) return false;
    }
    bool ok = IsMainWindow(h);
    {
        std::lock_guard<std::mutex> l(g_wndMx);
        (ok ? g_glassWnds : g_otherWnds).push_back(h);
    }
    if (ok) { ApplyWindowGlass(h, true); Wh_Log(L"glass window %p", h); }
    return ok;
}

HRESULT WINAPI DwmExtend_hook(HWND h, const MARGINS* m) {
    if (!g_unloading && IsGlassWindow(h)) { MARGINS g = {-1, -1, -1, -1}; return DwmExtend_orig(h, &g); }
    return DwmExtend_orig(h, m);
}
HRESULT WINAPI DwmSetAttr_hook(HWND h, DWORD attr, LPCVOID v, DWORD cb) {
    if (attr == 38 && !g_unloading && IsGlassWindow(h)) return S_OK;   // keep our backdrop
    return DwmSetAttr_orig(h, attr, v, cb);
}

// ---------------------------------------------------------------- GPU state
struct GpuState {
    IDXGISwapChain* angle = nullptr;      // Telegram's (off-screen) swap chain
    HWND hwnd = nullptr;
    bool glass = false;                   // false: pass-through (Telegram shown as normal)
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext1* ctx = nullptr;
    ID3DDeviceContextState* state = nullptr;
    IDXGISwapChain1* comp = nullptr;      // our premultiplied output
    IDCompositionDevice* dcomp = nullptr;
    IDCompositionTarget* target = nullptr;
    IDCompositionVisual* visual = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11Buffer* cb = nullptr;
    ID3D11Texture2D* copy = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    UINT w = 0, h = 0;
    int constsVersion = 0;
    UINT frames = 0;
    RECT lastClient = {};
};
static std::mutex g_gpuMx;
static std::vector<GpuState*> g_gpu;
static thread_local bool t_inOurPresent;

template <class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

static GpuState* FindState(IDXGISwapChain* sc) {
    for (GpuState* s : g_gpu) if (s->angle == sc) return s;
    return nullptr;
}

// DirectComposition target showing `content` on the window.
static bool SetupComposition(GpuState* s, IUnknown* content) {
    IDXGIDevice* xd = nullptr;
    HRESULT hr = s->dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&xd);
    if (SUCCEEDED(hr)) hr = DCompositionCreateDevice(xd, __uuidof(IDCompositionDevice), (void**)&s->dcomp);
    SafeRelease(xd);
    if (SUCCEEDED(hr)) hr = s->dcomp->CreateTargetForHwnd(s->hwnd, TRUE, &s->target);
    if (SUCCEEDED(hr)) hr = s->dcomp->CreateVisual(&s->visual);
    if (SUCCEEDED(hr)) hr = s->visual->SetContent(content);
    if (SUCCEEDED(hr)) hr = s->target->SetRoot(s->visual);
    if (SUCCEEDED(hr)) hr = s->dcomp->Commit();
    if (FAILED(hr)) Wh_Log(L"composition setup failed %lx", hr);
    return SUCCEEDED(hr);
}

static bool SetupGlass(GpuState* s) {
    ID3D11DeviceContext* c0 = nullptr;
    s->dev->GetImmediateContext(&c0);
    HRESULT hr = c0->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&s->ctx);
    SafeRelease(c0);
    if (FAILED(hr)) return false;
    ID3D11Device1* dev1 = nullptr;
    if (FAILED(s->dev->QueryInterface(__uuidof(ID3D11Device1), (void**)&dev1))) return false;
    D3D_FEATURE_LEVEL fl = s->dev->GetFeatureLevel(), got;
    hr = dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), &got, &s->state);
    SafeRelease(dev1);
    if (FAILED(hr)) return false;
    if (FAILED(s->dev->CreateVertexShader(g_vsBlob->GetBufferPointer(), g_vsBlob->GetBufferSize(), nullptr, &s->vs)) ||
        FAILED(s->dev->CreatePixelShader(g_psBlob->GetBufferPointer(), g_psBlob->GetBufferSize(), nullptr, &s->ps)))
        return false;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = (sizeof(GpuConsts) + 15) & ~15u; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(s->dev->CreateBuffer(&bd, nullptr, &s->cb))) return false;

    DXGI_SWAP_CHAIN_DESC od;
    if (FAILED(s->angle->GetDesc(&od))) return false;
    s->w = od.BufferDesc.Width; s->h = od.BufferDesc.Height;
    IDXGIDevice* xd = nullptr; IDXGIAdapter* ad = nullptr; IDXGIFactory2* fac = nullptr;
    s->dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&xd);
    if (xd) xd->GetAdapter(&ad);
    if (ad) ad->GetParent(__uuidof(IDXGIFactory2), (void**)&fac);
    DXGI_SWAP_CHAIN_DESC1 d = {};
    d.Width = s->w; d.Height = s->h; d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 2; d.Scaling = DXGI_SCALING_STRETCH;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL; d.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    hr = fac ? fac->CreateSwapChainForComposition(s->dev, &d, nullptr, &s->comp) : E_FAIL;
    SafeRelease(fac); SafeRelease(ad); SafeRelease(xd);
    if (FAILED(hr)) { Wh_Log(L"output swap chain failed %lx", hr); return false; }
    return SetupComposition(s, s->comp);
}

static void ReleaseGlassObjects(GpuState* s) {
    SafeRelease(s->srv); SafeRelease(s->copy); SafeRelease(s->cb); SafeRelease(s->ps); SafeRelease(s->vs);
    SafeRelease(s->state); SafeRelease(s->ctx);
}

// Creates the state for one of our off-screen swap chains. If glass can't be set
// up, Telegram's own swap chain is shown through DirectComposition instead, so
// the window never ends up blank.
static GpuState* CreateState(IDXGISwapChain* sc, HWND hwnd) {
    GpuState* s = new GpuState();
    s->angle = sc; s->hwnd = hwnd;
    ID3D11Texture2D* bb = nullptr;
    if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb))) { bb->GetDevice(&s->dev); bb->Release(); }
    if (s->dev && g_vsBlob && SetupGlass(s)) {
        s->glass = true;
        Wh_Log(L"glass ready for %p (%ux%u)", hwnd, s->w, s->h);
    } else {
        Wh_Log(L"glass unavailable for %p, showing Telegram normally", hwnd);
        ReleaseGlassObjects(s);
        SafeRelease(s->comp);
        if (s->visual) { s->visual->SetContent(sc); s->dcomp->Commit(); }
        else if (s->dev) { SafeRelease(s->target); SafeRelease(s->dcomp); SetupComposition(s, sc); }
    }
    g_gpu.push_back(s);
    return s;
}

// Draws Telegram's frame through the glass shader and presents it. Returns false
// if the original Present should run instead.
static bool GlassPresent(GpuState* s, UINT sync, HRESULT* out) {
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(s->angle->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb))) return false;
    D3D11_TEXTURE2D_DESC td;
    bb->GetDesc(&td);
    if (td.SampleDesc.Count != 1) { bb->Release(); return false; }
    if (td.Width != s->w || td.Height != s->h) {
        s->w = td.Width; s->h = td.Height;
        s->comp->ResizeBuffers(2, s->w, s->h, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
    }
    if (s->copy) {
        D3D11_TEXTURE2D_DESC cd;
        s->copy->GetDesc(&cd);
        if (cd.Width != td.Width || cd.Height != td.Height || cd.Format != td.Format) { SafeRelease(s->srv); SafeRelease(s->copy); }
    }
    if (!s->copy) {
        D3D11_TEXTURE2D_DESC cd = td;
        cd.BindFlags = D3D11_BIND_SHADER_RESOURCE; cd.MiscFlags = 0; cd.CPUAccessFlags = 0;
        cd.Usage = D3D11_USAGE_DEFAULT; cd.MipLevels = 1; cd.ArraySize = 1;
        if (FAILED(s->dev->CreateTexture2D(&cd, nullptr, &s->copy)) || FAILED(s->dev->CreateShaderResourceView(s->copy, nullptr, &s->srv))) {
            SafeRelease(s->copy); bb->Release(); return false;
        }
    }
    ID3D11Texture2D* obb = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    if (SUCCEEDED(s->comp->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&obb))) s->dev->CreateRenderTargetView(obb, nullptr, &rtv);
    if (!rtv) { SafeRelease(obb); bb->Release(); return false; }

    // Our own pipeline state, so ANGLE's cached state is untouched.
    ID3DDeviceContextState* prev = nullptr;
    s->ctx->SwapDeviceContextState(s->state, &prev);
    s->ctx->CopyResource(s->copy, bb);
    int ver = g_constsVersion;
    if (s->constsVersion != ver) {
        GpuConsts c;
        FillConsts(c);
        s->ctx->UpdateSubresource(s->cb, 0, nullptr, &c, 0, 0);
        s->constsVersion = ver;
    }
    D3D11_VIEWPORT vp = {0, 0, (float)s->w, (float)s->h, 0, 1};
    s->ctx->OMSetRenderTargets(1, &rtv, nullptr);
    s->ctx->RSSetViewports(1, &vp);
    s->ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    s->ctx->IASetInputLayout(nullptr);
    s->ctx->VSSetShader(s->vs, nullptr, 0);
    s->ctx->PSSetShader(s->ps, nullptr, 0);
    s->ctx->PSSetShaderResources(0, 1, &s->srv);
    s->ctx->PSSetConstantBuffers(0, 1, &s->cb);
    s->ctx->Draw(3, 0);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ID3D11RenderTargetView* nullRtv = nullptr;
    s->ctx->PSSetShaderResources(0, 1, &nullSrv);
    s->ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
    s->ctx->SwapDeviceContextState(prev, nullptr);
    SafeRelease(prev);
    rtv->Release(); obb->Release(); bb->Release();

    // Keep the window's own GDI surface transparent (black = alpha 0); Windows can
    // leave stale opaque pixels in it after resizes.
    RECT rc;
    GetClientRect(s->hwnd, &rc);
    if (s->frames < 60 || s->frames % 240 == 0 || !EqualRect(&rc, &s->lastClient)) {
        HDC dc = GetDC(s->hwnd);
        if (dc) { FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH)); ReleaseDC(s->hwnd, dc); }
        s->lastClient = rc;
    }
    s->frames++;

    t_inOurPresent = true;
    *out = s->comp->Present(sync ? 1 : 0, 0);
    t_inOurPresent = false;
    return true;
}

static bool HandlePresent(IDXGISwapChain* sc, UINT sync, UINT flags, HRESULT* out) {
    if (t_inOurPresent || (flags & DXGI_PRESENT_TEST) || g_unloading) return false;
    std::lock_guard<std::mutex> l(g_gpuMx);
    GpuState* s = FindState(sc);
    if (!s || !s->glass) return false;    // not ours, or pass-through: present normally
    return GlassPresent(s, sync, out);
}

// ---------------------------------------------------------------- DXGI hooks
using Present_t = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1_t = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using CreateSCHwnd_t = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
static Present_t Present_orig;
static Present1_t Present1_orig;
static CreateSCHwnd_t CreateSCHwnd_orig;

HRESULT STDMETHODCALLTYPE Present_hook(IDXGISwapChain* sc, UINT sync, UINT flags) {
    HRESULT hr;
    if (HandlePresent(sc, sync, flags, &hr)) return hr;
    return Present_orig(sc, sync, flags);
}
HRESULT STDMETHODCALLTYPE Present1_hook(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* pp) {
    HRESULT hr;
    if (HandlePresent(sc, sync, flags, &hr)) return hr;
    return Present1_orig(sc, sync, flags, pp);
}

HRESULT STDMETHODCALLTYPE CreateSCHwnd_hook(IDXGIFactory2* f, IUnknown* dev, HWND h, const DXGI_SWAP_CHAIN_DESC1* desc,
                                            const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* o, IDXGISwapChain1** out) {
    if (!g_unloading && g_vsBlob && desc && out && desc->SampleDesc.Count == 1 && EnsureGlass(h)) {
        // Off-screen swap chain for ANGLE; we show its content ourselves.
        DXGI_SWAP_CHAIN_DESC1 c = *desc;
        c.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        if (c.BufferCount < 2) c.BufferCount = 2;
        c.Scaling = DXGI_SCALING_STRETCH;
        c.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        c.Flags &= ~(UINT)(DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH | DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE);
        HRESULT hr = f->CreateSwapChainForComposition(dev, &c, nullptr, out);
        if (SUCCEEDED(hr)) {
            std::lock_guard<std::mutex> l(g_gpuMx);
            CreateState(*out, h);
            return hr;
        }
        Wh_Log(L"off-screen swap chain failed %lx, using the normal one", hr);
    }
    return CreateSCHwnd_orig(f, dev, h, desc, fs, o, out);
}

// Finds the DXGI vtable entries with a throwaway device and swap chain.
static bool HookDxgi() {
    HWND w = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPED, 0, 0, 16, 16, nullptr, nullptr, nullptr, nullptr);
    if (!w) return false;
    DXGI_SWAP_CHAIN_DESC d = {};
    d.BufferCount = 2; d.BufferDesc.Width = 16; d.BufferDesc.Height = 16; d.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.OutputWindow = w; d.SampleDesc.Count = 1; d.Windowed = TRUE;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain* sc = nullptr; ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d, &sc, &dev, nullptr, &ctx);
    if (FAILED(hr))
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d, &sc, &dev, nullptr, &ctx);
    bool ok = false;
    if (SUCCEEDED(hr)) {
        IDXGISwapChain1* sc1 = nullptr;
        IDXGIFactory2* f = nullptr;
        if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1), (void**)&sc1)) &&
            SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory2), (void**)&f))) {
            void** vsc = *(void***)sc;
            void** vsc1 = *(void***)sc1;
            void** vf = *(void***)f;
            ok = Wh_SetFunctionHook(vsc[8], (void*)Present_hook, (void**)&Present_orig) &&       // IDXGISwapChain::Present
                 Wh_SetFunctionHook(vsc1[22], (void*)Present1_hook, (void**)&Present1_orig) &&   // IDXGISwapChain1::Present1
                 Wh_SetFunctionHook(vf[15], (void*)CreateSCHwnd_hook, (void**)&CreateSCHwnd_orig); // IDXGIFactory2::CreateSwapChainForHwnd
        }
        SafeRelease(f); SafeRelease(sc1); SafeRelease(sc); SafeRelease(ctx); SafeRelease(dev);
    }
    DestroyWindow(w);
    if (!ok) Wh_Log(L"could not hook DXGI (%lx)", hr);
    return ok;
}

// ---------------------------------------------------------------- lifecycle
BOOL Wh_ModInit() {
    LoadSettings();
    if (!CompileShaders()) return FALSE;
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    if (!dwm) return FALSE;
    Wh_SetFunctionHook((void*)GetProcAddress(dwm, "DwmExtendFrameIntoClientArea"), (void*)DwmExtend_hook, (void**)&DwmExtend_orig);
    Wh_SetFunctionHook((void*)GetProcAddress(dwm, "DwmSetWindowAttribute"), (void*)DwmSetAttr_hook, (void**)&DwmSetAttr_orig);
    return HookDxgi() ? TRUE : FALSE;
}

void Wh_ModSettingsChanged() {
    LoadSettings();
    std::vector<HWND> ws;
    { std::lock_guard<std::mutex> l(g_wndMx); ws = g_glassWnds; }
    for (HWND h : ws) if (IsWindow(h)) { ApplyWindowGlass(h, true); InvalidateRect(h, nullptr, FALSE); }
}

void Wh_ModUninit() {
    g_unloading = true;
    {
        // Show Telegram's own frames again until it is restarted. The composition
        // objects are kept alive on purpose (they are what displays the window).
        std::lock_guard<std::mutex> l(g_gpuMx);
        for (GpuState* s : g_gpu) {
            if (s->visual && s->dcomp) { s->visual->SetContent(s->angle); s->dcomp->Commit(); }
            if (s->glass) { s->glass = false; ReleaseGlassObjects(s); }
        }
    }
    std::vector<HWND> ws;
    { std::lock_guard<std::mutex> l(g_wndMx); ws = g_glassWnds; }
    for (HWND h : ws) if (IsWindow(h)) ApplyWindowGlass(h, false);
}
