// ==WindhawkMod==
// @id              telegram-liquid-glass
// @name            Telegram Liquid Glass
// @description     Makes Telegram Desktop see-through frosted glass (needs the Liquid Glass theme and ANGLE = Direct3D 11)
// @version         1.1.1
// @author          Dehearted
// @github          https://github.com/Dehearted
// @homepage        https://github.com/Dehearted/telegram-liquid-glass
// @include         Telegram.exe
// @architecture    x86-64
// @compilerOptions -luser32 -lgdi32 -ldwmapi -ld3d11 -ldxgi -ldcomp -lcomctl32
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
// bubbles, dialogs, ...) in a unique "key" colour. Telegram renders with
// Direct3D 11 and shows its frames in one of two ways:
//   A. Telegram 7.5.1 and older (and ANGLE): a swap chain for the window itself.
//      DWM always shows those as opaque, so we hand Telegram an off-screen swap
//      chain instead and show the result through our own DirectComposition swap
//      chain on the window.
//   B. Telegram 7.5.2 and newer: a DirectComposition swap chain with an alpha
//      channel, which can be see-through as it is. We only change its frames.
// Either way:
//   1. On every Present we copy the frame and run a small pixel shader that turns
//      the key colours into premultiplied glass colours with alpha.
//   2. DWM blurs whatever is behind the window (accent blur) and composites the
//      frame on top of it.
// Everything runs on the GPU; the cost is one full-window copy and draw per frame.
// The key table below must match the theme (see theme-src/make-theme.js).

#include <windows.h>
#include <dwmapi.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <commctrl.h>
#include <d3dcompiler.h>
#include <atomic>
#include <mutex>
#include <vector>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <climits>
#include <algorithm>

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
    {0x18, 0x1f, 0x2a,      22,  26,  36,     0.60f},   // pop-up menus, attach menu, tooltips
};
constexpr int kKeyCount = sizeof(kKeys) / sizeof(kKeys[0]);

struct GpuConsts { uint32_t key[16][4]; float tgt[16][4]; uint32_t cnt[4]; float klo[4]; float khi[4]; };

enum Backdrop { kAcrylic, kBlur, kClear };
static struct { Backdrop backdrop; int transparency; int debug; } g_set;
static std::atomic<int> g_constsVersion{1};
static std::atomic<bool> g_unloading{false};

static void LoadSettings() {
    PCWSTR b = Wh_GetStringSetting(L"backdrop");
    g_set.backdrop = !wcscmp(b, L"blur") ? kBlur : !wcscmp(b, L"clear") ? kClear : kAcrylic;
    Wh_FreeStringSetting(b);
    int t = Wh_GetIntSetting(L"transparency");
    g_set.transparency = t < 0 ? 0 : t > 200 ? 200 : t;
    g_set.debug = Wh_GetIntSetting(L"debug");   // hidden troubleshooting view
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
    for (int j = 0; j < 3; j++) { c.klo[j] = 1.0f; c.khi[j] = 0.0f; }
    for (int i = 0; i < kKeyCount; i++) {
        const uint8_t kc[3] = {kKeys[i].kr, kKeys[i].kg, kKeys[i].kb};
        for (int j = 0; j < 3; j++) {
            float lo = (kc[j] - 2) / 255.0f, hi = (kc[j] + 2) / 255.0f;
            if (lo < c.klo[j]) c.klo[j] = lo;
            if (hi > c.khi[j]) c.khi[j] = hi;
        }
    }
}

// ---------------------------------------------------------------- shader
static const char kShader[] = R"(
// cnt.x = number of keys, cnt.z = 1 for the debug view
// klo/khi: the range every glass colour (and every mix of two) lies in
cbuffer K : register(b0) { uint4 key[16]; float4 tgt[16]; uint4 cnt; float4 klo; float4 khi; };
Texture2D<float4> src : register(t0);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
// +-1 tolerance: Telegram's gradients and fades leave glass colours off by one
// (all keys are at least 2 apart, so this stays unambiguous).
int findKey(float3 c) {
    int3 ci = (int3)(c * 255.0 + 0.5);
    [loop] for (uint i = 0; i < cnt.x; i++) if (all(abs(ci - (int3)key[i].rgb) <= 1)) return (int)i;
    return -1;
}
float3 kcol(int i) { return key[i].rgb / 255.0; }

// Pass 1: the glass map. A pixel is glass only when it is part of a glass area
// (at least 8 of the 24 pixels around it have a glass colour, any of them, so
// thin slivers between two glass surfaces count) or a gap in text on glass.
// Photos, stickers and avatars can contain single pixels that happen to have a
// glass colour; those must stay solid.
Texture2D<float> kmap : register(t3);
Texture2D<float> kraw : register(t4);       // pass 0: findKey per pixel (index + 1)
float pskraw(float4 pos : SV_Position) : SV_Target {
    return (findKey(src.Load(int3(int2(pos.xy), 0)).rgb) + 1) / 255.0;
}
// Gaps in text and icons (inside an "e", between two letters) are too small to be
// an area, but the same glass goes on at both sides: above and below, or left and
// right. Five pixels in a row there tell a surface from single pixels.
bool isGap(int2 p, float k) {
    [loop] for (int d = 0; d < 2; d++) {
        int2 along = d ? int2(1, 0) : int2(0, 1), across = d ? int2(0, 1) : int2(1, 0);
        int sides = 0;
        [loop] for (int side = -1; side <= 1; side += 2) {
            [loop] for (int s = 2; s <= 24; s++) {
                int2 q = p + along * side * s;
                bool row = true;
                [unroll] for (int t = -2; t <= 2; t++) if (kraw.Load(int3(q + across * t, 0)) != k) row = false;
                if (row) { sides++; break; }
            }
        }
        if (sides == 2) return true;
    }
    return false;
}
float pskey(float4 pos : SV_Position) : SV_Target {
    int2 p = int2(pos.xy);
    float k = kraw.Load(int3(p, 0));
    if (k == 0) return 0;
    int n = 0;
    [unroll] for (int dy = -2; dy <= 2; dy++)
        [unroll] for (int dx = -2; dx <= 2; dx++)
            if ((dx != 0 || dy != 0) && kraw.Load(int3(p + int2(dx, dy), 0)) > 0) n++;
    [branch] if (n >= 8) return k;        // "||" would run isGap for every pixel
    return isGap(p, k) ? k : 0;
}
int keyAt(int2 q) { return (int)(kmap.Load(int3(q, 0)) * 255.0 + 0.5) - 1; }

// A flat area whose colour is a mix of two glass colours (one glass surface
// fading over another, e.g. a dialog fading in over the chat).
bool twoKeyMix(float3 c, out float4 r) {
    float best = 1.2 / 255.0;
    r = 0;
    bool found = false;
    [loop] for (uint i = 0; i < cnt.x; i++) {
        [loop] for (uint j = i + 1; j < cnt.x; j++) {
            float3 a3 = kcol(i), d = kcol(j) - a3;
            float dd = dot(d, d);
            if (dd < (8.0 / 255.0) * (8.0 / 255.0)) continue;   // near-identical glass colours: nothing to tell apart
            float t = dot(c - a3, d) / dd;
            if (t <= 0.04 || t >= 0.96) continue;
            float e = length(c - (a3 + d * t));
            if (e < best) { best = e; r = lerp(tgt[i], tgt[j], t); found = true; }
        }
    }
    return found;
}

