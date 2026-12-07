// Farsight viewer: a Win32 window drawn with Direct2D into an scRGB (FP16)
// flip-model swap chain, so colours can exceed SDR white and the sRGB gamut on
// HDR displays. The window thread only handles input; a dedicated render
// thread draws every vsync, so the UI stays live during resize/move and never
// waits on a machine that is slow to answer.
#include "model.h"
#include "demo.h"

#include <windowsx.h>
#include <shellapi.h>
#include <d2d1_3.h>
#include <d2d1effects.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <dxgi1_6.h>
#include <wincred.h>
#include <wincrypt.h>
#include <wrl/client.h>

#include <cstdarg>
#include <unordered_map>

using Microsoft::WRL::ComPtr;

constexpr UINT WM_APP_REQ = WM_APP + 1;
constexpr UINT WM_APP_SHOT = WM_APP + 2;   // test runs only: save frame number wParam

// ------------------------------------------------------------- shared ------
static HWND g_hwnd;
static std::atomic<bool> g_quit{false};
static std::atomic<bool> g_checkHdr{true};
static std::atomic<uint32_t> g_pendingSize{0};
static std::atomic<int> g_selReq{-1};
static std::atomic<int> g_shotReq{0};

struct Click { float x, y; int button; };
static std::mutex g_inMu;
static struct {
    float mx = -1e5f, my = -1e5f, wheel = 0;
    std::vector<Click> clicks;
    std::vector<int> keys;
    std::wstring chars;   // typed text (WM_CHAR), plus 0x01 for Ctrl+A
} g_in;

enum ReqKind { REQ_HOST_MENU = 1, REQ_PROC_MENU, REQ_ADD, REQ_REMOVE, REQ_COPY_SSH, REQ_COPY_WINRM };
struct UiReq {
    int kind = 0, hostId = 0;
    uint32_t pid = 0;
    std::wstring name, hostName;
    bool local = false;
    Transport pref = Transport::Auto;
    std::wstring computer;
};
static void post(UiReq* r) {
    if (!PostMessageW(g_hwnd, WM_APP_REQ, 0, reinterpret_cast<LPARAM>(r))) delete r;
}

// ---------------------------------------------------------------- gfx ------
enum Font { F_SMALL, F_BODY, F_BOLD, F_TITLE, F_MED, F_BIG, F_HEAD, F_COUNT };

static struct Gfx {
    ComPtr<ID3D11Device> d3d;
    ComPtr<ID3D11DeviceContext> d3dCtx;
    ComPtr<IDXGISwapChain3> sc;
    ComPtr<ID2D1Factory1> factory;
    ComPtr<ID2D1Device> dev;
    ComPtr<ID2D1DeviceContext1> dc;
    ComPtr<ID2D1Bitmap1> target;   // swap chain back buffer
    ComPtr<ID2D1Bitmap1> scene;    // the UI, in units where 1.0 = SDR white
    ComPtr<ID2D1Bitmap1> layer;    // cached static part of the UI (see "two-layer drawing")
    ComPtr<ID2D1Effect> toDisplay; // scales the scene to the display's SDR white level
    ComPtr<IDWriteFactory> dw;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<ID2D1StrokeStyle> round;
    ComPtr<IDWriteTextFormat> fonts[F_COUNT];
    UINT pw = 0, ph = 0;
    float scale = 1;        // pixels per DIP
    float W = 0, H = 0;     // client size in DIPs
    bool hdr = false;
    float sdrNits = 80, maxNits = 80;
    uint32_t theme = 1;     // bumped when colours must be rebuilt
    uint32_t frame = 0;
} G;

static float g_sdr = 1;        // scRGB value of SDR reference white (applied when the scene is composited)
static float g_boostMax = 1;   // HDR headroom multiple available to accents
static float g_wide = 0;       // how far accents reach beyond the sRGB gamut
static int g_hdrLevel = 3;     // 0 off .. 3 max

struct R {
    float x = 0, y = 0, w = 0, h = 0;
    bool has(float px, float py) const { return px >= x && py >= y && px < x + w && py < y + h; }
    float r() const { return x + w; }
    float b() const { return y + h; }
    D2D1_RECT_F d2d() const { return D2D1::RectF(x, y, x + w, y + h); }
};

static float s2l(float c) { return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f); }

struct Lin { float r, g, b; };
static Lin lin(uint32_t hex) {
    return {s2l(((hex >> 16) & 255) / 255.f), s2l(((hex >> 8) & 255) / 255.f), s2l((hex & 255) / 255.f)};
}
// Reinterpret an sRGB triple as (partly) Rec.2020 primaries: on a wide-gamut
// HDR panel this yields colours more saturated than sRGB can express. In
// scRGB those show up as negative components, which is expected.
static Lin wideGamut(Lin c, float amt) {
    if (amt <= 0) return c;
    Lin w{1.6605f * c.r - 0.5876f * c.g - 0.0728f * c.b, -0.1246f * c.r + 1.1329f * c.g - 0.0083f * c.b,
          -0.0182f * c.r - 0.1006f * c.g + 1.1187f * c.b};
    Lin o{c.r + (w.r - c.r) * amt, c.g + (w.g - c.g) * amt, c.b + (w.b - c.b) * amt};
    // Keep the brightest channel where it was, so widening the gamut never
    // pushes a colour past the display's peak.
    float m0 = std::max({c.r, c.g, c.b}), m1 = std::max({o.r, o.g, o.b});
    if (m1 > m0 && m1 > 0) { float k = m0 / m1; o.r *= k; o.g *= k; o.b *= k; }
    return o;
}
// Neutral UI colour at SDR brightness.
static D2D1_COLOR_F col(uint32_t hex, float a = 1.f) {
    Lin c = lin(hex);
    return {c.r, c.g, c.b, a};
}
// Accent colour. boost 0 = SDR white level, 1 = full HDR headroom.
static D2D1_COLOR_F acc(uint32_t hex, float a = 1.f, float boost = 0.f) {
    Lin c = wideGamut(lin(hex), g_wide);
    float m = 1.f + (g_boostMax - 1.f) * boost;
    return {c.r * m, c.g * m, c.b * m, a};
}

namespace pal {
constexpr uint32_t bg = 0x06070A, side = 0x090B0F, panel = 0x0D1016, border = 0x1A1F2C, card = 0x0C0F15,
                   cardHover = 0x11151E, cardSel = 0x161B28, text = 0xE8ECF4, dim = 0x8C94A8, faint = 0x565E72,
                   track = 0x1A1F2B;
constexpr uint32_t cpu = 0x1FD5FF, kernel = 0x2F6BFF, mem = 0xB46CFF, gpu = 0x6DFF45, vram = 0xFFC233,
                   diskR = 0x4DFFB4, diskW = 0xFF7A45, netRx = 0xFF55C8, netTx = 0xFFD45E, ok = 0x4DFF88,
                   warn = 0xFFB020, bad = 0xFF4D5E;
}

// Colour and label for each kind of GPU work (see GpuWork in model.h).
static const struct { const wchar_t* name; uint32_t color; } kGpuWork[GW_COUNT] = {
    {L"3D", 0x6DFF45},     {L"Compute", 0xFF7A45}, {L"Decode", 0x38C6FF}, {L"Encode", 0xFF55C8},
    {L"Video", 0x9B7BFF},  {L"Copy", 0x45FFD0},    {L"Other", 0x9AA3B5},
};

static std::wstring fmt(const wchar_t* f, ...) {
    wchar_t buf[512];
    va_list ap;
    va_start(ap, f);
    _vsnwprintf_s(buf, _TRUNCATE, f, ap);
    va_end(ap);
    return buf;
}
static std::wstring bytesStr(double b) {
    const double K = 1024.0, M = K * K, Gb = M * K, T = Gb * K;
    if (b >= T) return fmt(L"%.2f TB", b / T);
    if (b >= Gb) return fmt(L"%.1f GB", b / Gb);
    if (b >= M) return fmt(L"%.0f MB", b / M);
    return fmt(L"%.0f KB", b / K);
}
static std::wstring rateStr(double bps) {
    const double K = 1024.0, M = K * K, Gb = M * K;
    if (bps >= Gb) return fmt(L"%.2f GB/s", bps / Gb);
    if (bps >= 10 * M) return fmt(L"%.0f MB/s", bps / M);
    if (bps >= M) return fmt(L"%.1f MB/s", bps / M);
    if (bps >= K) return fmt(L"%.0f KB/s", bps / K);
    return fmt(L"%.0f B/s", bps);
}
static std::wstring uptimeStr(uint64_t ms) {
    uint64_t m = ms / 60000, h = m / 60, d = h / 24;
    if (d) return fmt(L"up %llud %lluh", d, h % 24);
    if (h) return fmt(L"up %lluh %llum", h, m % 60);
    return fmt(L"up %llum", m);
}
static void strip(std::wstring& s, const wchar_t* what) {
    size_t n = wcslen(what);
    for (size_t p; (p = s.find(what)) != std::wstring::npos;) s.erase(p, n);
}
static std::wstring shortCpu(std::wstring s) {
    for (auto w : {L"(R)", L"(TM)", L" Processor", L" CPU", L"AMD ", L"Intel "}) strip(s, w);
    size_t p = s.find(L"-Core");
    if (p != std::wstring::npos) {
        size_t a = s.rfind(L' ', p);
        if (a != std::wstring::npos) s.erase(a, p + 5 - a + (s.compare(p + 5, 1, L"s") == 0 ? 1 : 0));
    }
    while (!s.empty() && s.back() == L' ') s.pop_back();
    return s;
}
static std::wstring shortGpu(std::wstring s) {
    for (auto w : {L"(R)", L"(TM)", L"NVIDIA ", L"GeForce ", L"AMD "}) strip(s, w);
    return s;
}

// ---- two-layer drawing ---------------------------------------------------------
// The UI code runs as plain immediate-mode functions, but it is executed in two
// passes. Pass 0 paints everything that only changes when data or input changes
// (panels, text, the process table) into a cached layer. Pass 1 runs every
// vsync and paints only what moves continuously (graphs, heat map, meters,
// tooltips) on top of a blit of that layer. A primitive is emitted only in the
// pass that matches the scope it was issued in, so an idle frame costs a blit
// plus a few dozen cached-geometry draws.
static int g_pass = 1;        // 0 = static layer, 1 = dynamic
static bool g_dyn = false;    // is the current scope dynamic content?
static int g_dirty = 2;       // static layer repaints remaining
struct Dyn {
    bool prev;
    Dyn() : prev(g_dyn) { g_dyn = true; }
    ~Dyn() { g_dyn = prev; }
};
static bool emit() { return g_dyn == (g_pass == 1); }

// ---- text: every string goes through a layout cache -------------------------
struct TextEntry {
    ComPtr<IDWriteTextLayout> layout;
    float w = 0, h = 0;
    uint32_t used = 0;
};
static std::unordered_map<std::wstring, TextEntry> g_text;

static TextEntry& layoutOf(int font, const std::wstring& s) {
    std::wstring key;
    key.reserve(s.size() + 1);
    key.push_back(static_cast<wchar_t>(font + 1));
    key += s;
    auto it = g_text.find(key);
    if (it == g_text.end()) {
        TextEntry e;
        if (SUCCEEDED(G.dw->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), G.fonts[font].Get(), 8192.f,
                                             256.f, &e.layout))) {
            DWRITE_TEXT_METRICS m{};
            e.layout->GetMetrics(&m);
            e.w = m.widthIncludingTrailingWhitespace;
            e.h = m.height;
        }
        it = g_text.emplace(std::move(key), std::move(e)).first;
    }
    it->second.used = G.frame;
    return it->second;
}
static float textW(int font, const std::wstring& s) { return layoutOf(font, s).w; }
// align: 0 = x is the left edge, 1 = centre, 2 = right edge. Returns the width.
static float text(float x, float y, int font, const D2D1_COLOR_F& c, const std::wstring& s, int align = 0) {
    if (s.empty()) return 0;
    TextEntry& e = layoutOf(font, s);
    if (!e.layout) return 0;
    if (!emit()) return e.w;
    if (align == 1) x -= e.w * 0.5f; else if (align == 2) x -= e.w;
    // Direct2D's glyph blending is only well-behaved for colours inside 0..1,
    // so text never uses HDR headroom or out-of-gamut components.
    G.brush->SetColor(D2D1::ColorF(std::clamp(c.r, 0.f, 1.f), std::clamp(c.g, 0.f, 1.f), std::clamp(c.b, 0.f, 1.f), c.a));
    G.dc->DrawTextLayout(D2D1::Point2F(x, y), e.layout.Get(), G.brush.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
    return e.w;
}
// Longest prefix of s (plus an ellipsis) that fits in maxW.
static const std::wstring& fit(int font, const std::wstring& s, float maxW) {
    if (textW(font, s) <= maxW) return s;
    static std::unordered_map<std::wstring, std::wstring> cache;
    if (cache.size() > 4000) cache.clear();
    std::wstring key;
    key.push_back(static_cast<wchar_t>(font + 1));
    key.push_back(static_cast<wchar_t>(std::clamp(static_cast<int>(maxW), 1, 60000)));
    key += s;
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    size_t lo = 0, hi = s.size();
    while (lo < hi) {
        size_t mid = (lo + hi + 1) / 2;
        if (textW(font, s.substr(0, mid) + L"\x2026") <= maxW) lo = mid; else hi = mid - 1;
    }
    std::wstring out = s.substr(0, lo);
    while (!out.empty() && out.back() == L' ') out.pop_back();
    return cache.emplace(std::move(key), lo ? out + L"\x2026" : std::wstring()).first->second;
}
static void fill(const R& r, const D2D1_COLOR_F& c) {
    if (!emit()) return;
    G.brush->SetColor(c);
    G.dc->FillRectangle(r.d2d(), G.brush.Get());
}
static void rfill(const R& r, float rad, const D2D1_COLOR_F& c) {
    if (!emit()) return;
    G.brush->SetColor(c);
    G.dc->FillRoundedRectangle(D2D1::RoundedRect(r.d2d(), rad, rad), G.brush.Get());
}
static void rstroke(const R& r, float rad, const D2D1_COLOR_F& c, float w = 1.f) {
    if (!emit()) return;
    G.brush->SetColor(c);
    R i{r.x + w * 0.5f, r.y + w * 0.5f, r.w - w, r.h - w};
    G.dc->DrawRoundedRectangle(D2D1::RoundedRect(i.d2d(), rad, rad), G.brush.Get(), w);
}
static void clipPush(const R& r) { G.dc->PushAxisAlignedClip(r.d2d(), D2D1_ANTIALIAS_MODE_ALIASED); }
static void clipPop() { G.dc->PopAxisAlignedClip(); }

// ---- per-frame input snapshot ------------------------------------------------
static struct {
    float mx = -1e5f, my = -1e5f, wheel = 0;
    std::vector<Click> clicks;
    std::vector<int> keys;
    std::wstring chars;
} in;
static bool g_block = false;   // an in-app dialog is open: the UI beneath it ignores the mouse
static bool hover(const R& r) { return !g_block && r.has(in.mx, in.my); }
static bool clicked(const R& r, int button = 0) {
    if (g_pass != 1 || g_block) return false;   // input is consumed once per frame, in the pass that always runs
    for (auto it = in.clicks.begin(); it != in.clicks.end(); ++it) {
        if (it->button == button && r.has(it->x, it->y)) {
            in.clicks.erase(it);
            return true;
        }
    }
    return false;
}

// ------------------------------------------------------------ HDR state ----
static float sdrWhiteNits(const wchar_t* gdiName) {
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return 80;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) != ERROR_SUCCESS)
        return 80;
    for (UINT32 i = 0; i < np; i++) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = paths[i].sourceInfo.adapterId;
        src.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS) continue;
        if (wcscmp(src.viewGdiDeviceName, gdiName) != 0) continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL wl{};
        wl.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        wl.header.size = sizeof(wl);
        wl.header.adapterId = paths[i].targetInfo.adapterId;
        wl.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&wl.header) == ERROR_SUCCESS && wl.SDRWhiteLevel)
            return wl.SDRWhiteLevel / 1000.f * 80.f;
    }
    return 80;
}

static void applyTheme() {
    if (G.hdr) {
        g_sdr = G.sdrNits / 80.f;
        float headroom = std::clamp(G.maxNits / G.sdrNits, 1.f, 8.f);
        g_boostMax = powf(headroom, g_hdrLevel / 3.f);
        g_wide = g_hdrLevel == 0 ? 0.f : 0.25f + 0.15f * g_hdrLevel;
    } else {
        g_sdr = 1;
        g_boostMax = 1;
        g_wide = 0;
    }
    G.theme++;
}