// Colour-to-alpha of c against background colour kc (text or icon edge drawn
// on that background), composited over the background's glass colour t.
float4 overGlass(float3 c, float3 kc, float4 t) {
    float3 up = saturate((c - kc) / max(1.0 - kc, 1e-4));
    float3 dn = saturate((kc - c) / max(kc, 1e-4));
    float3 v = c > kc ? up : dn;
    float al = max(v.r, max(v.g, v.b));
    float ia = 1 - al;
    float a = al + ia * t.a;
    float3 rgb = saturate(c - ia * kc + ia * t.rgb);
    return float4(min(rgb, a), a);
}

// twoKeyMix for a pixel in a flat area (all 24 pixels around the same colour). The
// colour range check first keeps this cheap for photos (most of their pixels
// are far from every glass colour).
bool mixFlat(int2 q, float3 cq, out float4 r) {
    r = 0;
    if (any(cq < klo.rgb) || any(cq > khi.rgb)) return false;
    [loop] for (int dy = -2; dy <= 2; dy++)
        [loop] for (int dx = -2; dx <= 2; dx++) {
            float3 m = abs(src.Load(int3(q + int2(dx, dy), 0)).rgb - cq);
            if (max(m.r, max(m.g, m.b)) > 1.5 / 255.0) return false;
        }
    return twoKeyMix(cq, r);
}

// Soft shadows around panels come from Telegram's shadow images (not the theme):
// a glass colour darkened towards black, getting lighter towards the panel.
// Recognised when the nearest glass pixel in some direction (up to 15 px away)
// has that colour and the pixel halfway there is a lighter shade of it too;
// drawn as the glass with a translucent dark shadow on top.
float shadeOf(float3 c, float3 K) {
    float f = dot(c, K) / dot(K, K);
    return length(c - f * K) < 1.2 / 255.0 ? f : -1.0;
}
bool shadowGlass(int2 p, float3 c, out float4 r) {
    r = 0;
    if (any(c > khi.rgb)) return false;
    int2 dirs[4] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1)};
    [loop] for (int d = 0; d < 4; d++) {
        [loop] for (int s = 2; s <= 15; s++) {
            int k = keyAt(p + dirs[d] * s);
            if (k < 0) continue;
            float3 K = kcol(k);
            float f = shadeOf(c, K);
            if (f > 0.3 && f < 0.97) {
                int h = s / 2;
                float fm = h == 0 ? 1.0 : shadeOf(src.Load(int3(p + dirs[d] * h, 0)).rgb, K);
                if (fm >= f - 0.02) { r = overGlass(c, K, tgt[k]); return true; }
            }
            break;
        }
    }
    return false;
}

static int g_path;   // debug view: which rule produced the pixel

float4 glassPx(int2 p) {
    float3 c = src.Load(int3(p, 0)).rgb;
    int k = keyAt(p);
    if (k >= 0) { g_path = 1; return tgt[k]; }
    // Not a glass pixel. If glass is nearby, this is an antialiased edge (text,
    // icons, rounded corners): find up to two different neighbouring keys.
    // Nearest first (distance 1, then 2), so nk is the closest glass colour.
    int nk = -1, nk2 = -1;
    [loop] for (int rad = 1; rad <= 2; rad++) {
        [loop] for (int dy = -rad; dy <= rad; dy++) {
            [loop] for (int dx = -rad; dx <= rad; dx++) {
                if (max(abs(dx), abs(dy)) != rad) continue;
                int q = keyAt(p + int2(dx, dy));
                if (q < 0) continue;
                if (nk < 0) nk = q; else if (q != nk && nk2 < 0) nk2 = q;
            }
        }
    }
    if (nk < 0) {
        // No glass nearby: solid content, unless this is a flat area in the
        // middle of a fade (two glass colours mixed), text or an icon on such an
        // area, or a panel shadow.
        float4 r;
        if (mixFlat(p, c, r)) { g_path = 4; return r; }
        [loop] for (int ry = -2; ry <= 2; ry += 2) {
            [loop] for (int rx = -2; rx <= 2; rx += 2) {
                if (rx == 0 && ry == 0) continue;
                int2 q = p + int2(rx, ry);
                float3 cq = src.Load(int3(q, 0)).rgb;
                if (mixFlat(q, cq, r)) { g_path = 5; return overGlass(c, cq, r); }
            }
        }
        if (shadowGlass(p, c, r)) { g_path = 6; return r; }
        return float4(c, 1);
    }
    if (nk2 >= 0) {                                        // edge between two glass surfaces
        float3 a3 = key[nk].rgb / 255.0, b3 = key[nk2].rgb / 255.0, d = b3 - a3;
        float tt = saturate(dot(c - a3, d) / max(dot(d, d), 1e-6));
        if (length(c - (a3 + d * tt)) * 255.0 < 4.0) { g_path = 3; return lerp(tgt[nk], tgt[nk2], tt); }
    }
    g_path = 2;
    return overGlass(c, kcol(nk), tgt[nk]);
}

float4 ps(float4 pos : SV_Position) : SV_Target {
    int2 p = int2(pos.xy);
    g_path = 0;
    float4 r = glassPx(p);
    if (cnt.z == 0) return r;
    // Debug view (settings.ini debug=1): green glass, yellow edge, orange edge
    // between two glass colours, blue fade mix, cyan text on a fade mix, magenta
    // shadow, red fade over content, pink held fade; solid content dimmed.
    float3 col[9] = {float3(0, 0, 0), float3(0, 0.5, 0), float3(1, 1, 0), float3(1, 0.5, 0), float3(0, 0.3, 1),
                     float3(0, 1, 1), float3(1, 0, 1), float3(1, 0, 0), float3(1, 0.6, 0.8)};
    if (g_path == 0) return float4(src.Load(int3(p, 0)).rgb * 0.6, 1);
    return float4(col[g_path], 1);
}
)";
static ID3DBlob* g_vsBlob;
static ID3DBlob* g_psBlob;
static ID3DBlob* g_pskBlob;
static ID3DBlob* g_psrBlob;