// Which monitor is the window on, is it in HDR mode, how bright can it go.
static void detectHdr() {
    RECT wr{};
    GetWindowRect(g_hwnd, &wr);
    bool hdr = false;
    float maxNits = 80, sdr = 80;
    ComPtr<IDXGIFactory1> f;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) {
        long best = -1;
        ComPtr<IDXGIAdapter1> a;
        for (UINT ai = 0; f->EnumAdapters1(ai, &a) == S_OK; ai++) {
            ComPtr<IDXGIOutput> o;
            for (UINT oi = 0; a->EnumOutputs(oi, &o) == S_OK; oi++) {
                ComPtr<IDXGIOutput6> o6;
                DXGI_OUTPUT_DESC1 d{};
                if (SUCCEEDED(o.As(&o6)) && SUCCEEDED(o6->GetDesc1(&d))) {
                    RECT x{};
                    long area = IntersectRect(&x, &wr, &d.DesktopCoordinates) ? (x.right - x.left) * (x.bottom - x.top) : 0;
                    if (area > best) {
                        best = area;
                        hdr = d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                        maxNits = d.MaxLuminance > 0 ? d.MaxLuminance : 80;
                        sdr = hdr ? sdrWhiteNits(d.DeviceName) : 80;
                    }
                }
                o.Reset();
            }
            a.Reset();
        }
    }
    if (hdr != G.hdr || maxNits != G.maxNits || sdr != G.sdrNits) {
        G.hdr = hdr;
        G.maxNits = maxNits;
        G.sdrNits = sdr;
        applyTheme();
    }
}

static float dpiScale() {
    static float forced = [] {   // FARSIGHT_SCALE=1.5 pretends the monitor is at 150%
        wchar_t v[16] = L"";
        return GetEnvironmentVariableW(L"FARSIGHT_SCALE", v, 16) ? static_cast<float>(_wtof(v)) : 0.f;
    }();
    return forced > 0.2f ? forced : GetDpiForWindow(g_hwnd) / 96.f;
}

// --------------------------------------------------------- device setup ----
static bool createTarget() {
    ComPtr<IDXGISurface> surf;
    if (FAILED(G.sc->GetBuffer(0, IID_PPV_ARGS(&surf)))) return false;
    float dpi = 96.f * G.scale;
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_R16G16B16A16_FLOAT, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);
    if (FAILED(G.dc->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &G.target))) return false;
    D2D1_BITMAP_PROPERTIES1 sp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET, D2D1::PixelFormat(DXGI_FORMAT_R16G16B16A16_FLOAT, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi, dpi);
    if (FAILED(G.dc->CreateBitmap(D2D1::SizeU(G.pw, G.ph), nullptr, 0, &sp, &G.scene))) return false;
    if (FAILED(G.dc->CreateBitmap(D2D1::SizeU(G.pw, G.ph), nullptr, 0, &sp, &G.layer))) return false;
    g_dirty = 2;
    G.dc->SetDpi(dpi, dpi);
    G.W = G.pw / G.scale;
    G.H = G.ph / G.scale;
    return true;
}

static bool createFonts() {
    struct Spec { const wchar_t* family; float size; DWRITE_FONT_WEIGHT weight; };
    const Spec specs[F_COUNT] = {
        {L"Segoe UI Variable Text", 11.5f, DWRITE_FONT_WEIGHT_NORMAL},      // F_SMALL
        {L"Segoe UI Variable Text", 13.f, DWRITE_FONT_WEIGHT_NORMAL},       // F_BODY
        {L"Segoe UI Variable Text", 13.f, DWRITE_FONT_WEIGHT_SEMI_BOLD},    // F_BOLD
        {L"Segoe UI Variable Text", 11.5f, DWRITE_FONT_WEIGHT_BOLD},        // F_TITLE
        {L"Segoe UI Variable Display", 17.f, DWRITE_FONT_WEIGHT_SEMI_BOLD}, // F_MED
        {L"Segoe UI Variable Display", 30.f, DWRITE_FONT_WEIGHT_SEMI_LIGHT},// F_BIG
        {L"Segoe UI Variable Display", 22.f, DWRITE_FONT_WEIGHT_SEMI_BOLD}, // F_HEAD
    };
    for (int i = 0; i < F_COUNT; i++) {
        if (FAILED(G.dw->CreateTextFormat(specs[i].family, nullptr, specs[i].weight, DWRITE_FONT_STYLE_NORMAL,
                                          DWRITE_FONT_STRETCH_NORMAL, specs[i].size, L"en-us", &G.fonts[i])))
            return false;
        G.fonts[i]->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    return true;
}

static bool createDevice() {
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL fl;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION,
                                   &G.d3d, &fl, &G.d3dCtx);
    if (FAILED(hr))
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &G.d3d,
                               &fl, &G.d3dCtx);
    if (FAILED(hr)) return false;

    ComPtr<IDXGIDevice1> dxgiDev;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    if (FAILED(G.d3d.As(&dxgiDev)) || FAILED(dxgiDev->GetAdapter(&adapter)) ||
        FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))))
        return false;
    dxgiDev->SetMaximumFrameLatency(1);

    RECT rc{};
    GetClientRect(g_hwnd, &rc);
    G.pw = std::max<LONG>(1, rc.right);
    G.ph = std::max<LONG>(1, rc.bottom);
    G.scale = dpiScale();

    DXGI_SWAP_CHAIN_DESC1 d{};
    d.Width = G.pw;
    d.Height = G.ph;
    d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;   // scRGB: linear, 1.0 = 80 nits, values may exceed 1
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.Scaling = DXGI_SCALING_NONE;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    ComPtr<IDXGISwapChain1> sc1;
    if (FAILED(factory->CreateSwapChainForHwnd(G.d3d.Get(), g_hwnd, &d, nullptr, nullptr, &sc1))) return false;
    factory->MakeWindowAssociation(g_hwnd, DXGI_MWA_NO_ALT_ENTER);
    if (FAILED(sc1.As(&G.sc))) return false;
    G.sc->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);

    D2D1_FACTORY_OPTIONS opts{};
    if (!G.factory &&
        FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &opts,
                                 reinterpret_cast<void**>(G.factory.GetAddressOf()))))
        return false;
    ComPtr<ID2D1DeviceContext> dc0;
    if (FAILED(G.factory->CreateDevice(dxgiDev.Get(), &G.dev)) ||
        FAILED(G.dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc0)) || FAILED(dc0.As(&G.dc)))
        return false;
    if (FAILED(G.dc->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &G.brush))) return false;
    if (!G.round)
        G.factory->CreateStrokeStyle(
            D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                        D2D1_LINE_JOIN_ROUND),
            nullptr, 0, &G.round);
    if (!G.dw) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(G.dw.GetAddressOf()))))
            return false;
        if (!createFonts()) return false;
    }
    // The target is linear light, so glyph coverage should blend as-is:
    // gamma 1 and no contrast boost switch DirectWrite's alpha correction off.
    ComPtr<IDWriteRenderingParams> rp;
    if (SUCCEEDED(G.dw->CreateCustomRenderingParams(1.0f, 0.0f, 0.0f, DWRITE_PIXEL_GEOMETRY_FLAT,
                                                    DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC, &rp)))
        G.dc->SetTextRenderingParams(rp.Get());
    G.dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    if (FAILED(G.dc->CreateEffect(CLSID_D2D1ColorMatrix, &G.toDisplay))) return false;
    return createTarget();
}

static void resizeIfNeeded() {
    uint32_t p = g_pendingSize.load();
    UINT w = p >> 16, h = p & 0xFFFF;
    float scale = dpiScale();
    if (!w || !h || (w == G.pw && h == G.ph && scale == G.scale)) return;
    G.dc->SetTarget(nullptr);
    G.toDisplay->SetInput(0, nullptr);
    G.target.Reset();
    G.scene.Reset();
    G.layer.Reset();
    G.pw = w;
    G.ph = h;
    G.scale = scale;
    G.sc->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0);
    createTarget();
}

// --------------------------------------------------------------- graphs ----
struct GraphStyle {
    uint32_t color = pal::cpu;
    float fillA = 0.10f;     // 0 = no area fill. Linear-light alpha: 0.10 already reads as ~35%
    float lineW = 1.7f;
    bool glow = true;
    float boost = 1.f;       // share of HDR headroom the line may use at the top
};

static double g_buildAcc = 0;
static int g_buildCount = 0;

// Graph geometry is cached in pieces: finished history in blocks of BLOCK
// points, and the block still being filled in pieces of SUB points, so a new
// sample only ever re-tessellates a handful of points.
constexpr uint64_t BLOCK = 128, SUB = 16;

struct Chunk {
    uint64_t start = 0, span = 0;   // covers buckets [start, start + span]
    uint64_t builtN = 0;            // host sample count it was built from
    bool complete = false;
    double t0 = 0;         // time of its first point
    ComPtr<ID2D1GeometryRealization> fill, glow, core;
};

struct GraphCache {
    uint64_t epoch = 0, stride = 0, laidN = ~0ull, laidK0 = ~0ull;
    float w = 0, h = 0, vmax = 0;
    double window = 0;
    uint32_t theme = 0, used = 0;
    std::vector<Chunk> chunks;   // consecutive ids, oldest first
    ComPtr<ID2D1LinearGradientBrush> fillBrush, lineBrush;
};
static std::unordered_map<uint64_t, GraphCache> g_graphs;

static ComPtr<ID2D1LinearGradientBrush> gradient(float h, const D2D1_COLOR_F& top, const D2D1_COLOR_F& bottom) {
    D2D1_GRADIENT_STOP stops[2] = {{0.f, top}, {1.f, bottom}};
    ComPtr<ID2D1GradientStopCollection1> coll;
    ComPtr<ID2D1LinearGradientBrush> b;
    // scRGB in, scRGB out, float precision: stops above 1.0 survive intact.
    if (SUCCEEDED(G.dc->CreateGradientStopCollection(stops, 2, D2D1_COLOR_SPACE_SCRGB, D2D1_COLOR_SPACE_SCRGB,
                                                     D2D1_BUFFER_PRECISION_16BPC_FLOAT, D2D1_EXTEND_MODE_CLAMP,
                                                     D2D1_COLOR_INTERPOLATION_MODE_PREMULTIPLIED, &coll)))
        G.dc->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, h)), coll.Get(), &b);
    return b;
}

static uint64_t firstVisible(const Host& h, double tLeft) {
    uint64_t a = h.first(), b = h.n;
    while (a < b) {
        uint64_t m = (a + b) / 2;
        if (h.timeAt(m) < tLeft) a = m + 1; else b = m;
    }
    return a > h.first() ? a - 1 : a;
}

// A series is drawn as a row of chunks. Geometry lives in "sample space"
// (x = seconds since the chunk's first point, scaled to pixels) and is turned
// into a GPU realization once: a finished chunk is never rebuilt, only the
// short live tail is, when a sample arrives. Every frame in between
// just draws the cached realizations with a new translation, which is what makes
// the scrolling smooth at display refresh for almost no CPU.
static void buildChunk(Chunk& ck, const Host& h, const Series& s, const GraphCache& gc, const GraphStyle& st) {
    ck.fill.Reset();
    ck.glow.Reset();
    ck.core.Reset();
    ck.builtN = h.n;
    const uint64_t stride = gc.stride;
    const double pps = gc.w / gc.window;
    const float ht = gc.h, usable = gc.h - 1.5f;
    const double gap = std::max(1.0, h.interval * 6.0) + stride * h.interval;

    static std::vector<D2D1_POINT_2F> pts;
    static std::vector<size_t> runs;   // start index of each unbroken run
    pts.clear();
    runs.clear();
    runs.push_back(0);
    double prevT = 0;
    // One extra bucket: the first point of the next chunk, so neighbours join up.
    uint64_t b0 = ck.start, b1 = ck.start + ck.span;
    ck.complete = h.n >= (b1 + 1) * stride;
    for (uint64_t b = b0; b <= b1; b++) {
        uint64_t a = b * stride, e = std::min(h.n, a + stride);
        if (a >= h.n) break;
        if (a < h.first()) continue;   // already overwritten in the ring
        // Peak-preserving decimation on buckets aligned to absolute sample
        // indices, so the shape does not shimmer as the graph scrolls.
        float v = 0;
        for (uint64_t i = a; i < e; i++) v = std::max(v, s.at(i));
        double tt = h.timeAt(a);
        if (pts.empty()) ck.t0 = tt;
        else if (tt - prevT > gap) runs.push_back(pts.size());
        prevT = tt;
        float f = gc.vmax > 0 ? std::clamp(v / gc.vmax, 0.f, 1.f) : 0.f;
        pts.push_back(D2D1::Point2F(static_cast<float>((tt - ck.t0) * pps), ht - f * usable));
    }
    runs.push_back(pts.size());
    if (pts.size() < 2) return;

    ComPtr<ID2D1PathGeometry> area, line;
    ComPtr<ID2D1GeometrySink> as, ls;
    if (FAILED(G.factory->CreatePathGeometry(&area)) || FAILED(G.factory->CreatePathGeometry(&line)) ||
        FAILED(area->Open(&as)) || FAILED(line->Open(&ls)))
        return;
    bool any = false;
    for (size_t r = 0; r + 1 < runs.size(); r++) {
        size_t a = runs[r], e = runs[r + 1];
        if (e - a < 2) continue;
        any = true;
        as->BeginFigure(D2D1::Point2F(pts[a].x, ht), D2D1_FIGURE_BEGIN_FILLED);
        as->AddLines(&pts[a], static_cast<UINT32>(e - a));
        as->AddLine(D2D1::Point2F(pts[e - 1].x, ht));
        as->EndFigure(D2D1_FIGURE_END_CLOSED);
        ls->BeginFigure(pts[a], D2D1_FIGURE_BEGIN_HOLLOW);
        ls->AddLines(&pts[a + 1], static_cast<UINT32>(e - a - 1));
        ls->EndFigure(D2D1_FIGURE_END_OPEN);
    }
    as->Close();
    ls->Close();
    if (!any) return;
    const float tol = D2D1_DEFAULT_FLATTENING_TOLERANCE;
    if (st.fillA > 0) {
        // Aliased, so neighbouring chunks tile without a seam; the jagged top
        // edge is hidden under the antialiased line drawn over it.
        G.dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        G.dc->CreateFilledGeometryRealization(area.Get(), tol, &ck.fill);
        G.dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    }
    if (st.glow) G.dc->CreateStrokedGeometryRealization(line.Get(), tol, st.lineW + 4.5f, G.round.Get(), &ck.glow);
    G.dc->CreateStrokedGeometryRealization(line.Get(), tol, st.lineW, G.round.Get(), &ck.core);
}

static double tRightOf(const Host& h, double now) { return now - std::clamp(h.interval * 1.5 + 0.04, 0.06, 3.0); }