static bool CompileShaders() {
    using D3DCompile_t = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
    D3DCompile_t compile = m ? (D3DCompile_t)GetProcAddress(m, "D3DCompile") : nullptr;
    if (!compile) { Wh_Log(L"d3dcompiler_47.dll not available"); return false; }
    ID3DBlob* err = nullptr;
    if (FAILED(compile(kShader, sizeof kShader - 1, "glass", nullptr, nullptr, "vs", "vs_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &g_vsBlob, &err)) ||
        FAILED(compile(kShader, sizeof kShader - 1, "glass", nullptr, nullptr, "ps", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &g_psBlob, &err)) ||
        FAILED(compile(kShader, sizeof kShader - 1, "glass", nullptr, nullptr, "pskey", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &g_pskBlob, &err)) ||
        FAILED(compile(kShader, sizeof kShader - 1, "glass", nullptr, nullptr, "pskraw", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &g_psrBlob, &err))) {
        Wh_Log(L"shader compile failed: %S", err ? (const char*)err->GetBufferPointer() : "?");
        if (err) err->Release();
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- windows
static std::mutex g_wndMx;
static std::vector<HWND> g_glassWnds;

static bool IsMainWindow(HWND h) {
    if (!h || GetAncestor(h, GA_ROOT) != h) return false;
    DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId()) return false;
    LONG st = GetWindowLongW(h, GWL_STYLE), ex = GetWindowLongW(h, GWL_EXSTYLE);
    // WS_EX_NOREDIRECTIONBITMAP: windows Telegram itself makes translucent (photo viewer, calls).
    if (!(st & WS_CAPTION) || (st & WS_CHILD) || (ex & (WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP))) return false;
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

// The client area, seen from the window's corner.
static RECT ClientInWindow(HWND h) {
    RECT w = {}, c = {};
    POINT o = {};
    GetWindowRect(h, &w);
    GetClientRect(h, &c);
    ClientToScreen(h, &o);
    OffsetRect(&c, o.x - w.left, o.y - w.top);
    return c;
}
// True with Telegram's option "Use system window frame".
static bool HasSystemTitle(HWND h) {
    return ClientInWindow(h).top > GetSystemMetricsForDpi(SM_CYCAPTION, GetDpiForWindow(h));
}
// A title bar drawn by Windows becomes glass when the frame reaches over the whole
// window. Telegram's own title bar (the default) is part of its frames, and there
// Windows' buttons would shine through next to Telegram's. One row of pixels is
// enough then: it keeps Windows from drawing a dark line at the top edge.
static HRESULT ExtendFrame(HWND h, bool systemTitle) {
    MARGINS m = systemTitle ? MARGINS{-1, -1, -1, -1} : MARGINS{0, 0, 1, 0};
    return DwmExtend_orig(h, &m);
}

static void ApplyWindowGlass(HWND h, bool on) {
    if (!on) {
        MARGINS none = {};
        DwmExtend_orig(h, &none);
    } else {        // the frame follows with the first picture, see GlassPresent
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

// Called when Telegram creates a surface for a window: should that be glass?
static bool EnsureGlass(HWND h) {
    bool ok = IsMainWindow(h), known;
    {
        std::lock_guard<std::mutex> l(g_wndMx);
        known = Contains(g_glassWnds, h);
        // Closed windows, and handles Windows has given to another window since.
        std::erase_if(g_glassWnds, [&](HWND x) { return !IsWindow(x) || (x == h && !ok); });
        if (ok && !known) g_glassWnds.push_back(h);
    }
    if (ok && !known) { ApplyWindowGlass(h, true); Wh_Log(L"glass window %p", h); }
    return ok;
}

HRESULT WINAPI DwmExtend_hook(HWND h, const MARGINS* m) {
    if (!g_unloading && IsGlassWindow(h)) return IsIconic(h) ? S_OK : ExtendFrame(h, HasSystemTitle(h));
    return DwmExtend_orig(h, m);
}
HRESULT WINAPI DwmSetAttr_hook(HWND h, DWORD attr, LPCVOID v, DWORD cb) {
    if (attr == 38 && !g_unloading && IsGlassWindow(h)) return S_OK;   // keep our backdrop
    return DwmSetAttr_orig(h, attr, v, cb);
}

// ---------------------------------------------------------------- GPU state
struct GpuState {
    IDXGISwapChain* angle = nullptr;      // Telegram's swap chain (way A: off-screen)
    HWND hwnd = nullptr;
    bool inPlace = false;                 // way B: the glass is drawn into Telegram's own frames
    bool glass = false;                   // false: pass-through (Telegram shown as normal)
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext1* ctx = nullptr;
    ID3DDeviceContextState* state = nullptr;
    IDXGISwapChain1* comp = nullptr;      // our premultiplied output (way A only, like the next three)
    IDCompositionDevice* dcomp = nullptr;
    IDCompositionTarget* target = nullptr;
    IDCompositionVisual* visual = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11Buffer* cb = nullptr;
    ID3D11PixelShader* psk = nullptr;     // glass map pass
    ID3D11PixelShader* psr = nullptr;     // per-pixel key pass
    ID3D11Texture2D* kr = nullptr;        // per-pixel key (R8: index + 1)
    ID3D11ShaderResourceView* krSrv = nullptr;
    ID3D11RenderTargetView* krRtv = nullptr;
    ID3D11Texture2D* raw = nullptr;       // copy of Telegram's frame
    ID3D11ShaderResourceView* rawSrv = nullptr;
    ID3D11Texture2D* km = nullptr;        // glass map (R8: key index + 1)
    ID3D11ShaderResourceView* kmSrv = nullptr;
    ID3D11RenderTargetView* kmRtv = nullptr;
    ID3D11Texture2D* out = nullptr;       // our output, copied to the swap chain that is shown
    ID3D11RenderTargetView* outRtv = nullptr;
    UINT w = 0, h = 0;
    int constsVersion = 0;
    UINT frames = 0;
    RECT lastClient = {};
    int systemTitle = -1;                 // what the window frame is set up for (-1: nothing yet)
};
static std::mutex g_gpuMx;
static std::vector<GpuState*> g_gpu;
static thread_local bool t_inOurPresent;
static thread_local bool t_ourSetup;      // our own calls to the hooked creation functions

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
    t_ourSetup = true;
    if (SUCCEEDED(hr)) hr = s->dcomp->CreateTargetForHwnd(s->hwnd, TRUE, &s->target);
    t_ourSetup = false;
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
        FAILED(s->dev->CreatePixelShader(g_psBlob->GetBufferPointer(), g_psBlob->GetBufferSize(), nullptr, &s->ps)) ||
        FAILED(s->dev->CreatePixelShader(g_pskBlob->GetBufferPointer(), g_pskBlob->GetBufferSize(), nullptr, &s->psk)) ||
        FAILED(s->dev->CreatePixelShader(g_psrBlob->GetBufferPointer(), g_psrBlob->GetBufferSize(), nullptr, &s->psr)))
        return false;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = (sizeof(GpuConsts) + 15) & ~15u; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(s->dev->CreateBuffer(&bd, nullptr, &s->cb))) return false;

    DXGI_SWAP_CHAIN_DESC od;
    if (FAILED(s->angle->GetDesc(&od))) return false;
    s->w = od.BufferDesc.Width; s->h = od.BufferDesc.Height;
    if (s->inPlace) return true;          // Telegram's own swap chain is shown

    IDXGIDevice* xd = nullptr; IDXGIAdapter* ad = nullptr; IDXGIFactory2* fac = nullptr;
    s->dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&xd);
    if (xd) xd->GetAdapter(&ad);
    if (ad) ad->GetParent(__uuidof(IDXGIFactory2), (void**)&fac);
    DXGI_SWAP_CHAIN_DESC1 d = {};
    d.Width = s->w; d.Height = s->h; d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 2; d.Scaling = DXGI_SCALING_STRETCH;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL; d.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    t_ourSetup = true;
    hr = fac ? fac->CreateSwapChainForComposition(s->dev, &d, nullptr, &s->comp) : E_FAIL;
    t_ourSetup = false;
    SafeRelease(fac); SafeRelease(ad); SafeRelease(xd);
    if (FAILED(hr)) { Wh_Log(L"output swap chain failed %lx", hr); return false; }
    return SetupComposition(s, s->comp);
}

static void ReleaseTargets(GpuState* s) {
    SafeRelease(s->rawSrv); SafeRelease(s->raw);
    SafeRelease(s->kmRtv); SafeRelease(s->kmSrv); SafeRelease(s->km);
    SafeRelease(s->krRtv); SafeRelease(s->krSrv); SafeRelease(s->kr);
    SafeRelease(s->outRtv); SafeRelease(s->out);
}

static bool CreateTargets(GpuState* s, const D3D11_TEXTURE2D_DESC& td) {
    D3D11_TEXTURE2D_DESC cd = td;
    cd.BindFlags = D3D11_BIND_SHADER_RESOURCE; cd.MiscFlags = 0; cd.CPUAccessFlags = 0;
    cd.Usage = D3D11_USAGE_DEFAULT; cd.MipLevels = 1; cd.ArraySize = 1;
    D3D11_TEXTURE2D_DESC kd = cd;
    kd.Format = DXGI_FORMAT_R8_UNORM;
    kd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    D3D11_TEXTURE2D_DESC od = kd;
    od.Format = s->inPlace ? td.Format : DXGI_FORMAT_B8G8R8A8_UNORM;   // same as the buffer it is copied to
    od.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(s->dev->CreateTexture2D(&cd, nullptr, &s->raw)) ||
        FAILED(s->dev->CreateShaderResourceView(s->raw, nullptr, &s->rawSrv)) ||
        FAILED(s->dev->CreateTexture2D(&kd, nullptr, &s->km)) ||
        FAILED(s->dev->CreateShaderResourceView(s->km, nullptr, &s->kmSrv)) ||
        FAILED(s->dev->CreateRenderTargetView(s->km, nullptr, &s->kmRtv)) ||
        FAILED(s->dev->CreateTexture2D(&kd, nullptr, &s->kr)) ||
        FAILED(s->dev->CreateShaderResourceView(s->kr, nullptr, &s->krSrv)) ||
        FAILED(s->dev->CreateRenderTargetView(s->kr, nullptr, &s->krRtv)) ||
        FAILED(s->dev->CreateTexture2D(&od, nullptr, &s->out)) ||
        FAILED(s->dev->CreateRenderTargetView(s->out, nullptr, &s->outRtv))) {
        ReleaseTargets(s);
        return false;
    }
    return true;
}

static void ReleaseGlassObjects(GpuState* s) {
    ReleaseTargets(s);
    SafeRelease(s->cb); SafeRelease(s->ps); SafeRelease(s->psk); SafeRelease(s->psr); SafeRelease(s->vs);
    SafeRelease(s->state); SafeRelease(s->ctx);
}

// Forgets what belongs to a swap chain or window that is being replaced (Telegram
// makes a new one after a graphics driver reset) and to closed windows. Swap chains
// are told apart by address, and a new one can get the address of an old one.
static void DropStates(IDXGISwapChain* sc, HWND hwnd) {
    std::erase_if(g_gpu, [&](GpuState* s) {
        if (s->angle != sc && s->hwnd != hwnd && IsWindow(s->hwnd)) return false;
        ReleaseGlassObjects(s);
        SafeRelease(s->visual); SafeRelease(s->target); SafeRelease(s->dcomp);
        SafeRelease(s->comp); SafeRelease(s->dev);
        delete s;
        return true;
    });
}

// Debug aid (standalone engine only): when "<dir>dump.req" exists, the next
// frame's input and output are written next to it as BMP files.
static wchar_t g_dumpDir[MAX_PATH];

static void WriteBmp(const wchar_t* path, const uint8_t* bits, UINT pitch, UINT w, UINT h) {
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    BITMAPFILEHEADER fh = {};
    BITMAPINFOHEADER ih = {};
    ih.biSize = sizeof ih; ih.biWidth = (LONG)w; ih.biHeight = -(LONG)h; ih.biPlanes = 1; ih.biBitCount = 32; ih.biCompression = BI_RGB;
    fh.bfType = 0x4d42; fh.bfOffBits = sizeof fh + sizeof ih; fh.bfSize = fh.bfOffBits + w * h * 4;
    DWORD n;
    WriteFile(f, &fh, sizeof fh, &n, nullptr);
    WriteFile(f, &ih, sizeof ih, &n, nullptr);
    for (UINT y = 0; y < h; y++) WriteFile(f, bits + (size_t)y * pitch, w * 4, &n, nullptr);
    CloseHandle(f);
}

static void DumpTexture(GpuState* s, ID3D11Texture2D* tex, const wchar_t* name) {
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    d.BindFlags = 0; d.MiscFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE; d.Usage = D3D11_USAGE_STAGING;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(s->dev->CreateTexture2D(&d, nullptr, &st))) return;
    s->ctx->CopyResource(st, tex);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(s->ctx->Map(st, 0, D3D11_MAP_READ_WRITE, 0, &m))) {
        wchar_t p[MAX_PATH];
        swprintf(p, MAX_PATH, L"%ls%ls", g_dumpDir, name);
        if (d.Format == DXGI_FORMAT_R8G8B8A8_UNORM)      // BMP files are BGRA
            for (UINT y = 0; y < d.Height; y++) {
                uint8_t* q = (uint8_t*)m.pData + (size_t)y * m.RowPitch;
                for (UINT x = 0; x < d.Width; x++, q += 4) std::swap(q[0], q[2]);
            }
        WriteBmp(p, (const uint8_t*)m.pData, m.RowPitch, d.Width, d.Height);
        s->ctx->Unmap(st, 0);
    }
    st->Release();
}