static void drawSeries(uint64_t key, const Host& h, const Series& s, const R& r, float vmax, double window,
                       double tRight, const GraphStyle& st) {
    if (g_pass != 1) return;
    GraphCache& gc = g_graphs[key];
    gc.used = G.frame;
    if (h.n < 2 || r.w < 4 || r.h < 4) return;

    // Decimate when there are more samples than pixels. The stride only moves
    // when it is clearly wrong, so it cannot flap and thrash the cache.
    double ideal = (window / std::max(0.005, h.interval)) / (r.w * 1.5);
    uint64_t stride = gc.stride;
    if (stride == 0 || ideal > stride || ideal < stride * 0.4) stride = std::max<uint64_t>(1, static_cast<uint64_t>(ceil(ideal)));

    if (gc.epoch != h.epoch || gc.w != r.w || gc.h != r.h || gc.vmax != vmax || gc.window != window ||
        gc.stride != stride) {
        gc.chunks.clear();
        gc.lineBrush.Reset();
        gc.laidN = ~0ull;
        gc.epoch = h.epoch; gc.w = r.w; gc.h = r.h; gc.vmax = vmax; gc.window = window; gc.stride = stride;
    }
    if (gc.theme != G.theme || !gc.lineBrush) {
        gc.theme = G.theme;
        // Brightness encodes load: the line is at SDR level near zero and
        // climbs into the display's HDR headroom toward 100%.
        gc.lineBrush = gradient(r.h, acc(st.color, 1.f, st.boost), acc(st.color, 1.f, 0.f));
        gc.fillBrush = gradient(r.h, acc(st.color, st.fillA, st.boost * 0.35f), acc(st.color, st.fillA * 0.06f, 0.f));
    }

    uint64_t lastB = (h.n - 1) / stride;
    uint64_t kc = lastB / BLOCK, k0 = (firstVisible(h, tRight - window) / stride) / BLOCK;
    if (gc.laidN != h.n || gc.laidK0 != k0) {
        gc.laidN = h.n;
        gc.laidK0 = k0;
        static std::vector<Chunk> next;
        next.clear();
        auto take = [&](uint64_t start, uint64_t span) {
            for (Chunk& c : gc.chunks)
                if (c.span == span && c.start == start) {
                    next.push_back(std::move(c));
                    c.span = 0;
                    return;
                }
            Chunk c;
            c.start = start;
            c.span = span;
            next.push_back(std::move(c));
        };
        for (uint64_t k = k0; k < kc; k++) take(k * BLOCK, BLOCK);
        for (uint64_t b = kc * BLOCK; b <= lastB; b += SUB) take(b, SUB);
        gc.chunks.swap(next);
    }
    for (Chunk& ck : gc.chunks) {
        if (ck.builtN == h.n || (ck.complete && ck.builtN)) continue;
        double tb = nowSec();
        buildChunk(ck, h, s, gc, st);
        g_buildAcc += nowSec() - tb;
        g_buildCount++;
    }

    double pps = r.w / window;
    clipPush(r);
    D2D1_MATRIX_3X2_F old;
    G.dc->GetTransform(&old);
    auto place = [&](const Chunk& ck) {
        G.dc->SetTransform(D2D1::Matrix3x2F::Translation(r.r() - static_cast<float>((tRight - ck.t0) * pps), r.y) * old);
    };
    if (gc.fillBrush) {
        G.dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        for (const Chunk& ck : gc.chunks)
            if (ck.fill) { place(ck); G.dc->DrawGeometryRealization(ck.fill.Get(), gc.fillBrush.Get()); }
        G.dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    }
    G.brush->SetColor(acc(st.color, 0.05f, st.boost * 0.5f));
    for (const Chunk& ck : gc.chunks)
        if (ck.glow) { place(ck); G.dc->DrawGeometryRealization(ck.glow.Get(), G.brush.Get()); }
    if (gc.lineBrush)
        for (const Chunk& ck : gc.chunks)
            if (ck.core) { place(ck); G.dc->DrawGeometryRealization(ck.core.Get(), gc.lineBrush.Get()); }
    G.dc->SetTransform(old);
    clipPop();
}

static void drawGrid(const R& r, double window, double tRight) {
    if (g_pass != 1) return;
    Dyn dyn;
    D2D1_COLOR_F c = col(0xFFFFFF, 0.011f);
    for (int i = 1; i < 4; i++) fill({r.x, r.y + r.h * i / 4.f - 0.5f, r.w, 1}, c);
    double step = window <= 30 ? 5 : window <= 60 ? 10 : window <= 120 ? 20 : 60;
    double pps = r.w / window;
    for (double tt = floor(tRight / step) * step; tt > tRight - window; tt -= step) {
        float x = r.r() - static_cast<float>((tRight - tt) * pps);
        fill({x - 0.5f, r.y, 1, r.h}, c);
    }
    fill({r.x, r.b() - 1, r.w, 1}, col(0xFFFFFF, 0.03f));
}

static float seriesMax(const Host& h, const Series& s, double tLeft) {
    float m = 0;
    for (uint64_t i = firstVisible(h, tLeft); i < h.n; i++) m = std::max(m, s.at(i));
    return m;
}
static float niceBytes(float v, float floorV) {
    v = std::max(v * 1.15f, floorV);
    float unit = 1024.f;
    while (v >= unit * 1024.f) unit *= 1024.f;
    for (float m : {1.f, 2.f, 5.f, 10.f, 20.f, 50.f, 100.f, 200.f, 500.f})
        if (v <= unit * m) return unit * m;
    return unit * 1024.f;
}

// Sample under the mouse, if the mouse is over this graph.
static bool graphProbe(const Host& h, const R& r, double window, double tRight, uint64_t& idx, float& x) {
    if (!hover(r) || h.n == 0) return false;
    double tx = tRight - (r.r() - in.mx) * window / r.w;
    uint64_t a = h.first(), b = h.n;
    while (a < b) {
        uint64_t m = (a + b) / 2;
        if (h.timeAt(m) < tx) a = m + 1; else b = m;
    }
    if (a >= h.n) a = h.n - 1;
    if (a > h.first() && fabs(h.timeAt(a - 1) - tx) < fabs(h.timeAt(a) - tx)) a--;
    idx = a;
    x = r.r() - static_cast<float>((tRight - h.timeAt(a)) * r.w / window);
    return x >= r.x - 1 && x <= r.r() + 1;
}

struct TipLine { uint32_t color; std::wstring s; };
static void tooltip(const R& bounds, float x, const std::vector<TipLine>& lines) {
    if (g_pass != 1) return;
    Dyn dyn;
    float w = 0;
    for (auto& l : lines) w = std::max(w, textW(F_SMALL, l.s));
    w += 16;
    float h = 8 + 16.f * lines.size();
    float tx = x + 10;
    if (tx + w > bounds.r() - 2) tx = x - 10 - w;
    R box{tx, bounds.y + 6, w, h};
    fill({x - 0.5f, bounds.y, 1, bounds.h}, col(0xFFFFFF, 0.14f));
    rfill(box, 6, col(0x05060A, 0.92f));
    rstroke(box, 6, col(pal::border));
    float y = box.y + 4;
    for (auto& l : lines) {
        text(box.x + 8, y, F_SMALL, l.color == pal::dim ? col(pal::dim) : acc(l.color, 1.f, 0.15f), l.s);
        y += 16;
    }
}

// ---- per-core heat map: an FP16 bitmap used as a ring buffer of columns ------
static struct Heat {
    ComPtr<ID2D1Bitmap1> bmp;
    int host = 0;
    uint64_t epoch = 0, n = 0;
    uint32_t rows = 0, theme = 0;
    uint16_t lut[256][4];
    std::vector<uint16_t> buf;
} g_heat;

static uint16_t halfOf(float f) {
    uint32_t x;
    memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000;
    int e = static_cast<int>((x >> 23) & 0xFF) - 127 + 15;
    uint32_t m = x & 0x7FFFFF;
    if (e <= 0) {
        if (e < -10) return static_cast<uint16_t>(sign);
        m |= 0x800000;
        return static_cast<uint16_t>(sign | (m >> (14 - e)));
    }
    if (e >= 31) return static_cast<uint16_t>(sign | 0x7BFF);
    return static_cast<uint16_t>(sign | (e << 10) | (m >> 13));
}

static void buildHeatLut() {
    struct Stop { float at; Lin c; };
    const Stop stops[] = {{0.00f, {0.004f, 0.007f, 0.016f}}, {0.12f, {0.006f, 0.030f, 0.120f}},
                          {0.42f, {0.000f, 0.260f, 0.900f}}, {0.72f, {0.050f, 0.850f, 1.000f}},
                          {1.00f, {0.550f, 0.950f, 1.000f}}};
    for (int v = 0; v < 256; v++) {
        float f = v / 255.f;
        int k = 0;
        while (k < 3 && f > stops[k + 1].at) k++;
        float u = (f - stops[k].at) / (stops[k + 1].at - stops[k].at);
        Lin c{stops[k].c.r + (stops[k + 1].c.r - stops[k].c.r) * u, stops[k].c.g + (stops[k + 1].c.g - stops[k].c.g) * u,
              stops[k].c.b + (stops[k + 1].c.b - stops[k].c.b) * u};
        c = wideGamut(c, g_wide * std::min(1.f, f * 2.f));
        float m = 1.f + (g_boostMax - 1.f) * 0.6f * powf(f, 2.2f);
        g_heat.lut[v][0] = halfOf(c.r * m);
        g_heat.lut[v][1] = halfOf(c.g * m);
        g_heat.lut[v][2] = halfOf(c.b * m);
        g_heat.lut[v][3] = halfOf(1.f);
    }
}

static void heatUpload(const Host& h, uint64_t from, uint64_t to) {   // absolute sample indices, one ring segment
    uint32_t rows = g_heat.rows;
    uint32_t cols = static_cast<uint32_t>(to - from);
    if (!cols) return;
    g_heat.buf.resize(size_t(rows) * cols * 4);
    for (uint32_t x = 0; x < cols; x++) {
        const uint8_t* src = &h.coreHist[((from + x) & (CAP - 1)) * rows];
        for (uint32_t y = 0; y < rows; y++) memcpy(&g_heat.buf[(size_t(y) * cols + x) * 4], g_heat.lut[src[y]], 8);
    }
    uint32_t c0 = static_cast<uint32_t>(from & (CAP - 1));
    D2D1_RECT_U rc{c0, 0, c0 + cols, rows};
    g_heat.bmp->CopyFromMemory(&rc, g_heat.buf.data(), cols * 8);
}

static void heatRange(const Host& h, uint64_t from, uint64_t to) {
    while (from < to) {
        uint64_t segEnd = std::min(to, (from | (CAP - 1)) + 1);
        heatUpload(h, from, segEnd);
        from = segEnd;
    }
}

static void drawHeat(const Host& h, const R& r, double window, double tRight) {
    if (g_pass != 1) return;
    Dyn dyn;
    if (!h.logical || h.coreHist.size() != CAP * h.logical || h.n < 2) return;
    bool full = !g_heat.bmp || g_heat.host != h.id || g_heat.epoch != h.epoch || g_heat.rows != h.logical ||
                g_heat.theme != G.theme || h.n < g_heat.n || h.n - g_heat.n > CAP / 2;
    if (full) {
        if (!g_heat.bmp || g_heat.rows != h.logical) {
            g_heat.bmp.Reset();
            D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_R16G16B16A16_FLOAT, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
            if (FAILED(G.dc->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(CAP), h.logical), nullptr, 0, &bp, &g_heat.bmp)))
                return;
        }
        if (g_heat.theme != G.theme) buildHeatLut();
        g_heat.host = h.id; g_heat.epoch = h.epoch; g_heat.rows = h.logical; g_heat.theme = G.theme;
        heatRange(h, h.first(), h.n);
    } else if (h.n > g_heat.n) {
        heatRange(h, g_heat.n, h.n);
    }
    g_heat.n = h.n;

    uint64_t i0 = firstVisible(h, tRight - window);
    uint64_t count = h.n - i0;
    if (count < 2) return;
    double pps = r.w / window;
    double xa = r.r() - (tRight - h.timeAt(i0)) * pps;
    double xb = r.r() - (tRight - h.timeAt(h.n - 1)) * pps;
    double cw = (xb - xa) / (count - 1);
    xa -= cw * 0.5;
    clipPush(r);
    uint64_t i = i0;
    while (i < h.n) {
        uint64_t segEnd = std::min(h.n, (i | (CAP - 1)) + 1);
        float c0 = static_cast<float>(i & (CAP - 1));
        D2D1_RECT_F src{c0, 0, c0 + static_cast<float>(segEnd - i), static_cast<float>(h.logical)};
        D2D1_RECT_F dst{static_cast<float>(xa + (i - i0) * cw), r.y, static_cast<float>(xa + (segEnd - i0) * cw), r.b()};
        G.dc->DrawBitmap(g_heat.bmp.Get(), &dst, 1.f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &src);
        i = segEnd;
    }
    float rowH = r.h / h.logical;
    if (rowH >= 5.f)
        for (uint32_t c = 1; c < h.logical; c++) fill({r.x, r.y + rowH * c - 0.5f, r.w, 1}, col(pal::panel, 0.7f));
    clipPop();
}

// ------------------------------------------------------------- UI state ----
static int g_sel = 0;
static float g_lastMx = -1e5f, g_lastMy = -1e5f;
static int g_windowIdx = 1;                  // 30 s / 1 m / 5 m
static const double kWindows[] = {30, 60, 300};
static int g_rateIdx = 2;                    // 2 / 5 / 10 / 20 Hz
static const int kRates[] = {500, 200, 100, 50};
static int g_sortCol = 2;
static bool g_sortDesc = true;
static float g_scroll = 0, g_scrollTarget = 0;
static bool g_showStats = false;
static double g_frameMs = 0, g_fps = 0;
static double g_prof[6] = {};   // ms, smoothed: static pass, dynamic pass, -, -, composite, end
static void prof(int slot, double& t0) {
    double t = nowSec();
    g_prof[slot] += ((t - t0) * 1000.0 - g_prof[slot]) * 0.05;
    t0 = t;
}

struct Snap {   // readouts refresh a few times a second so digits stay legible
    proto::Fast f;
    int64_t tick = -1;
    uint64_t epoch = 0;
    float cpu = 0, mem = 0, gpu = 0;   // eased meter positions
};
static std::unordered_map<int, Snap> g_snaps;

static struct {
    int host = 0;
    uint64_t seq = ~0ull;
    int col = -1;
    bool desc = false;
    std::vector<uint32_t> order;
} g_order;

static float gpuPeak(const proto::Fast& f) {
    float m = 0;
    for (auto& g : f.gpus) m = std::max(m, g.util);
    return m;
}

static Snap& snapOf(const Host& h, double now, float dt) {
    Snap& s = g_snaps[h.id];
    int64_t tick = static_cast<int64_t>(now * 4.0);   // every host refreshes on the same frame
    if (s.epoch != h.epoch || s.tick != tick) {
        s.f = h.last;
        s.tick = tick;
        s.epoch = h.epoch;
    }
    if (g_pass != 1) return s;
    float k = 1.f - expf(-dt * 14.f);
    float mem = h.last.memTotal ? float(double(h.last.memTotal - h.last.memAvail) / double(h.last.memTotal) * 100.0) : 0.f;
    s.cpu += (h.last.cpu - s.cpu) * k;
    s.mem += (mem - s.mem) * k;
    s.gpu += (gpuPeak(h.last) - s.gpu) * k;
    return s;
}

static uint32_t stateColor(const Host& h, double now) {
    if (h.state == HostState::Online) return (now - h.lastArrival > 3.0) ? pal::warn : pal::ok;
    if (h.state == HostState::Offline) return pal::bad;
    return pal::warn;
}

// ---- segmented control, laid out leftwards from xRight -----------------------
static int segmented(float& xRight, float y, const wchar_t* label, const std::vector<std::wstring>& items, int cur) {
    const float padX = 10, hgt = 24;
    float total = 0;
    for (auto& s : items) total += textW(F_SMALL, s) + padX * 2;
    R box{xRight - total, y, total, hgt};
    rfill(box, 7, col(pal::panel));
    rstroke(box, 7, col(pal::border));
    int hit = -1;
    float x = box.x;
    for (int i = 0; i < static_cast<int>(items.size()); i++) {
        float w = textW(F_SMALL, items[i]) + padX * 2;
        R cell{x, y, w, hgt};
        if (i == cur) rfill({x + 2, y + 2, w - 4, hgt - 4}, 5, col(0x222A3B));
        else if (hover(cell)) rfill({x + 2, y + 2, w - 4, hgt - 4}, 5, col(0x151A25));
        text(x + w * 0.5f, y + 4, F_SMALL, i == cur ? col(pal::text) : col(pal::dim), items[i], 1);
        if (clicked(cell)) hit = i;
        x += w;
    }
    float lw = text(box.x - 8, y + 4, F_SMALL, col(pal::faint), label, 2);
    xRight = box.x - (lw > 0 ? 8 + lw + 18 : 10);
    return hit;
}

// ---- panel chrome: returns the rect left for the graph -----------------------
static R panel(const R& r, const std::wstring& title, uint32_t accent, const std::wstring& sub, const std::wstring& big,
               const std::wstring& stats, int bigFont = F_BIG) {
    rfill(r, 12, col(pal::panel));
    rstroke(r, 12, col(pal::border));
    float bw = big.empty() ? 0 : textW(bigFont, big);
    float room = r.w - 32 - (bw ? bw + 14 : 0);
    float tw = text(r.x + 16, r.y + 12, F_TITLE, acc(accent, 1.f, 0.25f), title);
    text(r.x + 16 + tw + 10, r.y + 12, F_SMALL, col(pal::dim), fit(F_SMALL, sub, room - tw - 10));
    text(r.x + 16, r.y + 31, F_SMALL, col(pal::dim), fit(F_SMALL, stats, room));
    if (!big.empty())
        text(r.r() - 16, r.y + (bigFont == F_BIG ? 7 : 16), bigFont, acc(accent, 1.f, 0.35f), big, 2);
    return {r.x + 12, r.y + 58, r.w - 24, std::max(8.f, r.h - 70)};
}

static uint64_t gkey(const Host& h, int slot, int variant = 0) {
    return (uint64_t(h.id) << 32) | (uint64_t(slot) << 8) | uint64_t(variant);
}

// ------------------------------------------------------ in-app dialogs ----
// Adding and removing machines happens in the app's own UI. A dialog is drawn
// entirely in the per-frame pass, so it sits above the graphs, which keep
// running dimmed underneath.
enum { M_NONE, M_ADD, M_REMOVE };

struct TextField {
    std::wstring text;
    size_t caret = 0;
    bool all = false;   // everything selected (Ctrl+A): the next edit replaces it
};

static struct {
    int kind = M_NONE;
    TextField name;
    int via = 0;                 // 0 automatic, 1 SSH, 2 WinRM
    std::wstring error;
    int removeId = 0;
    std::wstring removeName, removeComputer;
    int copied = 0;              // which setup command was copied last: 1 SSH, 2 WinRM, -1 failed
    double copiedAt = -100;
} g_modal;
static std::atomic<int> g_copied{0};      // window thread -> UI: the clipboard now holds a setup command
static std::atomic<int> g_askRemove{0};   // window thread -> UI: ask before removing this machine

static void openAdd() {
    g_modal.kind = M_ADD;
    g_modal.name = TextField{};
    g_modal.via = 0;
    g_modal.error.clear();
    g_modal.copied = 0;
}
static void openRemove(const Host& h) {
    g_modal.kind = M_REMOVE;
    g_modal.removeId = h.id;
    g_modal.removeName = h.name.empty() ? h.target : h.name;
    g_modal.removeComputer = h.computer();
}

// style: 0 plain, 1 primary, 2 destructive
static bool button(const R& r, const std::wstring& label, int style = 0) {
    bool hov = hover(r);
    float ty = r.y + (r.h - 18) * 0.5f;
    if (style == 0) {
        rfill(r, 8, col(hov ? 0x1B2130 : 0x131722));
        rstroke(r, 8, col(hov ? 0x33405C : pal::border));
        text(r.x + r.w * 0.5f, ty, F_BODY, col(hov ? pal::text : 0xC4CAD8), label, 1);
    } else {
        uint32_t accent = style == 2 ? pal::bad : pal::cpu;
        rfill(r, 8, acc(accent, hov ? 0.30f : 0.18f, 0.2f));
        rstroke(r, 8, acc(accent, hov ? 0.95f : 0.6f, 0.3f));
        text(r.x + r.w * 0.5f, ty, F_BOLD, col(pal::text), label, 1);
    }
    return clicked(r);
}

static int segmentedAt(float x, float y, const std::vector<std::wstring>& items, int cur, float& endX) {
    const float padX = 14, hgt = 30;
    float total = 0;
    for (auto& s : items) total += textW(F_BODY, s) + padX * 2;
    R box{x, y, total, hgt};
    rfill(box, 8, col(0x080A0F));
    rstroke(box, 8, col(pal::border));
    int hit = -1;
    for (int i = 0; i < static_cast<int>(items.size()); i++) {
        float w = textW(F_BODY, items[i]) + padX * 2;
        R cell{x, y, w, hgt};
        if (i == cur) rfill({x + 2, y + 2, w - 4, hgt - 4}, 6, col(0x222A3B));
        else if (hover(cell)) rfill({x + 2, y + 2, w - 4, hgt - 4}, 6, col(0x151A25));
        text(x + w * 0.5f, y + 6, F_BODY, i == cur ? col(pal::text) : col(pal::dim), items[i], 1);
        if (clicked(cell)) hit = i;
        x += w;
    }
    endX = x;
    return hit;
}

// Single-line text input: typing, Backspace/Delete, arrows, Home/End, Ctrl+A, Ctrl+V, click to place the caret.
static void textField(TextField& f, const R& r, const std::wstring& placeholder, double now) {
    const float padX = 12;
    if (g_pass == 1) {
        for (int k : in.keys) {
            if (k == VK_BACK) {
                if (f.all) { f.text.clear(); f.caret = 0; }
                else if (f.caret > 0) f.text.erase(--f.caret, 1);
            } else if (k == VK_DELETE) {
                if (f.all) { f.text.clear(); f.caret = 0; }
                else if (f.caret < f.text.size()) f.text.erase(f.caret, 1);
            } else if (k == VK_LEFT) {
                if (f.all) f.caret = 0; else if (f.caret > 0) f.caret--;
            } else if (k == VK_RIGHT) {
                if (f.all) f.caret = f.text.size(); else if (f.caret < f.text.size()) f.caret++;
            } else if (k == VK_HOME) {
                f.caret = 0;
            } else if (k == VK_END) {
                f.caret = f.text.size();
            } else {
                continue;
            }
            f.all = false;
        }
        for (wchar_t ch : in.chars) {
            if (ch == 1) { f.all = !f.text.empty(); continue; }
            if (ch < 32 || ch == 127) continue;
            if (f.all) { f.text.clear(); f.caret = 0; f.all = false; }
            if (f.text.size() < 200) f.text.insert(f.caret++, 1, ch);
        }
        if (clicked(r)) {
            float want = in.mx - (r.x + padX), bestD = 1e9f;
            for (size_t i = 0; i <= f.text.size(); i++) {
                float d = fabsf(textW(F_BODY, f.text.substr(0, i)) - want);
                if (d < bestD) { bestD = d; f.caret = i; }
            }
            f.all = false;
        }
    }
    rfill(r, 8, col(0x080A0F));
    rstroke(r, 8, acc(pal::cpu, 0.75f, 0.3f));
    float ty = r.y + (r.h - 18) * 0.5f;
    clipPush({r.x + 6, r.y, r.w - 12, r.h});
    if (f.text.empty()) {
        text(r.x + padX, ty, F_BODY, col(pal::faint), placeholder);
    } else {
        if (f.all) fill({r.x + padX - 2, r.y + 7, textW(F_BODY, f.text) + 4, r.h - 14}, acc(pal::cpu, 0.25f));
        text(r.x + padX, ty, F_BODY, col(pal::text), f.text);
    }
    if (!f.all && fmod(now, 1.1) < 0.6)
        fill({r.x + padX + textW(F_BODY, f.text.substr(0, f.caret)), r.y + 8, 1.5f, r.h - 16}, col(pal::text));
    clipPop();
}

static void modal(double now) {
    Dyn dyn;
    fill({0, 0, G.W, G.H}, col(0x000000, 0.62f));
    bool enter = false, esc = false;
    if (g_pass == 1)
        for (int k : in.keys) {
            if (k == VK_RETURN) enter = true;
            if (k == VK_ESCAPE) esc = true;
        }

    if (g_modal.kind == M_REMOVE) {
        R box{(G.W - 460) * 0.5f, std::max(20.f, (G.H - 196) * 0.5f - 20), 460, 196};
        rfill(box, 14, col(0x0F131B));
        rstroke(box, 14, col(0x2A3550));
        text(box.x + 26, box.y + 22, F_MED, col(pal::text), fit(F_MED, L"Remove " + g_modal.removeName + L"?", box.w - 52));
        text(box.x + 26, box.y + 60, F_BODY, col(pal::dim), L"It leaves this list, and its saved WinRM sign-in is forgotten.");
        text(box.x + 26, box.y + 82, F_BODY, col(pal::dim), L"Nothing is changed on that machine.");
        R ok{box.r() - 26 - 116, box.b() - 24 - 36, 116, 36};
        R cancel{ok.x - 10 - 116, ok.y, 116, 36};
        bool yes = button(ok, L"Remove", 2) || enter;
        bool no = button(cancel, L"Cancel") || esc;
        if (yes) post(new UiReq{REQ_REMOVE, g_modal.removeId, 0, {}, {}, false, Transport::Auto, g_modal.removeComputer});
        if (yes || no) g_modal.kind = M_NONE;
        return;
    }

    R box{(G.W - 580) * 0.5f, std::max(20.f, (G.H - 452) * 0.5f - 20), 580, 452};
    rfill(box, 14, col(0x0F131B));
    rstroke(box, 14, col(0x2A3550));
    float x0 = box.x + 28, w = box.w - 56, y = box.y;
    text(x0, y + 24, F_MED, col(pal::text), L"Add a machine");
    text(x0, y + 54, F_SMALL, col(pal::dim),
         L"Any Windows PC this one can reach: on your network, over a VPN, or across the internet.");

    text(x0, y + 88, F_TITLE, col(pal::faint), L"NAME OR ADDRESS");
    textField(g_modal.name, {x0, y + 108, w, 38},
              L"office-pc        192.168.1.20        sam@office-pc        host:2222", now);

    text(x0, y + 162, F_TITLE, col(pal::faint), L"CONNECT USING");
    float endX = x0;
    int v = segmentedAt(x0, y + 182, {L"Automatic", L"SSH", L"WinRM"}, g_modal.via, endX);
    if (v >= 0) g_modal.via = v;
    static const wchar_t* hints[3] = {L"SSH first, WinRM if that fails", L"key sign-in, never a password",
                                      L"PowerShell remoting; may need Trust and Sign in"};
    text(endX + 14, y + 188, F_SMALL, col(pal::dim), fit(F_SMALL, hints[g_modal.via], x0 + w - endX - 14));
    if (!g_modal.error.empty())
        text(x0, y + 220, F_SMALL, acc(pal::bad, 1.f), fit(F_SMALL, g_modal.error, w));

    fill({x0, y + 248, w, 1}, col(pal::border));
    text(x0, y + 264, F_BOLD, col(pal::text), L"First time connecting to that PC?");
    text(x0, y + 288, F_SMALL, col(pal::dim),
         L"It needs one command, run once on that PC in PowerShell as administrator.");
    text(x0, y + 306, F_SMALL, col(pal::dim), L"Copy it here, paste it there. It prints the name to enter above.");
    R copySsh{x0, y + 332, 214, 34}, copyWinRm{x0 + 224, y + 332, 232, 34};
    if (button(copySsh, L"Copy SSH setup command")) post(new UiReq{REQ_COPY_SSH});
    if (button(copyWinRm, L"Copy WinRM setup command")) post(new UiReq{REQ_COPY_WINRM});
    if (int c = g_copied.exchange(0)) {
        g_modal.copied = c;
        g_modal.copiedAt = now;
    }
    if (g_modal.copied && now - g_modal.copiedAt < 10.0)
        text(x0, y + 374, F_SMALL, g_modal.copied > 0 ? acc(pal::ok, 1.f) : acc(pal::bad, 1.f),
             g_modal.copied == 1   ? L"SSH command copied. Paste it into PowerShell (Admin) on the other PC."
             : g_modal.copied == 2 ? L"WinRM command copied. Paste it into PowerShell (Admin) on the other PC."
                                   : L"Could not copy the command.");

    R ok{box.r() - 28 - 140, box.b() - 24 - 36, 140, 36};
    R cancel{ok.x - 10 - 110, ok.y, 110, 36};
    bool add = button(ok, L"Add machine", 1) || enter;
    bool no = button(cancel, L"Cancel") || esc;
    if (no) { g_modal.kind = M_NONE; return; }
    if (!add) return;

    std::wstring t = g_modal.name.text;
    while (!t.empty() && t.back() == L' ') t.pop_back();
    while (!t.empty() && t.front() == L' ') t.erase(0, 1);
    bool pinned = _wcsnicmp(t.c_str(), L"ssh:", 4) == 0 || _wcsnicmp(t.c_str(), L"winrm:", 6) == 0;
    std::wstring spec = pinned ? t : (g_modal.via == 1 ? L"ssh:" : g_modal.via == 2 ? L"winrm:" : L"") + t;
    Transport pref;
    std::wstring target;
    int port = 0;
    if (t.empty() || !parseSpec(spec, pref, target, port)) {
        g_modal.error = L"Enter a machine name, an IP address, or user@name. Add :port for a non-standard port.";
        return;
    }
    for (auto& h : g_hosts)
        if (!h->local && h->port == port && _wcsicmp(h->target.c_str(), target.c_str()) == 0) {
            g_sel = h->id;   // already in the list: just show it
            g_modal.kind = M_NONE;
            return;
        }
    post(new UiReq{REQ_ADD, 0, 0, spec});
    g_modal.kind = M_NONE;
}

// ------------------------------------------------------------- sidebar ----
constexpr float SBW = 252;

static void sidebar(double now, float dt) {
    fill({0, 0, SBW, G.H}, col(pal::side));
    fill({SBW - 1, 0, 1, G.H}, col(pal::border));
    text(18, 18, F_TITLE, acc(pal::cpu, 1.f, 0.3f), L"F A R S I G H T");
    text(SBW - 18, 18, F_SMALL, col(pal::faint), fmt(L"%zu machines", g_hosts.size()), 2);

    float y = 52;
    for (auto& hp : g_hosts) {
        Host& h = *hp;
        R card{10, y, SBW - 20, 106};
        if (card.b() > G.H - 56) break;
        bool sel = h.id == g_sel;
        bool over = hover(card);
        rfill(card, 10, col(sel ? pal::cardSel : over ? pal::cardHover : pal::card));
        if (sel) {
            rstroke(card, 10, col(0x2A3550));
            rfill({card.x, card.y + 14, 3, card.h - 28}, 1.5f, acc(pal::cpu, 1.f, 0.6f));
        }
        Snap& s = snapOf(h, now, dt);

        // CPU history as a faint backdrop on the top half of the card.
        if (h.n > 2 && !over) {
            GraphStyle st;
            st.color = pal::cpu; st.fillA = 0.05f; st.lineW = 1.f; st.glow = false; st.boost = 0.3f;
            drawSeries(gkey(h, 1, 1), h, h.cpu, {card.r() - 74, card.y + 9, 64, 20}, 100, 60, tRightOf(h, now), st);
        }

        uint32_t sc = stateColor(h, now);
        if (emit()) {
            G.brush->SetColor(acc(sc, 0.07f, 0.5f));
            G.dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(card.x + 18, card.y + 20), 7, 7), G.brush.Get());
            G.brush->SetColor(acc(sc, 1.f, 0.8f));
            G.dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(card.x + 18, card.y + 20), 3.5f, 3.5f), G.brush.Get());
        }
        text(card.x + 32, card.y + 11, F_BOLD, col(pal::text), fit(F_BOLD, h.name.empty() ? h.target : h.name, card.w - 32 - 82));
        clipPush({card.x, card.y, card.w - 8, card.h});
        std::wstring line2 = h.state == HostState::Online ? (h.local ? L"This PC \x00B7 " : L"") + shortCpu(h.cpuName)
                                                           : h.status;
        text(card.x + 32, card.y + 29, F_SMALL, col(h.state == HostState::Offline ? pal::bad : pal::dim, 0.9f),
             fit(F_SMALL, line2, card.w - 44));
        clipPop();

        float memNow = s.f.memTotal ? float(double(s.f.memTotal - s.f.memAvail) / double(s.f.memTotal) * 100.0) : 0.f;
        const struct { const wchar_t* label; float v, shown; uint32_t color; bool present; } meters[3] = {
            {L"CPU", s.cpu, s.f.cpu, pal::cpu, true},
            {L"MEM", s.mem, memNow, pal::mem, true},
            {L"GPU", s.gpu, gpuPeak(s.f), pal::gpu, !h.gpus.empty()}};
        for (int m = 0; m < 3; m++) {
            float my = card.y + 53 + m * 16.f;
            text(card.x + 14, my - 2, F_SMALL, col(pal::faint), meters[m].label);
            R track{card.x + 48, my + 4, card.w - 48 - 50, 5};
            rfill(track, 2.5f, col(pal::track));
            bool live = h.haveHello && meters[m].present;
            if (live) {
                Dyn dyn;   // the bar eases every frame; its label ticks with the snapshot
                float f = std::clamp(meters[m].v / 100.f, 0.f, 1.f);
                if (f > 0.004f)
                    rfill({track.x, track.y, std::max(5.f, track.w * f), track.h}, 2.5f,
                          acc(meters[m].color, h.state == HostState::Online ? 1.f : 0.12f, f * f));
            }
            text(card.r() - 12, my - 2, F_SMALL, col(pal::dim), live ? fmt(L"%.0f%%", meters[m].shown) : L"\x2013", 2);
        }

        // Under the mouse, the sparkline gives way to a menu button and, for
        // remote machines, a remove button.
        bool menu = clicked(card, 1);
        if (over) {
            auto icon = [&](const R& b, const wchar_t* glyph, bool danger) {
                bool hv = hover(b);
                rfill(b, 6, hv ? (danger ? acc(pal::bad, 0.40f) : col(0x2A3348)) : col(0x1A2030));
                text(b.x + b.w * 0.5f, b.y + 2, F_BODY, col(hv ? pal::text : pal::dim), glyph, 1);
                return clicked(b);
            };
            R bx{card.r() - 10 - 24, card.y + 8, 24, 22};
            R bm = h.local ? bx : R{bx.x - 28, bx.y, 24, 22};
            if (!h.local && icon(bx, L"\x00D7", true)) openRemove(h);
            if (icon(bm, L"\x2026", false)) menu = true;
        }
        if (menu) {
            g_sel = h.id;
            post(new UiReq{REQ_HOST_MENU, h.id, 0, {}, h.name, h.local, h.pref.load(), h.computer()});
        }
        if (clicked(card)) g_sel = h.id;
        y += card.h + 8;
    }

    R add{10, G.H - 46, SBW - 20, 34};
    rfill(add, 9, col(hover(add) ? 0x161B28 : pal::card));
    rstroke(add, 9, col(pal::border));
    text(add.x + add.w * 0.5f, add.y + 8, F_BODY, col(hover(add) ? pal::text : pal::dim), L"+  Add machine", 1);
    if (clicked(add)) openAdd();

    if (g_showStats)
        text(18, G.H - 66, F_SMALL, col(pal::faint), fmt(L"%.2f ms \x00B7 %.0f fps \x00B7 %s", g_frameMs, g_fps,
                                                         G.hdr ? L"HDR" : L"SDR"));
}