// Creates the state for a glass window's swap chain. If glass can't be set up, an
// off-screen one (way A) is shown through DirectComposition as it is, so the
// window never ends up blank; in way B Telegram shows it anyway.
static GpuState* CreateState(IDXGISwapChain* sc, HWND hwnd, bool inPlace) {
    DropStates(sc, hwnd);
    GpuState* s = new GpuState();
    s->angle = sc; s->hwnd = hwnd; s->inPlace = inPlace;
    ID3D11Texture2D* bb = nullptr;
    if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb))) { bb->GetDevice(&s->dev); bb->Release(); }
    if (s->dev && g_vsBlob && SetupGlass(s)) {
        s->glass = true;
        Wh_Log(L"glass ready for %p (%ux%u%ls)", hwnd, s->w, s->h, inPlace ? L", in place" : L"");
    } else {
        Wh_Log(L"glass unavailable for %p, showing Telegram normally", hwnd);
        ReleaseGlassObjects(s);
        SafeRelease(s->comp);
        if (!inPlace && s->visual) { s->visual->SetContent(sc); s->dcomp->Commit(); }
        else if (!inPlace && s->dev) { SafeRelease(s->target); SafeRelease(s->dcomp); SetupComposition(s, sc); }
    }
    g_gpu.push_back(s);
    return s;
}