// -------------------------------------------------------------- header ----
static void header(Host& h, double now) {
    float x0 = SBW + 22;
    bool roomy = G.W >= 1200;
    std::wstring sub;
    if (h.haveHello) {
        sub = h.os + L"  \x00B7  " + shortCpu(h.cpuName) + fmt(L"  \x00B7  %uC / %uT  \x00B7  ", h.cores, h.logical) +
              bytesStr(double(h.ramTotal)) + L" RAM";
        if (h.uptimeMs) sub += L"  \x00B7  " + uptimeStr(h.uptimeMs);
        Transport via = h.active.load();
        if (!h.local && via != Transport::Auto) sub += via == Transport::WinRm ? L"  \x00B7  via WinRM" : L"  \x00B7  via SSH";
    }
    float xr = G.W - 18;
    // HDR chip
    {
        static const wchar_t* levels[] = {L"off", L"subtle", L"vivid", L"max"};
        std::wstring s = G.hdr ? fmt(L"HDR  %.0f nits  \x00B7  %s", G.maxNits, levels[g_hdrLevel]) : L"SDR display";
        float w = textW(F_SMALL, s) + 22;
        R chip{xr - w, 12, w, 24};
        rfill(chip, 7, col(pal::panel));
        rstroke(chip, 7, G.hdr ? acc(pal::vram, 0.35f, 0.4f) : col(pal::border));
        text(chip.x + w * 0.5f, chip.y + 4, F_SMALL, G.hdr ? acc(pal::vram, 1.f, 0.5f) : col(pal::faint), s, 1);
        if (G.hdr && clicked(chip)) {
            g_hdrLevel = (g_hdrLevel + 1) % 4;
            applyTheme();
        }
        xr = chip.x - 18;
    }
    int r = segmented(xr, 12, roomy ? L"Rate" : L"", {L"2 Hz", L"5 Hz", L"10 Hz", L"20 Hz"}, g_rateIdx);
    if (r >= 0) {
        g_rateIdx = r;
        g_intervalMs = kRates[r];
    }
    int w = segmented(xr, 12, roomy ? L"Window" : L"", {L"30 s", L"1 min", L"5 min"}, g_windowIdx);
    if (w >= 0) g_windowIdx = w;

    text(x0, 12, F_HEAD, col(pal::text), fit(F_HEAD, h.name.empty() ? h.target : h.name, std::max(40.f, xr - x0)));
    float full = G.W - x0 - 18;
    if (h.state != HostState::Online) {
        float sw = text(x0, 41, F_SMALL, acc(stateColor(h, now), 1.f, 0.2f), fit(F_SMALL, h.status, full));
        if (!sub.empty()) text(x0 + sw + 14, 41, F_SMALL, col(pal::faint), fit(F_SMALL, sub, full - sw - 14));
    } else {
        text(x0, 41, F_SMALL, col(pal::dim), fit(F_SMALL, sub, full));
    }
}

// ------------------------------------------------------ process table ----
static void processTable(Host& h, const R& r, float dt) {
    rfill(r, 12, col(pal::panel));
    rstroke(r, 12, col(pal::border));
    float tw = text(r.x + 16, r.y + 12, F_TITLE, acc(pal::cpu, 1.f, 0.25f), L"PROCESSES");
    text(r.x + 16 + tw + 10, r.y + 12, F_SMALL, col(pal::dim),
         fmt(L"%zu processes  \x00B7  %u threads  \x00B7  %u handles", h.procs.size(), h.nthreads, h.nhandles));

    struct Col { const wchar_t* name; float w; };
    bool showIo = r.w >= 440;
    const Col cols[6] = {{L"Name", 0}, {L"PID", 54}, {L"CPU", 52}, {L"Memory", 74}, {L"GPU", 48}, {L"I/O", showIo ? 80.f : 0.f}};
    float fixed = 0;
    for (int i = 1; i < 6; i++) fixed += cols[i].w;
    float nameW = r.w - 24 - fixed - 8;
    float cx[7];
    cx[0] = r.x + 12;
    cx[1] = cx[0] + nameW;
    for (int i = 1; i < 6; i++) cx[i + 1] = cx[i] + cols[i].w;

    float hy = r.y + 38;
    for (int i = 0; i < 6; i++) {
        if (i && cols[i].w == 0) continue;
        R hc{cx[i], hy, i == 0 ? nameW : cols[i].w, 22};
        bool act = g_sortCol == i;
        std::wstring label = cols[i].name;
        if (act) label += g_sortDesc ? L" \x25BE" : L" \x25B4";
        D2D1_COLOR_F c = act ? col(pal::text) : hover(hc) ? col(pal::text, 0.8f) : col(pal::faint);
        if (i == 0) text(hc.x + 6, hy + 3, F_SMALL, c, label);
        else text(hc.r() - 8, hy + 3, F_SMALL, c, label, 2);
        if (clicked(hc)) {
            if (g_sortCol == i) g_sortDesc = !g_sortDesc;
            else { g_sortCol = i; g_sortDesc = i != 0; }
        }
    }
    fill({r.x + 12, hy + 23, r.w - 24, 1}, col(pal::border));

    if (g_order.host != h.id || g_order.seq != h.procSeq || g_order.col != g_sortCol || g_order.desc != g_sortDesc) {
        g_order.host = h.id; g_order.seq = h.procSeq; g_order.col = g_sortCol; g_order.desc = g_sortDesc;
        g_order.order.resize(h.procs.size());
        for (uint32_t i = 0; i < g_order.order.size(); i++) g_order.order[i] = i;
        auto& p = h.procs;
        int c = g_sortCol;
        bool d = g_sortDesc;
        std::sort(g_order.order.begin(), g_order.order.end(), [&](uint32_t a, uint32_t b) {
            const ProcRow &x = p[d ? b : a], &y = p[d ? a : b];
            switch (c) {
                case 0: { int k = x.lower.compare(y.lower); if (k) return k < 0; break; }
                case 1: break;
                case 2: if (x.cpu != y.cpu) return x.cpu < y.cpu; break;
                case 3: if (x.mem != y.mem) return x.mem < y.mem; break;
                case 4: if (x.gpu != y.gpu) return x.gpu < y.gpu; break;
                case 5: if (x.io != y.io) return x.io < y.io; break;
            }
            return c == 1 ? x.pid < y.pid : p[a].pid < p[b].pid;
        });
    }

    const float rowH = 23;
    R body{r.x + 6, hy + 26, r.w - 12, r.b() - (hy + 26) - 8};
    float maxScroll = std::max(0.f, g_order.order.size() * rowH - body.h);
    if (g_pass == 1) {
        if (hover(body) && in.wheel != 0) g_scrollTarget -= in.wheel / 120.f * rowH * 3;
        g_scrollTarget = std::clamp(g_scrollTarget, 0.f, maxScroll);
        g_scroll += (g_scrollTarget - g_scroll) * (1.f - expf(-dt * 22.f));
        if (fabsf(g_scrollTarget - g_scroll) < 0.3f) g_scroll = g_scrollTarget;
        // The table is painted in the static layer; this pass only needs to
        // walk the rows when there is a click to hit-test.
        if (in.clicks.empty()) return;
    }

    clipPush(body);
    size_t first = static_cast<size_t>(g_scroll / rowH);
    double ram = h.ramTotal ? double(h.ramTotal) : 1.0;
    for (size_t k = first; k < g_order.order.size(); k++) {
        float y = body.y + k * rowH - g_scroll;
        if (y > body.b()) break;
        const ProcRow& p = h.procs[g_order.order[k]];
        R row{body.x, y, body.w, rowH};
        bool hov = hover(row) && hover(body);
        if (hov) rfill({row.x, row.y + 1, row.w, row.h - 2}, 5, col(0x171C28));

        auto heat = [&](int ci, float f, uint32_t color) {
            f = std::clamp(f, 0.f, 1.f);
            if (f < 0.004f) return;
            rfill({cx[ci] + 3, y + 3, cols[ci].w - 6, rowH - 6}, 4, acc(color, 0.025f + 0.20f * f, f * 0.4f));
        };
        heat(2, p.cpu / 50.f, pal::cpu);
        heat(3, float(p.mem / ram) * 4.f, pal::mem);
        heat(4, p.gpu / 60.f, pal::gpu);

        text(cx[0] + 6, y + 3, F_BODY, col(pal::text, hov ? 1.f : 0.92f), fit(F_BODY, p.name, nameW - 14));
        text(cx[2] - 8, y + 3, F_BODY, col(pal::faint), fmt(L"%u", p.pid), 2);
        text(cx[3] - 8, y + 3, F_BODY, col(p.cpu >= 0.05f ? pal::text : pal::faint), fmt(L"%.1f", p.cpu), 2);
        text(cx[4] - 8, y + 3, F_BODY, col(pal::text, 0.9f), bytesStr(double(p.mem)), 2);
        text(cx[5] - 8, y + 3, F_BODY, col(p.gpu >= 0.05f ? pal::text : pal::faint), fmt(L"%.1f", p.gpu), 2);
        if (showIo && p.io >= 1024.f) text(cx[6] - 8, y + 3, F_BODY, col(pal::dim), rateStr(p.io), 2);

        if (hov && clicked(row, 1))
            post(new UiReq{REQ_PROC_MENU, h.id, p.pid, p.name, h.name, h.local});
    }
    clipPop();
    if (maxScroll > 0) {
        float th = std::max(24.f, body.h * body.h / (g_order.order.size() * rowH));
        float ty = body.y + (body.h - th) * (g_scroll / maxScroll);
        rfill({r.r() - 7, ty, 3, th}, 1.5f, col(0xFFFFFF, 0.06f));
    }
}