// Draws Telegram's frame through the glass shader and presents it. Returns false
// if the original Present should run: when nothing could be drawn, and in way B,
// where Telegram's own (now glass) frame is what gets shown.
static bool GlassPresent(GpuState* s, UINT sync, HRESULT* out) {
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(s->angle->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb))) return false;
    D3D11_TEXTURE2D_DESC td;
    bb->GetDesc(&td);
    if (td.SampleDesc.Count != 1) { bb->Release(); return false; }
    if (td.Width != s->w || td.Height != s->h) {
        s->w = td.Width; s->h = td.Height;
        if (!s->inPlace) s->comp->ResizeBuffers(2, s->w, s->h, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
    }
    if (s->raw) {
        D3D11_TEXTURE2D_DESC cd;
        s->raw->GetDesc(&cd);
        if (cd.Width != td.Width || cd.Height != td.Height || cd.Format != td.Format) ReleaseTargets(s);
    }
    if (!s->raw && !CreateTargets(s, td)) { bb->Release(); return false; }
    ID3D11Texture2D* obb = bb;            // where the glass frame goes
    if (s->inPlace) bb->AddRef();
    else if (FAILED(s->comp->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&obb))) { bb->Release(); return false; }

    // Our own pipeline state, so Telegram's cached state is untouched.
    ID3DDeviceContextState* prev = nullptr;
    s->ctx->SwapDeviceContextState(s->state, &prev);
    s->ctx->CopyResource(s->raw, bb);
    int ver = g_constsVersion;
    if (s->constsVersion != ver) {
        GpuConsts c;
        FillConsts(c);
        c.cnt[2] = g_set.debug ? 1 : 0;
        s->ctx->UpdateSubresource(s->cb, 0, nullptr, &c, 0, 0);
        s->constsVersion = ver;
    }
    D3D11_VIEWPORT vp = {0, 0, (float)s->w, (float)s->h, 0, 1};
    s->ctx->RSSetViewports(1, &vp);
    s->ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    s->ctx->IASetInputLayout(nullptr);
    s->ctx->VSSetShader(s->vs, nullptr, 0);
    s->ctx->PSSetConstantBuffers(0, 1, &s->cb);
    ID3D11ShaderResourceView* nullSrv[4] = {};
    ID3D11RenderTargetView* nullRtv = nullptr;
    // pass 0: key per pixel
    s->ctx->OMSetRenderTargets(1, &s->krRtv, nullptr);
    s->ctx->PSSetShader(s->psr, nullptr, 0);
    s->ctx->PSSetShaderResources(0, 1, &s->rawSrv);
    s->ctx->Draw(3, 0);
    // pass 1: glass map
    s->ctx->OMSetRenderTargets(1, &s->kmRtv, nullptr);
    s->ctx->PSSetShader(s->psk, nullptr, 0);
    s->ctx->PSSetShaderResources(4, 1, &s->krSrv);
    s->ctx->Draw(3, 0);
    s->ctx->PSSetShaderResources(4, 1, nullSrv);
    // pass 2: glass
    s->ctx->OMSetRenderTargets(1, &s->outRtv, nullptr);
    s->ctx->PSSetShader(s->ps, nullptr, 0);
    ID3D11ShaderResourceView* srvs[4] = {s->rawSrv, nullptr, nullptr, s->kmSrv};
    s->ctx->PSSetShaderResources(0, 4, srvs);
    s->ctx->Draw(3, 0);
    s->ctx->PSSetShaderResources(0, 4, nullSrv);
    s->ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
    s->ctx->CopyResource(obb, s->out);
    if (g_dumpDir[0]) {
        wchar_t req[MAX_PATH];
        swprintf(req, MAX_PATH, L"%lsdump.req", g_dumpDir);
        if (GetFileAttributesW(req) != INVALID_FILE_ATTRIBUTES) {
            DumpTexture(s, s->raw, L"frame-raw.bmp");
            DumpTexture(s, s->out, L"frame-out.bmp");
            DeleteFileW(req);
            Wh_Log(L"frame dumped");
        }
    }
    s->ctx->SwapDeviceContextState(prev, nullptr);
    SafeRelease(prev);
    obb->Release(); bb->Release();

    // Keep the window's own GDI surface transparent (black = alpha 0); Windows can
    // leave stale opaque pixels in it after resizes and when the frame changes.
    RECT rc = ClientInWindow(s->hwnd);
    if (s->frames < 60 || s->frames % 240 == 0 || !EqualRect(&rc, &s->lastClient)) {
        HDC dc = GetDC(s->hwnd);
        RECT all = {0, 0, rc.right - rc.left, rc.bottom - rc.top};
        if (dc) { FillRect(dc, &all, (HBRUSH)GetStockObject(BLACK_BRUSH)); ReleaseDC(s->hwnd, dc); }
        s->lastClient = rc;
        int title = HasSystemTitle(s->hwnd);        // can be switched any time
        if (title != s->systemTitle && !IsIconic(s->hwnd)) { ExtendFrame(s->hwnd, title); s->systemTitle = title; }
    }
    s->frames++;
    if (g_dumpDir[0] && g_set.debug) {     // standalone debug mode: frame rate in the log
        static ULONGLONG t0 = GetTickCount64();
        static UINT f0 = 0;
        ULONGLONG now = GetTickCount64();
        if (now - t0 >= 10000) { Wh_Log(L"%.1f frames/s", (s->frames - f0) * 1000.0 / (now - t0)); t0 = now; f0 = s->frames; }
    }

    if (s->inPlace) return false;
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
using CreateSCComp_t = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1**);
using CreateTarget_t = HRESULT(STDMETHODCALLTYPE*)(IDCompositionDevice*, HWND, BOOL, IDCompositionTarget**);
static Present_t Present_orig;
static Present1_t Present1_orig;
static CreateSCHwnd_t CreateSCHwnd_orig;
static CreateSCComp_t CreateSCComp_orig;
static CreateTarget_t CreateTarget_orig;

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

// Way A: Telegram asks for a swap chain for its window.
HRESULT STDMETHODCALLTYPE CreateSCHwnd_hook(IDXGIFactory2* f, IUnknown* dev, HWND h, const DXGI_SWAP_CHAIN_DESC1* desc,
                                            const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* o, IDXGISwapChain1** out) {
    if (!g_unloading && g_vsBlob && desc && out && desc->SampleDesc.Count == 1 && EnsureGlass(h)) {
        // Off-screen swap chain for Telegram; we show its content ourselves.
        DXGI_SWAP_CHAIN_DESC1 c = *desc;
        c.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        if (c.BufferCount < 2) c.BufferCount = 2;
        c.Scaling = DXGI_SCALING_STRETCH;
        c.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        c.Flags &= ~(UINT)(DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH | DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE);
        t_ourSetup = true;
        HRESULT hr = f->CreateSwapChainForComposition(dev, &c, nullptr, out);
        t_ourSetup = false;
        if (SUCCEEDED(hr)) {
            std::lock_guard<std::mutex> l(g_gpuMx);
            CreateState(*out, h, false);
            return hr;
        }
        Wh_Log(L"off-screen swap chain failed %lx, using the normal one", hr);
    }
    HRESULT hr = CreateSCHwnd_orig(f, dev, h, desc, fs, o, out);
    if (SUCCEEDED(hr) && out && *out) { std::lock_guard<std::mutex> l(g_gpuMx); DropStates(*out, h); }
    return hr;
}

// Way B: Telegram connects DirectComposition to its window and right after that
// creates the swap chain to show there. The swap chain call doesn't say which
// window it is for, so the first call notes it.
static thread_local HWND t_targetWnd;
HRESULT STDMETHODCALLTYPE CreateTarget_hook(IDCompositionDevice* d, HWND h, BOOL topmost, IDCompositionTarget** out) {
    HRESULT hr = CreateTarget_orig(d, h, topmost, out);
    if (!t_ourSetup && SUCCEEDED(hr)) t_targetWnd = !g_unloading && g_vsBlob && EnsureGlass(h) ? h : nullptr;
    return hr;
}
HRESULT STDMETHODCALLTYPE CreateSCComp_hook(IDXGIFactory2* f, IUnknown* dev, const DXGI_SWAP_CHAIN_DESC1* desc, IDXGIOutput* o, IDXGISwapChain1** out) {
    HRESULT hr = CreateSCComp_orig(f, dev, desc, o, out);
    if (t_ourSetup || FAILED(hr) || !out || !*out) return hr;
    HWND h = t_targetWnd;
    t_targetWnd = nullptr;
    if (h && desc->AlphaMode != DXGI_ALPHA_MODE_PREMULTIPLIED) {     // its frames can't be see-through
        Wh_Log(L"no glass for %p: its surface has no alpha channel (%d)", h, (int)desc->AlphaMode);
        h = nullptr;
    }
    std::lock_guard<std::mutex> l(g_gpuMx);
    if (h) CreateState(*out, h, true); else DropStates(*out, nullptr);
    return hr;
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
                 Wh_SetFunctionHook(vf[15], (void*)CreateSCHwnd_hook, (void**)&CreateSCHwnd_orig) && // IDXGIFactory2::CreateSwapChainForHwnd
                 Wh_SetFunctionHook(vf[24], (void*)CreateSCComp_hook, (void**)&CreateSCComp_orig);   // IDXGIFactory2::CreateSwapChainForComposition
        }
        SafeRelease(f); SafeRelease(sc1); SafeRelease(sc); SafeRelease(ctx); SafeRelease(dev);
    }
    DestroyWindow(w);
    if (!ok) { Wh_Log(L"could not hook DXGI (%lx)", hr); return false; }

    IDCompositionDevice* dc = nullptr;
    hr = DCompositionCreateDevice(nullptr, __uuidof(IDCompositionDevice), (void**)&dc);
    ok = SUCCEEDED(hr) && Wh_SetFunctionHook((*(void***)dc)[6], (void*)CreateTarget_hook, (void**)&CreateTarget_orig);   // CreateTargetForHwnd
    SafeRelease(dc);
    if (!ok) Wh_Log(L"could not hook DirectComposition (%lx)", hr);
    return ok;
}

// ---------------------------------------------------------------- popup menus
// Menus and tooltips are separate layered windows that Qt draws on the CPU and
// shows with UpdateLayeredWindowIndirect. We run the same key-colour transform
// on their bitmap. DWM can't blur only part of a layered window (it blurs the
// whole rectangle, ignoring window regions), so each opaque part of the popup
// gets its own small "backdrop" window with the blur, placed directly below the
// popup and rounded by DWM.
struct PopupGlass {
    HWND hwnd = nullptr;
    std::vector<HWND> backdrops;
    HDC dc = nullptr;
    HBITMAP bmp = nullptr, oldBmp = nullptr;
    uint32_t* bits = nullptr;
    int w = 0, h = 0;
    int accentVersion = 0;
    std::vector<int8_t> keys;
    std::vector<RECT> parts;
};
static std::recursive_mutex g_popupMx;
static std::vector<PopupGlass*> g_popups;
static thread_local bool t_inUlw;
static float g_ptgt[16][4];          // premultiplied glass colours, 0..255
static int g_ptgtVersion;
static const UINT_PTR kSubclassId = 0x544c47;   // 'TLG'

static void FreePopup(PopupGlass* p) {
    for (HWND b : p->backdrops) DestroyWindow(b);
    if (p->dc) { SelectObject(p->dc, p->oldBmp); DeleteDC(p->dc); }
    if (p->bmp) DeleteObject(p->bmp);
    delete p;
}

static LRESULT CALLBACK BackdropProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        FillRect(dc, &ps.rcPaint, (HBRUSH)GetStockObject(BLACK_BRUSH));   // black = clear with the extended frame
        EndPaint(h, &ps);
        return 0;
    }
    case WM_NCHITTEST: return HTTRANSPARENT;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    }
    return DefWindowProcW(h, m, w, l);
}

static HWND CreateBackdrop() {
    static ATOM cls = 0;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    if (!cls) {
        WNDCLASSEXW wc = {sizeof wc};
        wc.lpfnWndProc = BackdropProc;
        wc.hInstance = inst;
        wc.lpszClassName = L"TelegramLiquidGlassBackdrop";
        cls = RegisterClassExW(&wc);
        if (!cls && GetLastError() == ERROR_CLASS_ALREADY_EXISTS) cls = 1;
        if (!cls) return nullptr;
    }
    HWND b = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TRANSPARENT,
                             L"TelegramLiquidGlassBackdrop", L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, inst, nullptr);
    if (!b) return nullptr;
    MARGINS m = {-1, -1, -1, -1};
    DwmExtend_orig(b, &m);
    int corner = 2;                       // DWMWCP_ROUND
    DwmSetAttr_orig(b, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &corner, sizeof corner);
    COLORREF none = 0xFFFFFFFE;           // DWMWA_COLOR_NONE
    DwmSetAttr_orig(b, 34 /*DWMWA_BORDER_COLOR*/, &none, sizeof none);
    return b;
}

// Keeps one backdrop below each part of the popup, in place and visible only
// while the popup is.
static void SyncBackdrops(PopupGlass* p) {
    bool vis = IsWindowVisible(p->hwnd);
    RECT r;
    GetWindowRect(p->hwnd, &r);
    int ver = g_constsVersion;
    bool reAccent = p->accentVersion != ver;
    p->accentVersion = ver;
    for (size_t i = 0; i < p->parts.size() || i < p->backdrops.size(); i++) {
        if (i >= p->parts.size() || !vis) { ShowWindow(p->backdrops[i], SW_HIDE); continue; }
        if (i >= p->backdrops.size()) {
            HWND b = CreateBackdrop();
            if (!b) break;
            p->backdrops.push_back(b);
            reAccent = true;
        }
        HWND b = p->backdrops[i];
        if (reAccent) SetAccent(b, g_set.backdrop == kAcrylic ? 4 : g_set.backdrop == kBlur ? 3 : 0);
        const RECT& q = p->parts[i];
        SetWindowPos(b, p->hwnd, r.left + q.left, r.top + q.top, q.right - q.left, q.bottom - q.top,
                     SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
    }
}

static void ForgetPopup(HWND h);
static UINT g_unsubMsg = RegisterWindowMessageW(L"TelegramLiquidGlassUnsubclass");
static LRESULT CALLBACK PopupSubclass(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    if (m == g_unsubMsg && g_unsubMsg) {      // unloading: detach on the popup's own thread
        RemoveWindowSubclass(h, PopupSubclass, kSubclassId);
        ForgetPopup(h);
        return 0;
    }
    LRESULT r = DefSubclassProc(h, m, w, l);
    if (m == WM_WINDOWPOSCHANGED || m == WM_SHOWWINDOW) {
        std::lock_guard<std::recursive_mutex> lk(g_popupMx);
        for (PopupGlass* p : g_popups) if (p->hwnd == h) { SyncBackdrops(p); break; }
    } else if (m == WM_NCDESTROY) {
        RemoveWindowSubclass(h, PopupSubclass, kSubclassId);
        ForgetPopup(h);
    }
    return r;
}

static void ForgetPopup(HWND h) {
    std::lock_guard<std::recursive_mutex> lk(g_popupMx);
    for (size_t i = 0; i < g_popups.size(); i++)
        if (g_popups[i]->hwnd == h) { FreePopup(g_popups[i]); g_popups.erase(g_popups.begin() + i); return; }
}

static PopupGlass* GetPopup(HWND h) {
    for (PopupGlass* p : g_popups) if (p->hwnd == h) return p;
    for (size_t i = 0; i < g_popups.size();)       // forget destroyed popups
        if (!IsWindow(g_popups[i]->hwnd)) { FreePopup(g_popups[i]); g_popups.erase(g_popups.begin() + i); } else i++;
    PopupGlass* p = new PopupGlass();
    p->hwnd = h;
    SetWindowSubclass(h, PopupSubclass, kSubclassId, 0);
    g_popups.push_back(p);
    return p;
}

static bool IsGlassPopup(HWND h) {
    DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId()) return false;
    wchar_t cls[96] = {};
    GetClassNameW(h, cls, 96);
    return wcsncmp(cls, L"Qt", 2) == 0 && (wcsstr(cls, L"Popup") || wcsstr(cls, L"ToolTip"));
}

static inline int MatchKey(uint32_t px) {
    int a = px >> 24;
    if (a < 128) return -1;
    int r = (px >> 16) & 255, g = (px >> 8) & 255, b = px & 255, tol = 1;   // see findKey in the shader
    if (a < 255) { r = (r * 255 + a / 2) / a; g = (g * 255 + a / 2) / a; b = (b * 255 + a / 2) / a; }
    for (int i = 0; i < kKeyCount; i++) {
        const GlassKey& k = kKeys[i];
        if (abs(r - k.kr) <= tol && abs(g - k.kg) <= tol && abs(b - k.kb) <= tol) return i;
    }
    return -1;
}

static inline uint32_t PackPremul(float r, float g, float b, float a, float scale) {
    auto c = [&](float v) { int x = (int)(v * scale + 0.5f); return (uint32_t)(x < 0 ? 0 : x > 255 ? 255 : x); };
    return (c(a) << 24) | (c(r) << 16) | (c(g) << 8) | c(b);
}