// ----------------------------------------------------------------- body ----
static void body(Host& h, double now, float dt) {
    R area{SBW + 12, 62, G.W - SBW - 24, G.H - 62 - 12};
    if (area.w < 200 || area.h < 200) return;
    const float gapPx = 10;
    R graphs = area, table{};
    if (area.w >= 1040) {
        float tw = std::clamp(area.w * 0.36f, 450.f, 660.f);
        table = {area.r() - tw, area.y, tw, area.h};
        graphs.w = area.w - tw - gapPx;
    } else {
        float th = std::max(180.f, area.h * 0.36f);
        table = {area.x, area.b() - th, area.w, th};
        graphs.h = area.h - th - gapPx;
    }

    if (!h.haveHello) {
        rfill(graphs, 12, col(pal::panel));
        rstroke(graphs, 12, col(pal::border));
        text(graphs.x + graphs.w * 0.5f, graphs.y + graphs.h * 0.5f - 22, F_MED, col(pal::text),
             h.state == HostState::Offline ? L"Can't reach " + h.target : L"Connecting to " + h.target, 1);
        text(graphs.x + graphs.w * 0.5f, graphs.y + graphs.h * 0.5f + 6, F_SMALL,
             col(h.state == HostState::Offline ? pal::bad : pal::dim), h.status, 1);
        processTable(h, table, dt);
        return;
    }

    Snap& s = snapOf(h, now, 0);
    const proto::Fast& f = s.f;
    double window = kWindows[g_windowIdx];
    double tR = tRightOf(h, now);
    double tL = tR - window;

    const float weights[3] = {1.2f, 1.0f, 0.85f};
    float avail = graphs.h - gapPx * 2, wsum = weights[0] + weights[1] + weights[2];
    R rows[3];
    float y = graphs.y;
    for (int i = 0; i < 3; i++) {
        rows[i] = {graphs.x, y, graphs.w, avail * weights[i] / wsum};
        y += rows[i].h + gapPx;
    }
    auto split = [&](const R& row, int n, int i, const float* flex = nullptr) {
        float total = 0;
        for (int k = 0; k < n; k++) total += flex ? flex[k] : 1.f;
        float w = row.w - gapPx * (n - 1), x = row.x;
        for (int k = 0; k < i; k++) x += w * (flex ? flex[k] : 1.f) / total + gapPx;
        return R{x, row.y, w * (flex ? flex[i] : 1.f) / total, row.h};
    };

    // ---- CPU ----
    {
        const float flex[2] = {1.7f, 1.f};
        R g = panel(split(rows[0], 2, 0, flex), L"CPU", pal::cpu, shortCpu(h.cpuName), fmt(L"%.0f%%", f.cpu),
                    fmt(L"kernel %.0f%%   \x00B7   %u processes   \x00B7   %u threads", f.cpuKernel, h.nproc, h.nthreads));
        drawGrid(g, window, tR);
        GraphStyle k;
        k.color = pal::kernel; k.fillA = 0.07f; k.lineW = 1.f; k.glow = false; k.boost = 0.2f;
        GraphStyle c;
        c.color = pal::cpu;
        drawSeries(gkey(h, 1), h, h.cpu, g, 100, window, tR, c);
        drawSeries(gkey(h, 2), h, h.cpuKernel, g, 100, window, tR, k);
        uint64_t idx; float x;
        if (graphProbe(h, g, window, tR, idx, x))
            tooltip(g, x, {{pal::dim, fmt(L"%.1f s ago", tR - h.timeAt(idx))},
                           {pal::cpu, fmt(L"CPU %.1f%%", h.cpu.at(idx))},
                           {pal::kernel, fmt(L"Kernel %.1f%%", h.cpuKernel.at(idx))}});

        float peak = 0;
        for (float v : f.cores) peak = std::max(peak, v);
        R hm = panel(split(rows[0], 2, 1, flex), L"LOGICAL PROCESSORS", pal::cpu, L"", L"",
                     fmt(L"%u cores   \x00B7   %u threads   \x00B7   busiest %.0f%%", h.cores, h.logical, peak));
        drawHeat(h, hm, window, tR);
        if (hover(hm) && h.logical) {
            uint32_t core = std::min(h.logical - 1, static_cast<uint32_t>((in.my - hm.y) / hm.h * h.logical));
            uint64_t idx2; float x2;
            if (graphProbe(h, hm, window, tR, idx2, x2) && h.coreHist.size() == CAP * h.logical)
                tooltip(hm, x2, {{pal::dim, fmt(L"%.1f s ago", tR - h.timeAt(idx2))},
                                 {pal::cpu, fmt(L"CPU %u   %.0f%%", core,
                                               h.coreHist[(idx2 & (CAP - 1)) * h.logical + core] / 2.55f)}});
        }
    }

    // ---- memory + GPUs ----
    {
        int ng = static_cast<int>(std::min<size_t>(h.gpus.size(), 3));
        int n = 1 + ng;
        double used = double(f.memTotal - f.memAvail);
        R g = panel(split(rows[1], n, 0), L"MEMORY", pal::mem,
                    bytesStr(used) + L" / " + bytesStr(double(f.memTotal)),
                    f.memTotal ? fmt(L"%.0f%%", used / double(f.memTotal) * 100.0) : L"",
                    L"committed " + bytesStr(double(f.commitUsed)) + L" / " + bytesStr(double(f.commitLimit)) +
                        L"   \x00B7   cached " + bytesStr(double(f.cached)));
        drawGrid(g, window, tR);
        GraphStyle m;
        m.color = pal::mem;
        drawSeries(gkey(h, 3), h, h.mem, g, 100, window, tR, m);
        uint64_t idx; float x;
        if (graphProbe(h, g, window, tR, idx, x))
            tooltip(g, x, {{pal::dim, fmt(L"%.1f s ago", tR - h.timeAt(idx))},
                           {pal::mem, fmt(L"In use %.1f%%", h.mem.at(idx))}});

        for (int gi = 0; gi < ng; gi++) {
            const GpuDesc& gd = h.gpus[gi];
            proto::GpuSample gs;
            if (gi < static_cast<int>(f.gpus.size())) gs = f.gpus[gi];
            std::wstring stats = L"VRAM " + bytesStr(double(gs.dedicatedUsed)) + L" / " + bytesStr(double(gd.dedicatedTotal));
            if (gs.temp > 0) stats += fmt(L"   \x00B7   %.0f \x00B0" L"C", gs.temp);
            R pr = split(rows[1], n, 1 + gi);
            std::wstring big = fmt(L"%.0f%%", gs.util);
            R gg = panel(pr, ng > 1 ? fmt(L"GPU %d", gi) : L"GPU", pal::gpu, shortGpu(gd.name), big, stats);

            // One line per kind of work the GPU is doing. A kind is shown once
            // it has been busy at some point in the visible window; 3D always is.
            const Series* work = h.gpuWork.size() == h.gpus.size() * GW_COUNT ? &h.gpuWork[gi * GW_COUNT] : nullptr;
            bool active[GW_COUNT] = {};
            float nowPct[GW_COUNT] = {};
            for (size_t e = 0; e < gs.engines.size() && e < gd.engineWork.size(); e++)
                nowPct[gd.engineWork[e]] = std::max(nowPct[gd.engineWork[e]], gs.engines[e]);
            for (int k = 0; k < GW_COUNT; k++)
                active[k] = k == GW_3D || (work && seriesMax(h, work[k], tL) >= 0.5f);

            drawGrid(gg, window, tR);
            if (work) {
                for (int k = 0; k < GW_COUNT; k++) {
                    if (!active[k]) continue;
                    GraphStyle st;
                    st.color = kGpuWork[k].color;
                    if (k != GW_3D) { st.fillA = 0.05f; st.lineW = 1.5f; st.glow = false; st.boost = 0.7f; }
                    drawSeries(gkey(h, 64 + gi * 8 + k), h, work[k], gg, 100, window, tR, st);
                }
            }
            GraphStyle v;
            v.color = pal::vram; v.fillA = 0; v.lineW = 1.2f; v.glow = false; v.boost = 0.4f;
            drawSeries(gkey(h, 32 + gi), h, h.gpuMem[gi], gg, 100, window, tR, v);

            // Legend in the graph's top-left corner, over the lines, wrapping if needed.
            {
                Dyn dyn;
                float lx = gg.x + 4, ly = gg.y + 3;
                auto chip = [&](uint32_t color, const std::wstring& label) {
                    float w = 22 + textW(F_SMALL, label);
                    if (lx + w > gg.r() - 2 && lx > gg.x + 4) { lx = gg.x + 4; ly += 19; }
                    if (ly + 17 > gg.b()) return;
                    rfill({lx, ly, w, 17}, 5, col(pal::panel, 0.78f));
                    rfill({lx + 6, ly + 5, 7, 7}, 2, acc(color, 1.f, 0.3f));
                    text(lx + 17, ly, F_SMALL, col(pal::dim), label);
                    lx += w + 4;
                };
                for (int k = 0; k < GW_COUNT; k++)
                    if (active[k]) chip(kGpuWork[k].color, std::wstring(kGpuWork[k].name) + fmt(L" %.0f%%", nowPct[k]));
                if (gd.dedicatedTotal)
                    chip(pal::vram, fmt(L"VRAM %.0f%%", double(gs.dedicatedUsed) / double(gd.dedicatedTotal) * 100.0));
            }

            if (graphProbe(h, gg, window, tR, idx, x)) {
                std::vector<TipLine> tip = {{pal::dim, fmt(L"%.1f s ago", tR - h.timeAt(idx))}};
                if (work)
                    for (int k = 0; k < GW_COUNT; k++)
                        if (active[k]) tip.push_back({kGpuWork[k].color, fmt(L"%s %.1f%%", kGpuWork[k].name, work[k].at(idx))});
                tip.push_back({pal::vram, fmt(L"VRAM %.1f%%", h.gpuMem[gi].at(idx))});
                if (h.gpuTemp[gi].at(idx) > 0) tip.push_back({pal::dim, fmt(L"%.0f \x00B0" L"C", h.gpuTemp[gi].at(idx))});
                tooltip(gg, x, tip);
            }
        }
    }

    // ---- disk + network ----
    {
        float rd = 0, wr = 0, busiest = 0;
        int busyIdx = -1;
        for (int i = 0; i < static_cast<int>(f.disks.size()); i++) {
            rd += f.disks[i].readBps;
            wr += f.disks[i].writeBps;
            if (f.disks[i].active > busiest) { busiest = f.disks[i].active; busyIdx = i; }
        }
        std::wstring stats = L"read " + rateStr(rd) + L"   \x00B7   write " + rateStr(wr);
        if (busyIdx >= 0 && busiest >= 1.f) stats += fmt(L"   \x00B7   Disk %d %.0f%% active", busyIdx, busiest);
        std::wstring sub;
        for (size_t i = 0; i < h.vols.size() && i < 4; i++)
            sub += (i ? L"   " : L"") + h.vols[i].name + L" " + bytesStr(double(h.vols[i].free)) + L" free";
        R g = panel(split(rows[2], 2, 0), fmt(L"DISK%s", h.disks.size() > 1 ? fmt(L"S  \x00D7%zu", h.disks.size()).c_str() : L""),
                    pal::diskR, sub, rateStr(rd + wr), stats, F_MED);
        float vmax = niceBytes(std::max(seriesMax(h, h.diskR, tL), seriesMax(h, h.diskW, tL)), 1048576.f);
        drawGrid(g, window, tR);
        GraphStyle a;
        a.color = pal::diskR; a.fillA = 0.07f;
        GraphStyle b;
        b.color = pal::diskW; b.fillA = 0.07f;
        drawSeries(gkey(h, 6), h, h.diskR, g, vmax, window, tR, a);
        drawSeries(gkey(h, 7), h, h.diskW, g, vmax, window, tR, b);
        { Dyn dyn; text(g.x + 4, g.y + 2, F_SMALL, col(pal::faint), rateStr(vmax)); }
        uint64_t idx; float x;
        if (graphProbe(h, g, window, tR, idx, x))
            tooltip(g, x, {{pal::dim, fmt(L"%.1f s ago", tR - h.timeAt(idx))},
                           {pal::diskR, L"Read " + rateStr(h.diskR.at(idx))},
                           {pal::diskW, L"Write " + rateStr(h.diskW.at(idx))}});

        R n = panel(split(rows[2], 2, 1), L"NETWORK", pal::netRx, L"physical adapters",
                    L"\x2193 " + rateStr(f.netRx) + L"   \x2191 " + rateStr(f.netTx), L"receive   \x00B7   send", F_MED);
        float nmax = niceBytes(std::max(seriesMax(h, h.netRx, tL), seriesMax(h, h.netTx, tL)), 102400.f);
        drawGrid(n, window, tR);
        GraphStyle rx;
        rx.color = pal::netRx; rx.fillA = 0.07f;
        GraphStyle tx;
        tx.color = pal::netTx; tx.fillA = 0.07f;
        drawSeries(gkey(h, 4), h, h.netRx, n, nmax, window, tR, rx);
        drawSeries(gkey(h, 5), h, h.netTx, n, nmax, window, tR, tx);
        { Dyn dyn; text(n.x + 4, n.y + 2, F_SMALL, col(pal::faint), rateStr(nmax)); }
        if (graphProbe(h, n, window, tR, idx, x))
            tooltip(n, x, {{pal::dim, fmt(L"%.1f s ago", tR - h.timeAt(idx))},
                           {pal::netRx, L"\x2193 " + rateStr(h.netRx.at(idx))},
                           {pal::netTx, L"\x2191 " + rateStr(h.netTx.at(idx))}});
    }

    processTable(h, table, dt);
}

// ---------------------------------------------------------------- frame ----
static void drawFrame(double now, float dt) {
    {
        std::lock_guard<std::mutex> lk(g_inMu);
        in.mx = g_in.mx / G.scale;
        in.my = g_in.my / G.scale;
        in.wheel = g_in.wheel;
        in.clicks = std::move(g_in.clicks);
        in.keys = std::move(g_in.keys);
        in.chars = std::move(g_in.chars);
        g_in.clicks.clear();
        g_in.keys.clear();
        g_in.chars.clear();
        g_in.wheel = 0;
    }
    for (auto& c : in.clicks) { c.x /= G.scale; c.y /= G.scale; }

    std::lock_guard<std::mutex> lk(g_mu);
    int req = g_selReq.exchange(-1);
    if (req >= 0) g_sel = req;
    Host* sel = nullptr;
    int selIdx = 0;
    for (size_t i = 0; i < g_hosts.size(); i++)
        if (g_hosts[i]->id == g_sel) { sel = g_hosts[i].get(); selIdx = static_cast<int>(i); }
    if (!sel && !g_hosts.empty()) { sel = g_hosts[0].get(); g_sel = sel->id; }
    if (int id = g_askRemove.exchange(0))
        for (auto& h : g_hosts)
            if (h->id == id && !h->local) openRemove(*h);
    const bool modalOpen = g_modal.kind != M_NONE;   // as of the start of this frame, for both passes
    for (int k : in.keys) {
        int n = static_cast<int>(g_hosts.size());
        if (!n || modalOpen) break;   // while a dialog is open the keyboard belongs to it
        if (k == VK_DELETE) {
            if (sel && !sel->local) openRemove(*sel);
            continue;
        }
        if (k == VK_DOWN || k == VK_TAB) selIdx = (selIdx + 1) % n;
        else if (k == VK_UP) selIdx = (selIdx + n - 1) % n;
        else if (k == VK_F3) { g_showStats = !g_showStats; continue; }
        else continue;
        sel = g_hosts[selIdx].get();
        g_sel = sel->id;
        g_scroll = g_scrollTarget = 0;
    }

    // Anything the static layer shows goes into this signature; when it
    // changes, the layer is repainted.
    uint64_t sig = 1469598103934665603ull;
    auto mix = [&](uint64_t v) { sig = (sig ^ v) * 1099511628211ull; };
    mix(g_hosts.size()); mix(g_sel); mix(G.theme); mix(G.pw); mix(G.ph); mix(g_windowIdx); mix(g_rateIdx);
    mix(g_sortCol); mix(g_sortDesc); mix(g_showStats); mix(static_cast<uint64_t>(now * 4.0));
    mix(g_modal.kind);
    uint32_t scrollBits;
    memcpy(&scrollBits, &g_scroll, 4);
    mix(scrollBits);
    for (auto& h : g_hosts) {
        mix(h->id); mix(static_cast<uint64_t>(h->state)); mix(h->procSeq); mix(h->epoch); mix(h->haveHello);
        mix(h->n > 0); mix(now - h->lastArrival > 3.0);
        for (wchar_t ch : h->status) mix(ch);
    }
    static uint64_t lastSig = 0;
    if (sig != lastSig) { lastSig = sig; g_dirty = std::max(g_dirty, 1); }
    bool moved = in.mx != g_lastMx || in.my != g_lastMy;
    g_lastMx = in.mx; g_lastMy = in.my;
    // Input can change state during the dynamic pass, after the static layer
    // was painted, so repaint on the following frame as well.
    if (moved || !in.clicks.empty() || !in.keys.empty() || !in.chars.empty() || in.wheel != 0) g_dirty = 2;

    auto ui = [&] {
        g_block = modalOpen;
        sidebar(now, dt);
        if (sel) {
            header(*sel, now);
            body(*sel, now, dt);
        }
        g_block = false;
        if (modalOpen) modal(now);
    };
    double tp = nowSec();
    if (g_dirty > 0) {
        g_dirty--;
        g_pass = 0;
        G.dc->SetTarget(G.layer.Get());
        G.dc->Clear(col(pal::bg));
        ui();
        G.dc->SetTarget(G.scene.Get());
        prof(0, tp);
    }
    g_pass = 1;
    G.dc->DrawImage(G.layer.Get(), D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, D2D1_COMPOSITE_MODE_SOURCE_COPY);
    ui();
    prof(1, tp);
    g_prof[2] += (g_buildAcc * 1000.0 - g_prof[2]) * 0.05;
    g_prof[3] += (g_buildCount - g_prof[3]) * 0.05;
    g_buildAcc = 0;
    g_buildCount = 0;

    if (G.frame % 600 == 0) {
        for (auto it = g_graphs.begin(); it != g_graphs.end();)
            it = (G.frame - it->second.used > 600) ? g_graphs.erase(it) : std::next(it);
        if (g_text.size() > 2500)
            for (auto it = g_text.begin(); it != g_text.end();)
                it = (G.frame - it->second.used > 600) ? g_text.erase(it) : std::next(it);
    }
}

// Optional self-check (FARSIGHT_PROBE=<file>): after a few seconds, read the
// back buffer and record the brightest and most negative channel values, to
// confirm HDR / wide-gamut values really reach the swap chain.
static void probe(const wchar_t* path) {
    ComPtr<ID3D11Texture2D> back, staging;
    if (FAILED(G.sc->GetBuffer(0, IID_PPV_ARGS(&back)))) return;
    D3D11_TEXTURE2D_DESC d{};
    back->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    if (FAILED(G.d3d->CreateTexture2D(&d, nullptr, &staging))) return;
    G.d3dCtx->CopyResource(staging.Get(), back.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(G.d3dCtx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
    auto half2f = [](uint16_t hv) {
        int e = (hv >> 10) & 31, mnt = hv & 1023;
        float v = e == 0 ? ldexpf(float(mnt), -24) : ldexpf(float(mnt + 1024), e - 25);
        return (hv & 0x8000) ? -v : v;
    };
    // FARSIGHT_SHOT=<file.bmp>: what this frame looks like with SDR white as
    // 100% (HDR highlights clip), encoded as ordinary sRGB.
    wchar_t shot[MAX_PATH] = L"";
    if (GetEnvironmentVariableW(L"FARSIGHT_SHOT", shot, MAX_PATH)) {
        std::vector<uint8_t> px(size_t(d.Width) * d.Height * 4);
        for (UINT y = 0; y < d.Height; y++) {
            const uint16_t* p = reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(m.pData) + y * m.RowPitch);
            uint8_t* o = &px[size_t(d.Height - 1 - y) * d.Width * 4];
            for (UINT x = 0; x < d.Width; x++) {
                for (int c = 0; c < 3; c++) {
                    float v = std::clamp(half2f(p[x * 4 + c]) / g_sdr, 0.f, 1.f);
                    v = v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1 / 2.4f) - 0.055f;
                    o[x * 4 + (2 - c)] = static_cast<uint8_t>(v * 255.f + 0.5f);
                }
                o[x * 4 + 3] = 255;
            }
        }
        BITMAPFILEHEADER fh{};
        BITMAPINFOHEADER ih{};
        fh.bfType = 0x4D42;
        fh.bfOffBits = sizeof(fh) + sizeof(ih);
        fh.bfSize = fh.bfOffBits + static_cast<DWORD>(px.size());
        ih.biSize = sizeof(ih);
        ih.biWidth = d.Width;
        ih.biHeight = d.Height;
        ih.biPlanes = 1;
        ih.biBitCount = 32;
        HANDLE bf = CreateFileW(shot, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (bf != INVALID_HANDLE_VALUE) {
            DWORD wr;
            WriteFile(bf, &fh, sizeof(fh), &wr, nullptr);
            WriteFile(bf, &ih, sizeof(ih), &wr, nullptr);
            WriteFile(bf, px.data(), static_cast<DWORD>(px.size()), &wr, nullptr);
            CloseHandle(bf);
        }
    }
    float mx = 0, mn = 0;
    for (UINT y = 0; y < d.Height; y += 2) {
        const uint16_t* p = reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(m.pData) + y * m.RowPitch);
        for (UINT x = 0; x < d.Width; x += 2)
            for (int c = 0; c < 3; c++) {
                float v = half2f(p[x * 4 + c]);
                mx = std::max(mx, v);
                mn = std::min(mn, v);
            }
    }
    G.d3dCtx->Unmap(staging.Get(), 0);
    std::string out;
    char line[512];
    snprintf(line, sizeof(line),
             "hdr=%d maxNits=%.0f sdrNits=%.0f sdrScale=%.3f boostMax=%.3f wide=%.2f\r\n"
             "backbuffer %ux%u maxChannel=%.3f (%.0f nits) minChannel=%.3f\r\nframeMs=%.3f fps=%.1f\r\n"
             "ms: staticPass=%.2f dynamicPass=%.2f (of which graph rebuilds %.2f ms, %.2f builds/frame) composite=%.2f end=%.2f texts=%zu graphs=%zu\r\n",
             G.hdr ? 1 : 0, G.maxNits, G.sdrNits, g_sdr, g_boostMax, g_wide, d.Width, d.Height, mx, mx * 80.f, mn,
             g_frameMs, g_fps, g_prof[0], g_prof[1], g_prof[2], g_prof[3], g_prof[4], g_prof[5], g_text.size(),
             g_graphs.size());
    out = line;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (auto& h : g_hosts) {
            snprintf(line, sizeof(line), "host %s cpu=%.0f%% state=%d samples=%llu interval=%.3f procs=%zu gpus=%zu status=%s\r\n",
                     narrow(h->name).c_str(), h->last.cpu, int(h->state), static_cast<unsigned long long>(h->n), h->interval,
                     h->procs.size(), h->gpus.size(), narrow(h->status).c_str());
            out += line;
        }
    }
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD wr;
        WriteFile(f, out.data(), static_cast<DWORD>(out.size()), &wr, nullptr);
        CloseHandle(f);
    }
}

static void renderThread() {
    SetThreadDescription(GetCurrentThread(), L"render");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    if (!createDevice()) {
        MessageBoxW(g_hwnd, L"Could not initialise Direct3D / Direct2D.", L"Farsight", MB_ICONERROR);
        PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
        return;
    }
    wchar_t lvl[8] = L"";
    if (GetEnvironmentVariableW(L"FARSIGHT_HDR_LEVEL", lvl, 8)) g_hdrLevel = std::clamp(_wtoi(lvl), 0, 3);
    if (GetEnvironmentVariableW(L"FARSIGHT_WINDOW", lvl, 8)) g_windowIdx = std::clamp(_wtoi(lvl), 0, 2);
    if (GetEnvironmentVariableW(L"FARSIGHT_RATE", lvl, 8)) {
        g_rateIdx = std::clamp(_wtoi(lvl), 0, 3);
        g_intervalMs = kRates[g_rateIdx];
    }
    wchar_t probePath[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"FARSIGHT_PROBE", probePath, MAX_PATH);
    double probeAt = 6.0;
    if (GetEnvironmentVariableW(L"FARSIGHT_PROBE_AT", lvl, 8)) probeAt = std::max(1, _wtoi(lvl));
    double start = nowSec(), last = start, fpsT = start;
    int fpsN = 0;
    bool probed = false;
    while (!g_quit) {
        if (IsIconic(g_hwnd)) { Sleep(50); continue; }
        resizeIfNeeded();
        if (g_checkHdr.exchange(false)) detectHdr();
        if (!G.target || !G.scene) { Sleep(16); continue; }

        double now = nowSec();
        float dt = static_cast<float>(std::clamp(now - last, 0.0, 0.1));
        last = now;
        G.frame++;
        G.dc->SetTarget(G.scene.Get());
        G.dc->BeginDraw();
        drawFrame(now, dt);
        // Composite: scene (1.0 = SDR white) -> scRGB back buffer (1.0 = 80 nits).
        G.dc->SetTarget(G.target.Get());
        G.dc->SetTransform(D2D1::Matrix3x2F::Identity());
        static ID2D1Bitmap1* boundScene = nullptr;
        static float boundScale = 0;
        if (boundScene != G.scene.Get() || boundScale != g_sdr) {
            boundScene = G.scene.Get();
            boundScale = g_sdr;
            G.toDisplay->SetInput(0, G.scene.Get());
            G.toDisplay->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX,
                                  D2D1::Matrix5x4F(g_sdr, 0, 0, 0, 0, g_sdr, 0, 0, 0, 0, g_sdr, 0, 0, 0, 0, 1, 0, 0, 0, 0));
        }
        double tp = nowSec();
        G.dc->DrawImage(G.toDisplay.Get(), D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, D2D1_COMPOSITE_MODE_SOURCE_COPY);
        prof(4, tp);
        HRESULT hr = G.dc->EndDraw();
        prof(5, tp);
        double drawn = nowSec();
        g_frameMs += ((drawn - now) * 1000.0 - g_frameMs) * 0.05;
        if (++fpsN, drawn - fpsT >= 0.5) { g_fps = fpsN / (drawn - fpsT); fpsN = 0; fpsT = drawn; }

        if (probePath[0] && !probed && now - start > probeAt) {
            probed = true;
            probe(probePath);
        }
        if (int shot = g_shotReq.exchange(0); shot && probePath[0]) {
            // Numbered frame on request: <probe>.<n> and <probe>.<n>.bmp
            std::wstring base = std::wstring(probePath) + L"." + std::to_wstring(shot);
            SetEnvironmentVariableW(L"FARSIGHT_SHOT", (base + L".bmp").c_str());
            probe(base.c_str());
        }
        if (SUCCEEDED(hr)) hr = G.sc->Present(1, 0);
        if (hr == DXGI_STATUS_OCCLUDED) Sleep(100);
        if (hr == D2DERR_RECREATE_TARGET || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
            g_graphs.clear();
            g_heat.bmp.Reset();
            G.target.Reset(); G.scene.Reset(); G.layer.Reset(); G.toDisplay.Reset(); G.brush.Reset(); G.dc.Reset(); G.dev.Reset(); G.sc.Reset(); G.d3dCtx.Reset(); G.d3d.Reset();
            Sleep(200);
            if (!createDevice()) { Sleep(1000); }
            G.theme++;
        }
    }
    g_graphs.clear();
    g_text.clear();
    g_heat.bmp.Reset();
}

// ---------------------------------------------------------- settings ----
static std::wstring settingsFile() {
    std::wstring f = hostsFile();
    return f.substr(0, f.find_last_of(L"\\/") + 1) + L"settings.ini";
}

static void loadSettings(WINDOWPLACEMENT& wp, bool& havePlacement) {
    std::wstring f = settingsFile();
    auto get = [&](const wchar_t* key, int def) { return static_cast<int>(GetPrivateProfileIntW(L"view", key, def, f.c_str())); };
    g_windowIdx = std::clamp(get(L"window", g_windowIdx), 0, 2);
    g_rateIdx = std::clamp(get(L"rate", g_rateIdx), 0, 3);
    g_hdrLevel = std::clamp(get(L"hdr", g_hdrLevel), 0, 3);
    g_sortCol = std::clamp(get(L"sortColumn", g_sortCol), 0, 5);
    g_sortDesc = get(L"sortDescending", g_sortDesc ? 1 : 0) != 0;
    g_intervalMs = kRates[g_rateIdx];
    RECT r{get(L"left", 0), get(L"top", 0), get(L"right", 0), get(L"bottom", 0)};
    havePlacement = r.right - r.left >= 400 && r.bottom - r.top >= 300;
    if (havePlacement) {
        wp.length = sizeof(wp);
        wp.rcNormalPosition = r;
        wp.showCmd = get(L"maximized", 0) ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
    }
}

static void saveSettings(const WINDOWPLACEMENT& wp) {
    std::wstring f = settingsFile();
    auto put = [&](const wchar_t* key, int v) { WritePrivateProfileStringW(L"view", key, std::to_wstring(v).c_str(), f.c_str()); };
    put(L"window", g_windowIdx);
    put(L"rate", g_rateIdx);
    put(L"hdr", g_hdrLevel);
    put(L"sortColumn", g_sortCol);
    put(L"sortDescending", g_sortDesc ? 1 : 0);
    if (wp.length) {
        put(L"left", wp.rcNormalPosition.left);
        put(L"top", wp.rcNormalPosition.top);
        put(L"right", wp.rcNormalPosition.right);
        put(L"bottom", wp.rcNormalPosition.bottom);
        put(L"maximized", wp.showCmd == SW_SHOWMAXIMIZED ? 1 : 0);
    }
}

// ------------------------------------------------- onboarding helpers ----
static DWORD runHidden(const std::wstring& cmd, DWORD timeoutMs) {
    Child c;
    if (!spawn(cmd, c, nullptr)) return ~0u;
    CloseHandle(c.in);
    if (WaitForSingleObject(c.proc, timeoutMs) != WAIT_OBJECT_0) TerminateProcess(c.proc, 1);
    DWORD code = 1;
    GetExitCodeProcess(c.proc, &code);
    CloseHandle(c.out);
    CloseHandle(c.err);
    CloseHandle(c.proc);
    return code;
}

// This PC's SSH public key, creating a key pair first if there is none and the user agrees.
static std::wstring publicKey(HWND owner) {
    wchar_t home[MAX_PATH];
    if (!GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH)) return {};
    std::wstring dir = std::wstring(home) + L"\\.ssh";
    auto read = [&](const wchar_t* name) {
        std::string text;
        if (!readText(dir + L"\\" + name, text)) return std::wstring();
        size_t e = text.find_first_of("\r\n");
        if (e != std::string::npos) text.resize(e);
        return widen(text);
    };
    for (auto name : {L"id_ed25519.pub", L"id_ecdsa.pub", L"id_rsa.pub"}) {
        std::wstring k = read(name);
        if (k.rfind(L"ssh-", 0) == 0 || k.rfind(L"ecdsa-", 0) == 0) return k;
    }
    if (MessageBoxW(owner,
                    L"This PC has no SSH key yet. Farsight uses one to sign in to the machines it watches, "
                    L"so you are never asked for a password.\n\nCreate a key now? It is stored in your .ssh folder.",
                    L"Farsight", MB_YESNO | MB_ICONQUESTION) != IDYES)
        return {};
    CreateDirectoryW(dir.c_str(), nullptr);
    DWORD code = runHidden(L"ssh-keygen.exe -q -t ed25519 -N \"\" -f \"" + dir + L"\\id_ed25519\"", 30000);
    std::wstring k = read(L"id_ed25519.pub");
    if (code != 0 || k.empty())
        MessageBoxW(owner, L"Could not create a key with ssh-keygen. Is the Windows OpenSSH client installed?",
                    L"Farsight", MB_ICONERROR);
    return k;
}

// One line of PowerShell for an elevated prompt on the machine to be watched:
// turn on the built-in OpenSSH server and authorise this PC's key.
static std::wstring setupCommand(const std::wstring& key) {
    return L"$k=" + psQuote(key) +
           L"; if(-not (Get-Service sshd -ErrorAction SilentlyContinue)){Add-WindowsCapability -Online -Name "
           L"OpenSSH.Server~~~~0.0.1.0 | Out-Null}; Set-Service sshd -StartupType Automatic; Start-Service sshd; "
           L"$f=\"$env:ProgramData\\ssh\\administrators_authorized_keys\"; "
           L"if(-not ((Test-Path $f) -and (Select-String -Path $f -SimpleMatch $k -Quiet))){Add-Content -Path $f "
           L"-Value $k -Encoding ascii}; icacls $f /inheritance:r /grant '*S-1-5-32-544:F' '*S-1-5-18:F' | Out-Null; "
           L"if(-not (Get-NetFirewallRule -Name 'OpenSSH-Server-In-TCP' -ErrorAction SilentlyContinue)){"
           L"New-NetFirewallRule -Name 'OpenSSH-Server-In-TCP' -DisplayName 'OpenSSH Server (sshd)' -Direction Inbound "
           L"-Protocol TCP -LocalPort 22 -Action Allow -Profile Private,Domain | Out-Null}; "
           L"\"Done. In Farsight, add this machine as: $env:USERNAME@$env:COMPUTERNAME\"";
}

static bool setClipboard(HWND owner, const std::wstring& text) {
    if (!OpenClipboard(owner)) return false;
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
    bool ok = false;
    if (g) {
        memcpy(GlobalLock(g), text.c_str(), bytes);
        GlobalUnlock(g);
        ok = SetClipboardData(CF_UNICODETEXT, g) != nullptr;
        if (!ok) GlobalFree(g);
    }
    CloseClipboard();
    return ok;
}

// The WinRM equivalent, for a machine where SSH is not wanted: turn on
// PowerShell remoting and let local administrator accounts use it remotely.
static std::wstring winrmSetupCommand() {
    return L"Enable-PSRemoting -SkipNetworkProfileCheck -Force | Out-Null; "
           L"Set-ItemProperty 'HKLM:\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System' "
           L"-Name LocalAccountTokenFilterPolicy -Value 1 -Type DWord; "
           L"\"Done. In Farsight, add this machine as: winrm:$env:COMPUTERNAME\"";
}

static void copyWinRmSetupCommand(HWND owner) {
    if (!setClipboard(owner, winrmSetupCommand())) {
        MessageBoxW(owner, L"Could not put the command on the clipboard.", L"Farsight", MB_ICONERROR);
        return;
    }
    MessageBoxW(owner,
                L"The WinRM setup command is on the clipboard.\n\n"
                L"On the PC you want to watch, open PowerShell as administrator, paste, press Enter.\n\n"
                L"It turns on PowerShell remoting (WinRM) and allows local administrator accounts to use it "
                L"from the network. Afterwards, back here: right-click the machine, Trust for WinRM, and if "
                L"your account there differs from this PC's, Sign in for WinRM.\n\n"
                L"SSH is the better choice where you can use it: it needs no password and no change on this PC.",
                L"Farsight", MB_ICONINFORMATION);
}

// On a PC that is not in a domain, Windows refuses to send WinRM sign-ins to a
// machine unless it is listed in TrustedHosts, a per-computer administrator
// setting. This adds one name, through an elevated PowerShell the user approves.
static bool trustForWinRm(HWND owner, const std::wstring& computer) {
    std::wstring q = L"Allow this PC to use WinRM with " + computer +
                     L"?\n\nThis adds \"" + computer +
                     L"\" to this computer's WinRM TrustedHosts list. Windows will ask for administrator "
                     L"approval. Only do this for machines on a network you trust: WinRM over plain HTTP "
                     L"does not verify that the machine is the one it claims to be.";
    if (MessageBoxW(owner, q.c_str(), L"Farsight", MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return false;
    std::wstring args =
        L"-NoProfile -ExecutionPolicy Bypass -Command \"Start-Service WinRM; "
        L"$c=(Get-Item WSMan:\\localhost\\Client\\TrustedHosts).Value; "
        L"if($c -ne '*' -and (($c -split ',') -notcontains '" + computer +
        L"')){Set-Item WSMan:\\localhost\\Client\\TrustedHosts -Value '" + computer + L"' -Concatenate -Force}\"";
    SHELLEXECUTEINFOW sei{sizeof(sei)};
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.hwnd = owner;
    sei.lpVerb = L"runas";
    sei.lpFile = L"powershell.exe";
    sei.lpParameters = args.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei) || !sei.hProcess) return false;   // declined at the UAC prompt
    WaitForSingleObject(sei.hProcess, 30000);
    DWORD code = 1;
    GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    if (code != 0)
        MessageBoxW(owner, L"The TrustedHosts list could not be changed.", L"Farsight", MB_ICONERROR);
    return code == 0;
}

static void copySetupCommand(HWND owner) {
    std::wstring key = publicKey(owner);
    if (key.empty()) return;
    if (!setClipboard(owner, setupCommand(key))) {
        MessageBoxW(owner, L"Could not put the command on the clipboard.", L"Farsight", MB_ICONERROR);
        return;
    }
    MessageBoxW(owner,
                L"The setup command is on the clipboard.\n\n"
                L"On the PC you want to watch:\n"
                L"  1.  Open PowerShell as administrator (Win+X, then Terminal (Admin)).\n"
                L"  2.  Paste, press Enter.\n"
                L"  3.  It prints the name to add here, for example  sam@OFFICE-PC.\n\n"
                L"It turns on Windows' built-in OpenSSH server and lets this PC sign in with its key. "
                L"Nothing else is installed, and it can be undone by stopping the sshd service.",
                L"Farsight", MB_ICONINFORMATION);
}