// In-place: premultiplied BGRA pixels -> glass pixels (CPU twin of the shader).
static void TransformPopup(PopupGlass* p) {
    int ver = g_constsVersion;
    if (g_ptgtVersion != ver) {
        GpuConsts c; FillConsts(c);
        for (int i = 0; i < 16; i++) for (int j = 0; j < 4; j++) g_ptgt[i][j] = c.tgt[i][j] * 255.0f;
        g_ptgtVersion = ver;
    }
    const int w = p->w, h = p->h, n = w * h;
    uint32_t* px = p->bits;
    p->keys.resize(n);
    int8_t* km = p->keys.data();
    for (int i = 0; i < n; i++) km[i] = (int8_t)MatchKey(px[i]);
    // Same rules as the GPU glass map: glass only in glass areas (8 of 24 around)
    // and in gaps in text (see isGap in the shader).
    std::vector<int8_t> raw(km, km + n);
    auto isGap = [&](int x, int y, int k) {
        auto row = [&](int qx, int qy, bool across) {
            for (int t = -2; t <= 2; t++) {
                int xx = across ? qx + t : qx, yy = across ? qy : qy + t;
                if (xx < 0 || yy < 0 || xx >= w || yy >= h || raw[yy * w + xx] != k) return false;
            }
            return true;
        };
        for (int d = 0; d < 2; d++) {
            int sides = 0;
            for (int side = -1; side <= 1; side += 2)
                for (int s = 2; s <= 24; s++)
                    if (row(d ? x + side * s : x, d ? y : y + side * s, d == 0)) { sides++; break; }
            if (sides == 2) return true;
        }
        return false;
    };
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int k = raw[y * w + x];
            if (k < 0) continue;
            int same = 0;
            for (int dy = -2; dy <= 2; dy++)
                for (int dx = -2; dx <= 2; dx++) {
                    int xx = x + dx, yy = y + dy;
                    if ((dx || dy) && xx >= 0 && yy >= 0 && xx < w && yy < h && raw[yy * w + xx] >= 0) same++;
                }
            if (same < 8 && !isGap(x, y, k)) km[y * w + x] = -1;
        }
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int i = y * w + x;
            uint32_t v = px[i];
            int a = v >> 24;
            if (!a) continue;
            float sa = a / 255.0f;
            if (km[i] >= 0) { const float* t = g_ptgt[km[i]]; px[i] = PackPremul(t[0], t[1], t[2], t[3], sa); continue; }
            if (a < 128) continue;
            int nk = -1, nk2 = -1;
            for (int dy = -2; dy <= 2; dy++) {
                int yy = y + dy; if (yy < 0 || yy >= h) continue;
                for (int dx = -2; dx <= 2; dx++) {
                    int xx = x + dx; if (xx < 0 || xx >= w || (!dx && !dy)) continue;
                    int q = km[yy * w + xx];
                    if (q < 0) continue;
                    if (nk < 0) nk = q; else if (q != nk && nk2 < 0) nk2 = q;
                }
            }
            if (nk < 0) continue;                               // solid content
            float c[3] = {((v >> 16) & 255) / (float)a, ((v >> 8) & 255) / (float)a, (v & 255) / (float)a};
            const GlassKey& K = kKeys[nk];
            float kc[3] = {K.kr / 255.0f, K.kg / 255.0f, K.kb / 255.0f};
            if (nk2 >= 0) {                                     // edge between two glass surfaces
                const GlassKey& K2 = kKeys[nk2];
                float d[3] = {K2.kr / 255.0f - kc[0], K2.kg / 255.0f - kc[1], K2.kb / 255.0f - kc[2]};
                float dd = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
                float tt = ((c[0] - kc[0]) * d[0] + (c[1] - kc[1]) * d[1] + (c[2] - kc[2]) * d[2]) / (dd > 1e-6f ? dd : 1e-6f);
                tt = tt < 0 ? 0 : tt > 1 ? 1 : tt;
                float e0 = c[0] - (kc[0] + d[0] * tt), e1 = c[1] - (kc[1] + d[1] * tt), e2 = c[2] - (kc[2] + d[2] * tt);
                if (sqrtf(e0 * e0 + e1 * e1 + e2 * e2) * 255.0f < 4.0f) {
                    const float *t1 = g_ptgt[nk], *t2 = g_ptgt[nk2];
                    px[i] = PackPremul(t1[0] + (t2[0] - t1[0]) * tt, t1[1] + (t2[1] - t1[1]) * tt,
                                       t1[2] + (t2[2] - t1[2]) * tt, t1[3] + (t2[3] - t1[3]) * tt, sa);
                    continue;
                }
            }
            // colour-to-alpha against the neighbouring key, composited over its glass
            float al = 0;
            for (int j = 0; j < 3; j++) {
                float u = c[j] > kc[j] ? (c[j] - kc[j]) / (1.0f - kc[j] > 1e-4f ? 1.0f - kc[j] : 1e-4f)
                                       : (kc[j] - c[j]) / (kc[j] > 1e-4f ? kc[j] : 1e-4f);
                u = u < 0 ? 0 : u > 1 ? 1 : u;
                if (u > al) al = u;
            }
            float ia = 1 - al;
            const float* t = g_ptgt[nk];
            float oa = al + ia * t[3] / 255.0f;
            float rgb[3];
            for (int j = 0; j < 3; j++) {
                float r = c[j] - ia * kc[j] + ia * t[j] / 255.0f;
                r = r < 0 ? 0 : r > 1 ? 1 : r;
                rgb[j] = r < oa ? r : oa;
            }
            px[i] = PackPremul(rgb[0], rgb[1], rgb[2], oa, 255.0f * sa);
        }
    }
}

// The opaque parts of the popup (menu body, reaction strip, ...): bounding boxes
// of the connected areas that are at least half as opaque as the most opaque
// pixel in Telegram's own image (before the glass transform). Tiny parts (the
// little "thought bubble" dots) are skipped. Each part gets a blur backdrop,
// inset a little so the blur never shows past Telegram's rounded corners.
static void ComputePopupParts(PopupGlass* p) {
    const int w = p->w, h = p->h, n = w * h;
    const uint32_t* px = p->bits;
    int maxA = 0;
    for (int i = 0; i < n; i++) { int a = px[i] >> 24; if (a > maxA) maxA = a; }
    int thr = maxA / 2 > 0 ? maxA / 2 : 1;
    struct Run { int x0, x1; };
    std::vector<Run> runs;
    std::vector<int> parent;
    auto find = [&](int a) { while (parent[a] != a) a = parent[a] = parent[parent[a]]; return a; };
    std::vector<int> rowStart(h + 1);
    std::vector<int> runRow;
    for (int y = 0; y < h; y++) {
        rowStart[y] = (int)runs.size();
        const uint32_t* row = px + y * w;
        for (int x = 0; x < w;) {
            if ((int)(row[x] >> 24) < thr) { x++; continue; }
            int x0 = x;
            while (x < w && (int)(row[x] >> 24) >= thr) x++;
            int id = (int)runs.size();
            runs.push_back({x0, x});
            runRow.push_back(y);
            parent.push_back(id);
            if (y > 0)
                for (int k = rowStart[y - 1]; k < rowStart[y]; k++)
                    if (runs[k].x0 < x && x0 < runs[k].x1) { int a = find(k), b = find(id); if (a != b) parent[b] = a; }
        }
    }
    rowStart[h] = (int)runs.size();
    // Per part and row: the horizontal span. The box uses only rows at least 60%
    // as wide as the widest one, so small attachments (the "thought bubble" tail
    // under the reaction strip) don't stretch it.
    std::vector<int> roots;
    for (int i = 0; i < (int)runs.size(); i++) if (find(i) == i) roots.push_back(i);
    p->parts.clear();
    const int inset = 3;
    std::vector<int> mn(h), mx(h);
    for (int r : roots) {
        std::fill(mn.begin(), mn.end(), INT_MAX);
        std::fill(mx.begin(), mx.end(), INT_MIN);
        int maxSpan = 0;
        for (int i = 0; i < (int)runs.size(); i++) {
            if (find(i) != r) continue;
            int y = runRow[i];
            if (runs[i].x0 < mn[y]) mn[y] = runs[i].x0;
            if (runs[i].x1 > mx[y]) mx[y] = runs[i].x1;
            if (mx[y] - mn[y] > maxSpan) maxSpan = mx[y] - mn[y];
        }
        RECT b = {INT_MAX, INT_MAX, INT_MIN, INT_MIN};
        for (int y = 0; y < h; y++) {
            if (mx[y] < mn[y] || mx[y] - mn[y] < maxSpan * 6 / 10) continue;
            if (mn[y] < b.left) b.left = mn[y];
            if (mx[y] > b.right) b.right = mx[y];
            if (y < b.top) b.top = y;
            if (y + 1 > b.bottom) b.bottom = y + 1;
        }
        if (b.right - b.left < 32 || b.bottom - b.top < 32) continue;
        InflateRect(&b, -inset, -inset);
        p->parts.push_back(b);
    }
}