// DPAPI-protect a secret for the current Windows account, as lowercase hex.
// PowerShell's ConvertTo-SecureString reads exactly this form.
static std::wstring protectToHex(const wchar_t* secret) {
    DATA_BLOB in{static_cast<DWORD>(wcslen(secret) * sizeof(wchar_t)),
                 reinterpret_cast<BYTE*>(const_cast<wchar_t*>(secret))};
    DATA_BLOB out{};
    if (!CryptProtectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return {};
    std::wstring hex;
    hex.reserve(out.cbData * 2);
    for (DWORD i = 0; i < out.cbData; i++) {
        hex += L"0123456789abcdef"[out.pbData[i] >> 4];
        hex += L"0123456789abcdef"[out.pbData[i] & 15];
    }
    LocalFree(out.pbData);
    return hex;
}

static bool writeUtf16(const std::wstring& path, const std::wstring& text) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    const wchar_t bom = 0xFEFF;
    DWORD wr = 0;
    WriteFile(f, &bom, sizeof(bom), &wr, nullptr);
    BOOL ok = WriteFile(f, text.data(), static_cast<DWORD>(text.size() * sizeof(wchar_t)), &wr, nullptr);
    CloseHandle(f);
    return ok != FALSE;
}

// Ask for the account to use on a machine with the standard Windows credential
// dialog and keep it, DPAPI-protected, for the WinRM script. The password is
// only ever held here long enough to protect it.
static bool signInForWinRm(HWND owner, const std::wstring& computer) {
    std::wstring msg = L"Account to use on " + computer +
                       L".\nLocal account: " + computer + L"\\name.   Microsoft account: the e-mail address.";
    CREDUI_INFOW ui{sizeof(ui)};
    ui.hwndParent = owner;
    ui.pszCaptionText = L"Farsight \x2013 WinRM sign-in";
    ui.pszMessageText = msg.c_str();
    ULONG package = 0, size = 0;
    void* blob = nullptr;
    BOOL save = FALSE;
    if (CredUIPromptForWindowsCredentialsW(&ui, 0, &package, nullptr, 0, &blob, &size, &save, CREDUIWIN_GENERIC) !=
        ERROR_SUCCESS)
        return false;
    wchar_t user[CREDUI_MAX_USERNAME_LENGTH + 1] = L"", domain[CREDUI_MAX_DOMAIN_TARGET_LENGTH + 1] = L"",
            pass[CREDUI_MAX_PASSWORD_LENGTH + 1] = L"";
    DWORD nu = ARRAYSIZE(user), nd = ARRAYSIZE(domain), np = ARRAYSIZE(pass);
    BOOL ok = CredUnPackAuthenticationBufferW(0, blob, size, user, &nu, domain, &nd, pass, &np);
    SecureZeroMemory(blob, size);
    CoTaskMemFree(blob);
    std::wstring hex = ok ? protectToHex(pass) : std::wstring();
    SecureZeroMemory(pass, sizeof(pass));
    if (hex.empty() || !user[0]) {
        MessageBoxW(owner, L"That sign-in could not be saved.", L"Farsight", MB_ICONERROR);
        return false;
    }
    std::wstring name = user;
    if (name.find(L'\\') == std::wstring::npos && name.find(L'@') == std::wstring::npos) name = computer + L"\\" + name;
    return writeUtf16(credFile(computer), name + L"\r\n" + hex + L"\r\n");
}

// ------------------------------------------------------ window thread ----
static Host* hostById(int id) {   // call with g_mu held
    for (auto& h : g_hosts)
        if (h->id == id) return h.get();
    return nullptr;
}

static void handleReq(HWND hwnd, UiReq* r) {
    std::unique_ptr<UiReq> req(r);
    POINT pt;
    GetCursorPos(&pt);
    if (req->kind == REQ_ADD) {
        Host* h = addHost(req->name, false);
        g_selReq = h->id;
        saveHosts();
    } else if (req->kind == REQ_REMOVE) {
        removeHost(req->hostId);
        if (!req->computer.empty()) DeleteFileW(credFile(req->computer).c_str());
        saveHosts();
    } else if (req->kind == REQ_COPY_SSH) {
        std::wstring key = publicKey(hwnd);
        g_copied = (!key.empty() && setClipboard(hwnd, setupCommand(key))) ? 1 : -1;
    } else if (req->kind == REQ_COPY_WINRM) {
        g_copied = setClipboard(hwnd, winrmSetupCommand()) ? 2 : -1;
    } else if (req->kind == REQ_HOST_MENU) {
        enum { CMD_RECONNECT = 1, CMD_REMOVE, CMD_AUTO, CMD_SSH, CMD_WINRM, CMD_SIGNIN, CMD_FORGET, CMD_SETUP,
               CMD_SETUP_WINRM, CMD_TRUST };
        HMENU m = CreatePopupMenu();
        bool saved = !req->local && GetFileAttributesW(credFile(req->computer).c_str()) != INVALID_FILE_ATTRIBUTES;
        if (!req->local) {
            HMENU via = CreatePopupMenu();
            AppendMenuW(via, MF_STRING, CMD_AUTO, L"Automatic (SSH, then WinRM)");
            AppendMenuW(via, MF_STRING, CMD_SSH, L"SSH only");
            AppendMenuW(via, MF_STRING, CMD_WINRM, L"WinRM only");
            CheckMenuRadioItem(via, CMD_AUTO, CMD_WINRM,
                               req->pref == Transport::Ssh ? CMD_SSH : req->pref == Transport::WinRm ? CMD_WINRM : CMD_AUTO,
                               MF_BYCOMMAND);
            AppendMenuW(m, MF_STRING, CMD_RECONNECT, L"Reconnect");
            AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(via), L"Connect using");
            AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(m, MF_STRING, CMD_TRUST, L"Trust for WinRM (administrator)\x2026");
            AppendMenuW(m, MF_STRING, CMD_SIGNIN, saved ? L"Change WinRM sign-in\x2026" : L"Sign in for WinRM\x2026");
            if (saved) AppendMenuW(m, MF_STRING, CMD_FORGET, L"Forget WinRM sign-in");
            AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        }
        AppendMenuW(m, MF_STRING, CMD_SETUP, L"Copy SSH setup command for another PC");
        AppendMenuW(m, MF_STRING, CMD_SETUP_WINRM, L"Copy WinRM setup command for another PC");
        if (!req->local) {
            AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(m, MF_STRING, CMD_REMOVE, L"Remove from list");
        }
        SetForegroundWindow(hwnd);
        int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
        DestroyMenu(m);
        auto withHost = [&](auto fn) {
            std::lock_guard<std::mutex> lk(g_mu);
            if (Host* h = hostById(req->hostId)) fn(*h);
        };
        if (cmd == CMD_RECONNECT) {
            withHost([](Host& h) { h.reconnect(); });
        } else if (cmd == CMD_REMOVE) {
            g_askRemove = req->hostId;   // the app asks first, in its own dialog
        } else if (cmd == CMD_AUTO || cmd == CMD_SSH || cmd == CMD_WINRM) {
            Transport t = cmd == CMD_SSH ? Transport::Ssh : cmd == CMD_WINRM ? Transport::WinRm : Transport::Auto;
            withHost([t](Host& h) { h.pref = t; h.reconnect(); });
            saveHosts();
        } else if (cmd == CMD_SIGNIN) {
            if (signInForWinRm(hwnd, req->computer)) withHost([](Host& h) { h.reconnect(); });
        } else if (cmd == CMD_FORGET) {
            DeleteFileW(credFile(req->computer).c_str());
            withHost([](Host& h) { h.reconnect(); });
        } else if (cmd == CMD_SETUP) {
            copySetupCommand(hwnd);
        } else if (cmd == CMD_SETUP_WINRM) {
            copyWinRmSetupCommand(hwnd);
        } else if (cmd == CMD_TRUST) {
            if (trustForWinRm(hwnd, req->computer)) withHost([](Host& h) { h.reconnect(); });
        }
    } else if (req->kind == REQ_PROC_MENU) {
        HMENU m = CreatePopupMenu();
        AppendMenuW(m, MF_STRING, 1, fmt(L"End process  %s  (PID %u)", req->name.c_str(), req->pid).c_str());
        SetForegroundWindow(hwnd);
        int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
        DestroyMenu(m);
        if (cmd != 1) return;
        std::wstring q = fmt(L"End %s (PID %u) on %s?\n\nUnsaved data in that process will be lost.", req->name.c_str(),
                             req->pid, req->hostName.c_str());
        if (MessageBoxW(hwnd, q.c_str(), L"Farsight", MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) return;
        std::lock_guard<std::mutex> lk(g_mu);
        if (Host* h = hostById(req->hostId)) h->kill(req->pid);
    }
}

static WINDOWPLACEMENT g_placement{};

static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) g_pendingSize = (uint32_t(LOWORD(lp)) << 16) | HIWORD(lp);
            return 0;
        case WM_MOUSEMOVE: {
            TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&t);
            std::lock_guard<std::mutex> lk(g_inMu);
            g_in.mx = static_cast<float>(GET_X_LPARAM(lp));
            g_in.my = static_cast<float>(GET_Y_LPARAM(lp));
            return 0;
        }
        case WM_MOUSELEAVE: {
            std::lock_guard<std::mutex> lk(g_inMu);
            g_in.mx = g_in.my = -1e5f;
            return 0;
        }
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN: {
            std::lock_guard<std::mutex> lk(g_inMu);
            g_in.mx = static_cast<float>(GET_X_LPARAM(lp));
            g_in.my = static_cast<float>(GET_Y_LPARAM(lp));
            g_in.clicks.push_back({g_in.mx, g_in.my, msg == WM_LBUTTONDOWN ? 0 : 1});
            return 0;
        }
        case WM_MOUSEWHEEL: {
            std::lock_guard<std::mutex> lk(g_inMu);
            g_in.wheel += GET_WHEEL_DELTA_WPARAM(wp);
            return 0;
        }
        case WM_CHAR: {
            wchar_t ch = static_cast<wchar_t>(wp);
            std::wstring add;
            if (ch == 0x16) {   // Ctrl+V: paste, single line
                if (OpenClipboard(hwnd)) {
                    if (HANDLE data = GetClipboardData(CF_UNICODETEXT)) {
                        if (auto* p = static_cast<const wchar_t*>(GlobalLock(data))) {
                            for (; *p && add.size() < 200; p++)
                                if (*p >= 32) add += *p;
                            GlobalUnlock(data);
                        }
                    }
                    CloseClipboard();
                }
            } else if (ch == 1 || ch >= 32) {
                add = ch;
            }
            if (!add.empty()) {
                std::lock_guard<std::mutex> lk(g_inMu);
                if (g_in.chars.size() < 1000) g_in.chars += add;
            }
            return 0;
        }
        case WM_KEYDOWN: {
            std::lock_guard<std::mutex> lk(g_inMu);
            g_in.keys.push_back(static_cast<int>(wp));
            return 0;
        }
        case WM_DPICHANGED: {
            const RECT* rc = reinterpret_cast<const RECT*>(lp);
            SetWindowPos(hwnd, nullptr, rc->left, rc->top, rc->right - rc->left, rc->bottom - rc->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            g_checkHdr = true;
            return 0;
        }
        case WM_DISPLAYCHANGE:
        case WM_EXITSIZEMOVE:
        case WM_SETTINGCHANGE:
            g_checkHdr = true;
            break;
        case WM_GETMINMAXINFO: {
            float s = GetDpiForWindow(hwnd) / 96.f;
            auto* mm = reinterpret_cast<MINMAXINFO*>(lp);
            mm->ptMinTrackSize.x = static_cast<LONG>(900 * s);
            mm->ptMinTrackSize.y = static_cast<LONG>(620 * s);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            ValidateRect(hwnd, nullptr);
            return 0;
        case WM_APP_REQ:
            handleReq(hwnd, reinterpret_cast<UiReq*>(lp));
            return 0;
        case WM_APP_SHOT:
            g_shotReq = static_cast<int>(wp);
            return 0;
        case WM_DESTROY:
            g_placement.length = sizeof(g_placement);
            if (!GetWindowPlacement(hwnd, &g_placement)) g_placement.length = 0;
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    // farsight.exe --selftest-protect <file>: write a DPAPI-protected dummy value,
    // so the hand-off format to PowerShell can be checked without any real secret.
    if (PWSTR arg = wcsstr(GetCommandLineW(), L"--selftest-protect ")) {
        std::wstring out = arg + 19;
        while (!out.empty() && (out.back() == L' ' || out.back() == L'"')) out.pop_back();
        if (!out.empty() && out.front() == L'"') out.erase(0, 1);
        return writeUtf16(out, L"selftest\r\n" + protectToHex(L"Fs-Test-123") + L"\r\n") ? 0 : 1;
    }
    // farsight.exe --selftest-scripts <file>: write out every PowerShell script
    // the app generates, so they can be syntax-checked without running them.
    if (PWSTR arg = wcsstr(GetCommandLineW(), L"--selftest-scripts ")) {
        std::wstring out = arg + 19;
        while (!out.empty() && (out.back() == L' ' || out.back() == L'"')) out.pop_back();
        if (!out.empty() && out.front() == L'"') out.erase(0, 1);
        g_agentName = L"farsight-agent-00000000.exe";
        g_agentPath = L"C:\\Temp\\it's here\\" + g_agentName;
        const std::wstring sep = L"\r\n#----\r\n";
        return writeUtf16(out, setupCommand(L"ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIExample sam@VIEWER") + sep +
                                   winrmSetupCommand() + sep + winrmSessionScript(L"OFFICE-PC", 100) + sep +
                                   winrmPrelude(L"OFFICE-PC") +
                                   L"Invoke-Command -Session $s -ScriptBlock{param($i)Stop-Process -Id $i -Force} "
                                   L"-ArgumentList 1234;Remove-PSSession $s")
                   ? 0 : 1;
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    initJob();
    prepareAgent();
    WINDOWPLACEMENT saved{};
    bool havePlacement = false;
    loadSettings(saved, havePlacement);
    bool background = GetEnvironmentVariableW(L"FARSIGHT_BACKGROUND", nullptr, 0) != 0;

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    if (!wc.hIcon) wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hbrBackground = CreateSolidBrush(RGB(6, 7, 10));
    wc.lpszClassName = L"FarsightWindow";
    RegisterClassExW(&wc);

    float s = GetDpiForSystem() / 96.f;
    g_hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, wc.lpszClassName, L"Farsight", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                             CW_USEDEFAULT, static_cast<int>(1640 * s), static_cast<int>(1000 * s), nullptr, nullptr,
                             inst, nullptr);
    if (!g_hwnd) return 1;
    BOOL dark = TRUE;
    DwmSetWindowAttribute(g_hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    COLORREF caption = RGB(9, 11, 15);
    DwmSetWindowAttribute(g_hwnd, 35 /*DWMWA_CAPTION_COLOR*/, &caption, sizeof(caption));

    // --demo (or FARSIGHT_DEMO): invented machines with synthetic load. Nothing
    // is sampled or contacted, and the real machine list is neither read nor written.
    g_demo = wcsstr(GetCommandLineW(), L"--demo") != nullptr || GetEnvironmentVariableW(L"FARSIGHT_DEMO", nullptr, 0) != 0;
    if (g_demo) {
        SetWindowTextW(g_hwnd, L"Farsight \x2013 demo");
        demo::start();
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_hosts.empty()) g_sel = g_hosts[0]->id;
    } else {
        Host* local = addHost(L"", true);
        g_sel = local->id;
        for (auto& t : loadHostList()) addHost(t, false);
        saveHosts();
    }

    if (background) {
        // Automated runs: come up behind everything and never take focus.
        SetWindowPos(g_hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        if (havePlacement) {
            saved.showCmd = SW_SHOWNOACTIVATE;
            SetWindowPlacement(g_hwnd, &saved);
        }
        ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
        SetWindowPos(g_hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    } else if (havePlacement) {
        SetWindowPlacement(g_hwnd, &saved);   // also shows it; Windows pulls it back on screen if the monitor is gone
    } else {
        ShowWindow(g_hwnd, show);
    }
    std::thread render(renderThread);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    g_quit = true;
    render.join();
    if (!g_demo) saveSettings(g_placement);

    std::vector<std::unique_ptr<Host>> hosts;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        hosts = std::move(g_hosts);
        g_hosts.clear();
    }
    for (auto& h : hosts) h->stop();
    return 0;
}