using ULWI_t = decltype(&UpdateLayeredWindowIndirect); static ULWI_t ULWI_orig;
using ULW_t = decltype(&UpdateLayeredWindow); static ULW_t ULW_orig;

// Returns false if the call should go through unchanged.
static bool PopupUpdate(HWND hwnd, const UPDATELAYEREDWINDOWINFO* info, BOOL* result) {
    if (g_unloading || t_inUlw || !info || !info->hdcSrc || !info->psize || !(info->dwFlags & ULW_ALPHA) || !IsGlassPopup(hwnd))
        return false;
    HBITMAP hb = (HBITMAP)GetCurrentObject(info->hdcSrc, OBJ_BITMAP);
    DIBSECTION ds;
    if (!hb || GetObjectW(hb, sizeof ds, &ds) != sizeof ds || ds.dsBm.bmBitsPixel != 32 || !ds.dsBm.bmBits) return false;
    int w = info->psize->cx, h = info->psize->cy;
    int sx = info->pptSrc ? info->pptSrc->x : 0, sy = info->pptSrc ? info->pptSrc->y : 0;
    int bw = ds.dsBm.bmWidth, bh = ds.dsBm.bmHeight;
    if (w <= 0 || h <= 0 || sx < 0 || sy < 0 || sx + w > bw || sy + h > bh || w * h > 4096 * 4096) return false;

    std::lock_guard<std::recursive_mutex> l(g_popupMx);
    PopupGlass* p = GetPopup(hwnd);
    if (p->w != w || p->h != h || !p->dc) {
        if (p->dc) { SelectObject(p->dc, p->oldBmp); DeleteDC(p->dc); p->dc = nullptr; }
        if (p->bmp) { DeleteObject(p->bmp); p->bmp = nullptr; }
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        p->bmp = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        p->dc = p->bmp ? CreateCompatibleDC(nullptr) : nullptr;
        if (!p->dc) { if (p->bmp) DeleteObject(p->bmp); p->bmp = nullptr; p->w = p->h = 0; return false; }
        p->oldBmp = (HBITMAP)SelectObject(p->dc, p->bmp);
        p->bits = (uint32_t*)bits; p->w = w; p->h = h;
    }
    GdiFlush();
    const uint8_t* base = (const uint8_t*)ds.dsBm.bmBits;
    int stride = ds.dsBm.bmWidthBytes;
    // GetObject reports a positive height even for top-down DIB sections, so the
    // orientation can't be read from it. Qt's backing store is always top-down.
    for (int y = 0; y < h; y++)
        memcpy(p->bits + y * w, base + (size_t)(sy + y) * stride + sx * 4, w * 4);
    if (g_dumpDir[0]) {
        wchar_t req[MAX_PATH];
        swprintf(req, MAX_PATH, L"%lspopup.req", g_dumpDir);
        if (GetFileAttributesW(req) != INVALID_FILE_ATTRIBUTES) {
            wchar_t out[MAX_PATH];
            swprintf(out, MAX_PATH, L"%lspopup-src.bmp", g_dumpDir);
            WriteBmp(out, (const uint8_t*)p->bits, w * 4, w, h);   // every update until popup.req is removed
        }
    }
    ComputePopupParts(p);
    TransformPopup(p);

    UPDATELAYEREDWINDOWINFO u = *info;
    POINT zero = {0, 0};
    u.hdcSrc = p->dc; u.pptSrc = &zero; u.prcDirty = nullptr;
    t_inUlw = true;
    *result = ULWI_orig(hwnd, &u);
    t_inUlw = false;
    SyncBackdrops(p);
    return true;
}

BOOL WINAPI ULWI_hook(HWND hwnd, const UPDATELAYEREDWINDOWINFO* info) {
    BOOL r;
    if (PopupUpdate(hwnd, info, &r)) return r;
    t_inUlw = true;
    r = ULWI_orig(hwnd, info);
    t_inUlw = false;
    return r;
}
BOOL WINAPI ULW_hook(HWND hwnd, HDC dst, POINT* pt, SIZE* sz, HDC src, POINT* ptSrc, COLORREF key, BLENDFUNCTION* bl, DWORD flags) {
    UPDATELAYEREDWINDOWINFO u = {sizeof u, dst, pt, sz, src, ptSrc, key, bl, flags, nullptr};
    BOOL r;
    if (PopupUpdate(hwnd, &u, &r)) return r;
    t_inUlw = true;
    r = ULW_orig(hwnd, dst, pt, sz, src, ptSrc, key, bl, flags);
    t_inUlw = false;
    return r;
}

// ---------------------------------------------------------------- lifecycle
BOOL Wh_ModInit() {
    LoadSettings();
    if (!CompileShaders()) return FALSE;
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    if (!dwm) return FALSE;
    Wh_SetFunctionHook((void*)GetProcAddress(dwm, "DwmExtendFrameIntoClientArea"), (void*)DwmExtend_hook, (void**)&DwmExtend_orig);
    Wh_SetFunctionHook((void*)GetProcAddress(dwm, "DwmSetWindowAttribute"), (void*)DwmSetAttr_hook, (void**)&DwmSetAttr_orig);
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    Wh_SetFunctionHook((void*)GetProcAddress(u32, "UpdateLayeredWindowIndirect"), (void*)ULWI_hook, (void**)&ULWI_orig);
    Wh_SetFunctionHook((void*)GetProcAddress(u32, "UpdateLayeredWindow"), (void*)ULW_hook, (void**)&ULW_orig);
    return HookDxgi() ? TRUE : FALSE;
}

void Wh_ModSettingsChanged() {
    LoadSettings();
    std::vector<HWND> ws;
    { std::lock_guard<std::mutex> l(g_wndMx); ws = g_glassWnds; }
    for (HWND h : ws) if (IsWindow(h)) { ApplyWindowGlass(h, true); InvalidateRect(h, nullptr, FALSE); }
    std::lock_guard<std::recursive_mutex> l(g_popupMx);
    for (PopupGlass* p : g_popups) p->accentVersion = 0;   // re-applied on the next update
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
    std::vector<HWND> pops;
    { std::lock_guard<std::recursive_mutex> l(g_popupMx); for (PopupGlass* p : g_popups) pops.push_back(p->hwnd); }
    for (HWND h : pops) { DWORD_PTR res; SendMessageTimeoutW(h, g_unsubMsg, 0, 0, SMTO_ABORTIFHUNG, 2000, &res); }
}
