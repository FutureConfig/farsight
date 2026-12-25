// Farsight viewer: a Win32 window drawn with Direct2D into an scRGB (FP16)
// flip-model swap chain, so colours can exceed SDR white and the sRGB gamut on
// HDR displays. The window thread only handles input; a dedicated render
// thread draws every vsync, so the UI stays live during resize/move and never
// waits on a machine that is slow to answer.
#include "model.h"
#include "demo.h"
#include "telemetry.h"
#include "update.h"
#include "usage.h"
#include "version.h"

#include <windowsx.h>
#include <shellapi.h>
#include <d2d1_3.h>
#include <d2d1effects.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <dwrite_3.h>
#include <dxgi1_7.h>
#include <wincred.h>
#include <wincrypt.h>
#include <wrl/client.h>
#include <wtsapi32.h>

#include <cstdarg>
#include <optional>
#include <unordered_map>

using Microsoft::WRL::ComPtr;

constexpr UINT WM_APP_REQ = WM_APP + 1;
constexpr UINT WM_APP_SHOT = WM_APP + 2;   // test runs only: save frame number wParam
constexpr UINT WM_APP_HOVER = WM_APP + 3;  // test runs only: put the pointer at lParam, as a mouse move would
constexpr UINT WM_APP_CURSOR = WM_APP + 4; // the render thread wants a different pointer shape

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
    bool down = false;    // the left button is held
    int ups = 0;          // left button releases since the last frame
    bool lost = false;    // the last of them was not one: something else took the mouse away
    std::vector<Click> clicks;
    std::vector<int> keys;
    std::wstring chars;   // typed text (WM_CHAR), plus 0x01, 0x03 and 0x06 for Ctrl+A, Ctrl+C and Ctrl+F
} g_in;

enum ReqKind { REQ_HOST_MENU = 1, REQ_PROC_MENU, REQ_ADD, REQ_REMOVE, REQ_COPY_SSH, REQ_COPY_WINRM, REQ_ELEVATE, REQ_PURGE,
               REQ_PANE_MENU, REQ_OPEN_FOLDER, REQ_OPEN_USAGE_LOG, REQ_OPEN_PRIVACY, REQ_OPEN_URL, REQ_RESTART };
struct UiReq {
    int kind = 0, hostId = 0;
    uint32_t pid = 0;
    std::wstring name, hostName;
    bool local = false;
    Transport pref = Transport::Auto;
    std::wstring computer;
    int pane = -1;          // pane menu: which pane was right-clicked,
    uint32_t shown = 0;     // which panes are on show (one bit each),
    int coresView = 0;      // and how the logical processors are drawn
    usage::View from = usage::View::Count;   // process menu: the list it was opened from,
    int sortedBy = -1;                       // and what that was sorted by
    telemetry::Word asked = "settings";      // restart as administrator: where that was asked for
};

// Things the window thread (menus) or a click asks the UI to do to itself.
// They are carried out at the start of the next frame, on the render thread.
enum UiCmd { C_TOGGLE_PANE = 1, C_RESET_LAYOUT, C_CORES_VIEW, C_SETTINGS, C_SHOW_HEALTH };
static std::mutex g_cmdMu;
static std::vector<std::pair<int, int>> g_cmds;
static void pushCmd(int kind, int arg = 0) {
    std::lock_guard<std::mutex> lk(g_cmdMu);
    g_cmds.push_back({kind, arg});
}
static std::atomic<int> g_cursor{0};   // what the pointer should look like: 0 arrow, 1 left-right, 2 up-down, 3 move
static bool g_background = false;      // automated run: the window stays behind everything and never grabs the mouse
static void post(UiReq* r) {
    if (!PostMessageW(g_hwnd, WM_APP_REQ, 0, reinterpret_cast<LPARAM>(r))) delete r;
}
static void postElevate(telemetry::Word from) {
    auto* q = new UiReq{REQ_ELEVATE};
    q->asked = from;
    post(q);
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
    ComPtr<IDWriteFactory3> dw;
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

// Direct2D, DirectWrite and DXGI are part of Windows, so which versions there
// are depends on the PC. This asks for each version of an interface in turn,
// the latest first, down to the one the code needs.
template <class... Newer, class Need, class Make>
static bool newest(ComPtr<Need>& out, Make make) {
    auto ask = [&]<class T>(T*) {
        ComPtr<T> got;
        if (FAILED(make(IID_PPV_ARGS(&got)))) return false;
        out = got;
        return true;
    };
    return (ask(static_cast<Newer*>(nullptr)) || ... || ask(static_cast<Need*>(nullptr)));
}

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
                   warn = 0xFFB020, bad = 0xFF4D5E, standby = 0x5B7CFF;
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
// vsync and paints only what moves continuously (graphs, processor tiles, meters,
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
    bool down = false, released = false, lost = false;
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
    if (newest<IDXGIFactory8, IDXGIFactory7, IDXGIFactory6>(
            f, [](REFIID id, void** p) { return CreateDXGIFactory2(0, id, p); })) {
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
    // FARSIGHT_HDR=1000,300 pretends the monitor is an HDR one with that peak and SDR
    // white level, for saving frames while the real one is asleep or in SDR mode.
    static const std::pair<float, float> forced = [] {
        wchar_t v[32] = L"";
        float peak = 0, white = 0;
        if (GetEnvironmentVariableW(L"FARSIGHT_HDR", v, 32)) swscanf_s(v, L"%f,%f", &peak, &white);
        return std::pair<float, float>(peak, white);
    }();
    if (forced.first >= 80) {
        hdr = true;
        maxNits = forced.first;
        sdr = forced.second >= 80 ? forced.second : 200;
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
    struct Spec { float size; DWRITE_FONT_WEIGHT weight; };
    const Spec specs[F_COUNT] = {
        {11.5f, DWRITE_FONT_WEIGHT_NORMAL},    // F_SMALL
        {13.f, DWRITE_FONT_WEIGHT_NORMAL},     // F_BODY
        {13.f, DWRITE_FONT_WEIGHT_SEMI_BOLD},  // F_BOLD
        {11.5f, DWRITE_FONT_WEIGHT_BOLD},      // F_TITLE
        {17.f, DWRITE_FONT_WEIGHT_SEMI_BOLD},  // F_MED
        {30.f, DWRITE_FONT_WEIGHT_SEMI_LIGHT}, // F_BIG
        {22.f, DWRITE_FONT_WEIGHT_SEMI_BOLD},  // F_HEAD
    };
    // Windows 11 has one Segoe UI with different drawings for small and large
    // letters: DirectWrite picks the one that suits each size. Before that
    // there is the plain Segoe UI.
    ComPtr<IDWriteFactory6> dw6;
    ComPtr<IDWriteFontCollection2> families;
    UINT32 at = 0;
    BOOL variable = FALSE;
    if (SUCCEEDED(G.dw.As(&dw6)) &&
        SUCCEEDED(dw6->GetSystemFontCollection(FALSE, DWRITE_FONT_FAMILY_MODEL_TYPOGRAPHIC, &families)))
        families->FindFamilyName(L"Segoe UI Variable", &at, &variable);
    for (int i = 0; i < F_COUNT; i++) {
        const DWRITE_FONT_AXIS_VALUE weight{DWRITE_FONT_AXIS_TAG_WEIGHT, static_cast<float>(specs[i].weight)};
        ComPtr<IDWriteTextFormat3> sized;
        if (variable &&
            SUCCEEDED(dw6->CreateTextFormat(L"Segoe UI Variable", families.Get(), &weight, 1, specs[i].size, L"en-us",
                                            &sized)) &&
            SUCCEEDED(sized->SetAutomaticFontAxes(DWRITE_AUTOMATIC_FONT_AXES_OPTICAL_SIZE)))
            sized.As(&G.fonts[i]);
        if (!G.fonts[i] &&
            FAILED(G.dw->CreateTextFormat(L"Segoe UI", nullptr, specs[i].weight, DWRITE_FONT_STYLE_NORMAL,
                                          DWRITE_FONT_STRETCH_NORMAL, specs[i].size, L"en-us", &G.fonts[i])))
            return false;
        G.fonts[i]->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    return true;
}

static bool createDevice() {
    // Without a list, Direct3D stops at feature level 11.0 whatever the graphics chip can do.
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1,
                                        D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
                                        D3D_FEATURE_LEVEL_9_3,  D3D_FEATURE_LEVEL_9_2,  D3D_FEATURE_LEVEL_9_1};
    auto make = [&](D3D_DRIVER_TYPE type) {
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        HRESULT hr = D3D11CreateDevice(nullptr, type, nullptr, flags, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
                                       &G.d3d, nullptr, &G.d3dCtx);
        if (hr == E_INVALIDARG)   // a Windows that doesn't know one of the levels turns down the whole list
            hr = D3D11CreateDevice(nullptr, type, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &G.d3d, nullptr,
                                   &G.d3dCtx);
        return hr;
    };
    if (FAILED(make(D3D_DRIVER_TYPE_HARDWARE)) && FAILED(make(D3D_DRIVER_TYPE_WARP))) return false;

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
    if (!G.factory && !newest<ID2D1Factory8, ID2D1Factory7>(G.factory, [&](REFIID id, void** p) {
            return D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, id, &opts, p);
        }))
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
        if (!newest<IDWriteFactory8, IDWriteFactory7, IDWriteFactory6>(G.dw, [](REFIID id, void** p) {
                return DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, id, reinterpret_cast<IUnknown**>(p));
            }))
            return false;
        if (!createFonts()) return false;
    }
    // The target is linear light, so glyph coverage should blend as-is. For a
    // floating-point target that is gamma 2.2 and no contrast boost (measured:
    // with gamma 1, a pixel that a white letter covers by half gets a third of
    // its light, and thin strokes look ragged). The 1 is Windows' usual contrast
    // for greyscale text, as it was when this was measured.
    ComPtr<IDWriteRenderingParams3> rp;
    if (SUCCEEDED(G.dw->CreateCustomRenderingParams(2.2f, 0.0f, 1.0f, 0.0f, DWRITE_PIXEL_GEOMETRY_FLAT,
                                                    DWRITE_RENDERING_MODE1_NATURAL_SYMMETRIC,
                                                    DWRITE_GRID_FIT_MODE_DEFAULT, &rp)))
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

// A graph's geometry is built for one size. While a pane is changing size its
// graphs are drawn stretched from what there is: building all of them anew for
// every frame takes tens of milliseconds. Each is built again once it is at rest,
// or too far out of shape, as far as the frame has time for it.
static double g_reshapeAcc = 0;   // seconds this frame has spent on that
static bool g_gliding = false;    // the pane being drawn is on its way to its place, and will have its size in a moment
static bool g_busy = false;       // something is being dragged about: what takes long to build waits until it stops
struct Shape {
    float w = 0, h = 0;           // the size it was built for,
    float lastW = 0, lastH = 0;   // and the size it was last drawn at
    void set(const R& r) { w = lastW = r.w; h = lastH = r.h; }
    // Whether to build it again now, for this size. If not, it is to be stretched to it.
    bool due(const R& r) {
        const bool resting = !g_gliding && r.w == lastW && r.h == lastH;
        lastW = r.w;
        lastH = r.h;
        if (w == r.w && h == r.h) return false;
        const float x = r.w / w, y = r.h / h;
        return (resting || std::max({x, 1 / x, y, 1 / y}) > (g_gliding ? 2.5f : 1.25f)) && g_reshapeAcc < 0.002;
    }
};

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
    Shape shape;
    float vmax = 0;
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
    const double pps = gc.shape.w / gc.window;
    const float ht = gc.shape.h, usable = ht - 1.5f;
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

    const bool other = gc.chunks.empty() || gc.epoch != h.epoch || gc.vmax != vmax || gc.window != window;
    const bool reshape = gc.shape.due(r) && !other;
    const float w = other || reshape ? r.w : gc.shape.w;   // the width its geometry has, or is about to get

    // Decimate when there are more samples than pixels. The stride only moves
    // when it is clearly wrong, so it cannot flap and thrash the cache.
    double ideal = (window / std::max(0.005, h.interval)) / (w * 1.5);
    uint64_t stride = gc.stride;
    if (stride == 0 || ideal > stride || ideal < stride * 0.4) stride = std::max<uint64_t>(1, static_cast<uint64_t>(ceil(ideal)));

    if (other || reshape || gc.stride != stride) {
        gc.chunks.clear();
        gc.lineBrush.Reset();
        gc.laidN = ~0ull;
        gc.shape.set(r);
        gc.epoch = h.epoch; gc.vmax = vmax; gc.window = window; gc.stride = stride;
    }
    if (gc.theme != G.theme || !gc.lineBrush) {
        gc.theme = G.theme;
        // Brightness encodes load: the line is at SDR level near zero and
        // climbs into the display's HDR headroom toward 100%.
        gc.lineBrush = gradient(gc.shape.h, acc(st.color, 1.f, st.boost), acc(st.color, 1.f, 0.f));
        gc.fillBrush = gradient(gc.shape.h, acc(st.color, st.fillA, st.boost * 0.35f), acc(st.color, st.fillA * 0.06f, 0.f));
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
        tb = nowSec() - tb;
        g_buildAcc += tb;
        g_buildCount++;
        if (reshape) g_reshapeAcc += tb;
    }

    double pps = r.w / window;
    const auto stretch = D2D1::Matrix3x2F::Scale(r.w / gc.shape.w, r.h / gc.shape.h);   // by nothing, while it is at rest
    clipPush(r);
    D2D1_MATRIX_3X2_F old;
    G.dc->GetTransform(&old);
    auto place = [&](const Chunk& ck) {
        G.dc->SetTransform(stretch * D2D1::Matrix3x2F::Translation(r.r() - static_cast<float>((tRight - ck.t0) * pps), r.y) * old);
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

struct TipLine { uint32_t color; std::wstring s; float indent = 0; };
static int g_tipsShown = 0;   // goes up with every tooltip a frame puts up
static void tooltip(const R& bounds, float x, const std::vector<TipLine>& lines) {
    if (g_pass != 1) return;
    g_tipsShown++;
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

// A tooltip that is drawn after every pane has been, so that no pane paints
// over another's. Centred on x; its top (or, with above, its bottom) at y.
struct FloatTip { R box; std::vector<TipLine> lines; };
static std::vector<FloatTip> g_tips;
static void floatTip(float x, float y, const std::vector<TipLine>& lines, bool above) {
    if (g_pass != 1 || lines.empty()) return;
    g_tipsShown++;
    float w = 0;
    for (auto& l : lines) w = std::max(w, l.indent + textW(F_SMALL, l.s));
    w += 16;
    const float h = 8 + 16.f * lines.size();
    R box{std::clamp(x - w * 0.5f, 8.f, std::max(8.f, G.W - 8 - w)), above ? y - h : y, w, h};
    g_tips.push_back({box, lines});
}
static void drawTips() {
    if (g_pass != 1) return;
    Dyn dyn;
    for (auto& t : g_tips) {
        rfill(t.box, 6, col(0x05060A));   // opaque: these sit over rows of text
        rstroke(t.box, 6, col(pal::border));
        float y = t.box.y + 4;
        for (auto& l : t.lines) {
            text(t.box.x + 8 + l.indent, y, F_SMALL,
                 l.color == pal::text ? col(pal::text) : (l.color == pal::dim || l.color == pal::faint) ? col(pal::dim) : acc(l.color, 1.f, 0.15f), l.s);
            y += 16;
        }
    }
    g_tips.clear();
}

// ---- logical processors: one small history graph per processor ---------------
// Every tile shares the time axis of the big graphs. All the tiles' curves live
// in a single cached geometry that is rebuilt when a sample arrives and
// otherwise just slides left, so the whole grid costs two draw calls a frame.
struct TileGrid {
    int cols = 1, rows = 1;
    float x = 0, y = 0, cw = 0, ch = 0, gap = 0, label = 0;
    R cell(uint32_t i) const { return {x + (i % cols) * (cw + gap), y + (i / cols) * (ch + gap), cw, ch}; }
    R graph(uint32_t i) const {
        R c = cell(i);
        return {c.x, c.y + label, c.w, c.h - label};
    }
};

// like: with as many columns as that one has, if they fit.
static TileGrid tileGrid(const R& r, uint32_t n, const TileGrid* like = nullptr) {
    TileGrid g;
    g.x = r.x;
    g.y = r.y;
    g.gap = n > 64 ? 3.f : 5.f;
    float best = 1e9f;
    for (int c = 1; c <= static_cast<int>(n); c++) {
        if (like && c != like->cols) continue;
        int rows = (static_cast<int>(n) + c - 1) / c;
        float cw = floorf((r.w - g.gap * (c - 1)) / c), ch = floorf((r.h - g.gap * (rows - 1)) / rows);
        if (cw < 8 || ch < 8) continue;
        // Wide, short tiles read best as graphs; a ragged last row costs a little.
        float score = fabsf(logf(cw / ch / 1.8f)) + (c * rows - static_cast<int>(n)) * 0.25f;
        if (score < best) { best = score; g.cols = c; g.rows = rows; g.cw = cw; g.ch = ch; }
    }
    if (like && g.cw < 8) return tileGrid(r, n);
    g.label = like ? like->label : g.ch >= 38 && g.cw >= 52 ? 16.f : 0.f;
    return g;
}

static struct {
    ComPtr<ID2D1GeometryRealization> fill, line;
    ComPtr<ID2D1LinearGradientBrush> fillBrush, lineBrush;
    int host = 0;
    uint64_t epoch = 0, n = ~0ull;
    uint32_t theme = 0, logical = 0;
    TileGrid grid;                 // what it was built for, as if the pane's corner were at 0,0
    Shape shape;
    double window = 0, base = 0;   // base: pixel position of the tiles' right edge when the geometry was built
} g_tiles;

static void resetTiles() {
    g_tiles.fill.Reset();
    g_tiles.line.Reset();
    g_tiles.fillBrush.Reset();
    g_tiles.lineBrush.Reset();
    g_tiles.n = ~0ull;
}

// A vertical gradient that repeats once per row of tiles: bright at the top of
// each graph, plain at its foot, like the big graphs.
static ComPtr<ID2D1LinearGradientBrush> tileBrush(float y0, float period, float graphH, const D2D1_COLOR_F& top,
                                                  const D2D1_COLOR_F& bottom) {
    D2D1_GRADIENT_STOP stops[3] = {{0.f, top}, {graphH / period, bottom}, {1.f, bottom}};
    ComPtr<ID2D1GradientStopCollection1> coll;
    ComPtr<ID2D1LinearGradientBrush> b;
    if (SUCCEEDED(G.dc->CreateGradientStopCollection(stops, 3, D2D1_COLOR_SPACE_SCRGB, D2D1_COLOR_SPACE_SCRGB,
                                                     D2D1_BUFFER_PRECISION_16BPC_FLOAT, D2D1_EXTEND_MODE_WRAP,
                                                     D2D1_COLOR_INTERPOLATION_MODE_PREMULTIPLIED, &coll)))
        G.dc->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, y0), D2D1::Point2F(0, y0 + period)), coll.Get(), &b);
    return b;
}

static void buildTiles(const Host& h, const TileGrid& g, double window, double tRight, float margin) {
    auto& T = g_tiles;
    T.fill.Reset();
    T.line.Reset();
    const double pps = g.cw / window;
    T.base = floor(tRight * pps);
    const float gh = g.ch - g.label;

    // Peak-preserving buckets one pixel wide, aligned to absolute time so the
    // shape does not shimmer as it scrolls. The same buckets serve every tile.
    struct Bucket {
        float x;          // from the tile's left edge
        uint64_t a, e;    // samples [a, e)
        bool brk;         // the stream was interrupted before this one
    };
    static std::vector<Bucket> buckets;
    buckets.clear();
    const double gapSec = std::max(1.0, h.interval * 6.0);
    double prevT = 0;
    int64_t prevB = INT64_MIN;
    for (uint64_t i = firstVisible(h, tRight - window - 2.0 / pps); i < h.n; i++) {
        double tt = h.timeAt(i);
        int64_t b = static_cast<int64_t>(floor(tt * pps));
        bool brk = !buckets.empty() && tt - prevT > gapSec;
        prevT = tt;
        if (b == prevB && !brk) {
            buckets.back().e = i + 1;
            continue;
        }
        prevB = b;
        float x = static_cast<float>(b + 0.5 - T.base) + g.cw;
        buckets.push_back({std::clamp(x, -margin, g.cw + margin), i, i + 1, brk});
    }
    if (buckets.size() < 2) return;

    ComPtr<ID2D1PathGeometry> area, line;
    ComPtr<ID2D1GeometrySink> as, ls;
    if (FAILED(G.factory->CreatePathGeometry(&area)) || FAILED(G.factory->CreatePathGeometry(&line)) ||
        FAILED(area->Open(&as)) || FAILED(line->Open(&ls)))
        return;
    static std::vector<D2D1_POINT_2F> pts;
    bool any = false;
    for (uint32_t c = 0; c < h.logical; c++) {
        const R gr = g.graph(c);
        const float foot = gr.b();
        size_t k = 0;
        while (k < buckets.size()) {
            pts.clear();
            do {
                const Bucket& bk = buckets[k];
                uint8_t v = 0;
                for (uint64_t i = bk.a; i < bk.e; i++) v = std::max(v, h.coreHist[(i & (CAP - 1)) * h.logical + c]);
                pts.push_back(D2D1::Point2F(gr.x + bk.x, foot - 0.5f - v / 255.f * (gh - 1.5f)));
                k++;
            } while (k < buckets.size() && !buckets[k].brk);
            if (pts.size() < 2) continue;
            any = true;
            as->BeginFigure(D2D1::Point2F(pts.front().x, foot), D2D1_FIGURE_BEGIN_FILLED);
            as->AddLines(pts.data(), static_cast<UINT32>(pts.size()));
            as->AddLine(D2D1::Point2F(pts.back().x, foot));
            as->EndFigure(D2D1_FIGURE_END_CLOSED);
            ls->BeginFigure(pts[0], D2D1_FIGURE_BEGIN_HOLLOW);
            ls->AddLines(&pts[1], static_cast<UINT32>(pts.size() - 1));
            ls->EndFigure(D2D1_FIGURE_END_OPEN);
        }
    }
    as->Close();
    ls->Close();
    if (!any) return;
    const float tol = D2D1_DEFAULT_FLATTENING_TOLERANCE;
    G.dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    G.dc->CreateFilledGeometryRealization(area.Get(), tol, &T.fill);
    G.dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    G.dc->CreateStrokedGeometryRealization(line.Get(), tol, 1.25f, G.round.Get(), &T.line);
}

// shown: the per-processor readings for the labels (refreshed a few times a second).
static void coreTiles(const Host& h, const R& r, double window, double tRight, const std::vector<float>& shown) {
    if (!h.logical || h.coreHist.size() != CAP * h.logical) return;
    const TileGrid g = tileGrid(r, h.logical, g_gliding && g_tiles.logical == h.logical ? &g_tiles.grid : nullptr);
    if (g.cw < 8) return;
    const float gh = g.ch - g.label;

    // Static layer: the tiles themselves and their labels.
    for (uint32_t c = 0; c < h.logical; c++) {
        R cell = g.cell(c);
        rfill(cell, 4, col(pal::bg, 0.62f));
        if (g.label > 0) {
            float v = c < shown.size() ? shown[c] : 0.f;
            text(cell.x + 6, cell.y + 1, F_SMALL, col(pal::faint), fmt(L"%u", c));
            text(cell.r() - 6, cell.y + 1, F_SMALL, col(v >= 60 ? pal::text : v >= 15 ? 0xB4BBCB : pal::dim),
                 fmt(L"%.0f%%", v), 2);
        } else if (g.cw >= 40 && g.ch >= 24) {
            text(cell.x + 5, cell.y, F_SMALL, col(pal::faint, 0.8f), fmt(L"%u", c));   // no room for a heading: just which one it is
        }
    }
    if (g_pass != 1) return;
    Dyn dyn;

    // A busy processor's tile lights up as a whole, so hot spots show at a glance.
    for (uint32_t c = 0; c < h.logical && c < h.last.cores.size(); c++) {
        float f = std::clamp(h.last.cores[c] / 100.f, 0.f, 1.f);
        if (f > 0.03f) rfill(g.cell(c), 4, acc(pal::cpu, 0.012f + 0.085f * f * f, f * 0.35f));
    }

    // The curves are built with the grid's corner at 0,0, so that a pane being moved takes them along as they are.
    auto& T = g_tiles;
    const float margin = g.gap >= 5 ? 2.f : 1.f;
    const bool other = T.host != h.id || T.epoch != h.epoch || T.logical != h.logical || T.window != window ||
                       T.grid.cols != g.cols || T.grid.label != g.label || T.theme != G.theme || !T.lineBrush;
    const bool reshape = T.shape.due(r) && !other;
    double X = tRight * (T.grid.cw / window);
    // This takes longer than a frame lasts. Under a pane that is being dragged about, they just slide on for as long as they can.
    if (other || X - T.base > margin || X < T.base || (!g_busy && (reshape || T.n != h.n))) {
        const double tb = nowSec();
        const bool resized = T.shape.w != r.w || T.shape.h != r.h;
        T.grid = g;
        T.grid.x = T.grid.y = 0;
        T.shape.set(r);
        if (other || resized) {
            T.lineBrush = tileBrush(g.label, g.ch + g.gap, gh, acc(pal::cpu, 1.f, 1.f), acc(pal::cpu, 1.f, 0.f));
            T.fillBrush = tileBrush(g.label, g.ch + g.gap, gh, acc(pal::cpu, 0.30f, 0.35f), acc(pal::cpu, 0.03f, 0.f));
        }
        T.host = h.id; T.epoch = h.epoch; T.logical = h.logical; T.window = window; T.theme = G.theme;
        T.n = h.n;
        buildTiles(h, T.grid, window, tRight, margin);
        X = tRight * (T.grid.cw / window);
        g_buildAcc += nowSec() - tb;
        g_buildCount++;
        if (reshape) g_reshapeAcc += nowSec() - tb;
    }
    if (T.fill && T.line && T.fillBrush && T.lineBrush) {
        const auto stretch = D2D1::Matrix3x2F::Scale((g.cw + g.gap) / (T.grid.cw + T.grid.gap), (g.ch + g.gap) / (T.grid.ch + T.grid.gap));
        D2D1_MATRIX_3X2_F old;
        G.dc->GetTransform(&old);
        G.dc->SetTransform(D2D1::Matrix3x2F::Translation(static_cast<float>(T.base - X), 0) * stretch * D2D1::Matrix3x2F::Translation(g.x, g.y) * old);
        G.dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        G.dc->DrawGeometryRealization(T.fill.Get(), T.fillBrush.Get());
        G.dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        G.dc->DrawGeometryRealization(T.line.Get(), T.lineBrush.Get());
        G.dc->SetTransform(old);
    }
    // The curves overhang their tiles by a pixel or two while sliding; the
    // gaps between columns are repainted to trim them.
    const float gridH = g.rows * g.ch + (g.rows - 1) * g.gap;
    for (int k = 0; k <= g.cols; k++) fill({g.x + k * (g.cw + g.gap) - g.gap, g.y, g.gap, gridH}, col(pal::panel));

    for (uint32_t c = 0; c < h.logical; c++) {
        R cell = g.cell(c);
        if (!hover(cell)) continue;
        rstroke(cell, 4, col(0xFFFFFF, 0.16f));
        uint64_t idx;
        float x;
        if (graphProbe(h, cell, window, tRight, idx, x))
            tooltip(g.graph(c), x, {{pal::dim, fmt(L"%.1f s ago", tRight - h.timeAt(idx))},
                                    {pal::cpu, fmt(L"CPU %u   %.0f%%", c,
                                                   h.coreHist[(idx & (CAP - 1)) * h.logical + c] / 2.55f)}});
        break;
    }
}

// ---- logical processors, the other way: a heat map ---------------------------
// One row per processor, time running left to right, colour for load. An FP16
// bitmap is used as a ring buffer of columns, one per sample, so a new sample
// uploads one column and every frame is a single stretched blit.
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

static void coreHeat(const Host& h, const R& r, double window, double tRight) {
    if (g_pass != 1) return;
    Dyn dyn;
    if (!h.logical || h.coreHist.size() != CAP * h.logical || h.n < 2 || r.w < 8 || r.h < 8) return;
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
    const float rowH = r.h / h.logical;
    if (rowH >= 5.f)
        for (uint32_t c = 1; c < h.logical; c++) fill({r.x, r.y + rowH * c - 0.5f, r.w, 1}, col(pal::panel, 0.7f));
    clipPop();

    // Which processor, and how busy it was, under the pointer.
    uint64_t idx;
    float x;
    if (graphProbe(h, r, window, tRight, idx, x)) {
        const uint32_t c = std::min(h.logical - 1, static_cast<uint32_t>((in.my - r.y) / rowH));
        rstroke({r.x, r.y + rowH * c, r.w, std::max(2.f, rowH)}, 0, col(0xFFFFFF, 0.22f));
        tooltip(r, x, {{pal::dim, fmt(L"%.1f s ago", tRight - h.timeAt(idx))},
                       {pal::cpu, fmt(L"CPU %u   %.0f%%", c, h.coreHist[(idx & (CAP - 1)) * h.logical + c] / 2.55f)}});
    }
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
// Files: -1 = busiest lately first, else 0 file, 1 process, 2 read, 3 write, 4 both; or under a heading for
// each disk or each controller, the hardest working one first.
constexpr int kByDisk = 5, kByController = 6;
static int g_fileSort = -1;
// Connections: [0] the connections, [1] the listening ports. -1 = the usual order
// (busiest first, or by port), else a column of that table.
static int g_connMode = 0;
static int g_connSort[2] = {-1, -1};
static bool g_connDesc[2] = {true, false};
static bool g_fileDesc = true;
static int g_coresView = 0;                 // logical processors: 0 = a graph each, 1 = heat map
static int g_chipLevel = 2;                  // health chips on the panels: 0 none, 1 warnings only, 2 notes as well
static bool g_showStats = false;

// ------------------------------------------------------------- layout ----
// The window is tiled with panes. The arrangement is a tree: a split lays its
// children out side by side or one above the other, and a leaf shows one pane
// (or several list views as tabs). Dragging a pane by its heading moves it, and
// the others make room for it as it goes; dragging the gap between two
// neighbours resizes them; and everything keeps its share of the window when
// the window changes size.
enum Pane { P_MACHINES, P_CPU, P_CORES, P_MEMORY, P_GPU, P_DISK, P_NET, P_PROCS, P_FILES, P_CONNS, P_HEALTH, P_COUNT };
static const wchar_t* kPaneName[P_COUNT] = {L"Machines", L"CPU", L"Logical processors", L"Memory", L"GPU",
                                            L"Disks", L"Network", L"Processes", L"Files", L"Connections", L"Health"};
static const char* kPaneKey[P_COUNT] = {"machines", "cpu", "cores", "memory", "gpu", "disk", "net",
                                        "procs", "files", "conns", "health"};
static const wchar_t* kPaneTitle[P_COUNT] = {L"", L"CPU", L"LOGICAL PROCESSORS", L"MEMORY", L"GPU", L"DISK", L"NETWORK",
                                             L"PROCESSES", L"FILES", L"CONNECTIONS", L"HEALTH"};
static bool isList(int pane) { return pane >= P_PROCS; }
// Saved arrangements carry this, so a view added since is put on show once
// instead of being taken for one the user had hidden. 2: Connections.
constexpr int kLayoutVersion = 2;

static float g_scroll[P_COUNT] = {}, g_scrollTarget[P_COUNT] = {};
static float g_scrollKept[P_COUNT] = {};   // as it was when a pane was picked up
static void resetScroll() {
    for (int i = P_PROCS; i < P_COUNT; i++) g_scroll[i] = g_scrollTarget[i] = g_scrollKept[i] = 0;
}

// For the usage statistics (usage.h): what a pane is showing, what was on show
// in the last frame, and a choice made somewhere in the UI.
static usage::View paneView(int pane) {
    using V = usage::View;
    static constexpr V views[P_COUNT] = {V::Machines, V::Cpu, V::Processors, V::Memory, V::Gpu, V::Disks,
                                         V::Network, V::Processes, V::Files, V::Connections, V::Health};
    return pane < 0 || pane >= P_COUNT ? V::Count : views[pane];
}
static usage::View viewOf(int pane) { return pane == P_CONNS && g_connMode == 1 ? usage::View::Listening : paneView(pane); }
static usage::Look g_look;
static double g_pointerMoved = -1e9;   // when the pointer last went from one place in the window to another
static void choose(int& setting, int value, usage::Setting what, telemetry::Word from) {
    if (setting == value) return;
    setting = value;
    usage::changed(what, value, from);
}
// After a pane has been drawn: it is on show, the pointer may be in it, and it may have rested there on something with details to read.
static void noteUse(int pane, const R& r, bool details, double now) {
    const usage::View v = viewOf(pane);
    g_look.views |= 1u << static_cast<int>(v);
    if (!hover(r)) return;
    g_look.at = v;
    static struct { float x, y; double since; bool counted; } rest = {-1e5f, -1e5f, 0, false};
    if (fabsf(in.mx - rest.x) + fabsf(in.my - rest.y) > 12) {
        rest = {in.mx, in.my, now, now - g_pointerMoved > 0.5};   // what turns up under a pointer lying still is not being read
    } else if (details && !rest.counted && now - rest.since > 0.7) {
        rest.counted = true;
        g_look.lastInput = now;   // reading counts as using it, even while another program is in front
        usage::read(v);
    }
}

struct Node {
    bool leaf = true, vert = false;   // vert: children stacked top to bottom
    float size = 1;                   // share of the parent's length, relative to its siblings
    std::vector<int> panes;           // leaf only
    int active = 0;                   // which of them is on show
    std::vector<std::unique_ptr<Node>> kids;
    R r;                              // its place in the window this frame
    R at;                             // leaf only: where it is drawn. The same, except while it is on its way there
    bool moving = false;              // leaf only: it is on its way,
    bool kept = false;                // or it is the empty place kept for the pane in hand
};
static std::unique_ptr<Node> g_root;
static float g_machinesW = 252;       // the machine list keeps a width of its own instead of a share
static uint32_t g_layoutRev = 1;      // bumped whenever the arrangement changes
constexpr float GAP = 10;

static std::unique_ptr<Node> leafNode(std::initializer_list<int> panes, float size = 1) {
    auto n = std::make_unique<Node>();
    n->panes = panes;
    n->size = size;
    return n;
}
static std::unique_ptr<Node> splitNode(bool vert, float size, std::vector<std::unique_ptr<Node>> kids) {
    auto n = std::make_unique<Node>();
    n->leaf = false;
    n->vert = vert;
    n->size = size;
    n->kids = std::move(kids);
    return n;
}
static std::unique_ptr<Node> defaultLayout() {
    auto row = [](std::unique_ptr<Node> a, std::unique_ptr<Node> b, float size) {
        std::vector<std::unique_ptr<Node>> k;
        k.push_back(std::move(a));
        k.push_back(std::move(b));
        return splitNode(false, size, std::move(k));
    };
    std::vector<std::unique_ptr<Node>> graphs;
    graphs.push_back(row(leafNode({P_CPU}, 1.7f), leafNode({P_CORES}, 1.f), 1.2f));
    graphs.push_back(row(leafNode({P_MEMORY}, 1.f), leafNode({P_GPU}, 2.f), 1.0f));
    graphs.push_back(row(leafNode({P_DISK}), leafNode({P_NET}), 0.85f));
    std::vector<std::unique_ptr<Node>> cols;
    cols.push_back(leafNode({P_MACHINES}));
    cols.push_back(splitNode(true, 0.6f, std::move(graphs)));
    cols.push_back(leafNode({P_PROCS, P_FILES, P_CONNS, P_HEALTH}, 0.4f));
    return splitNode(false, 1, std::move(cols));
}

static Node* leafOf(Node& n, int pane) {
    if (n.leaf) return std::find(n.panes.begin(), n.panes.end(), pane) != n.panes.end() ? &n : nullptr;
    for (auto& k : n.kids)
        if (Node* l = leafOf(*k, pane)) return l;
    return nullptr;
}
static Node* leafOf(int pane) { return g_root ? leafOf(*g_root, pane) : nullptr; }
static void leavesOf(Node& n, std::vector<Node*>& out) {
    if (n.leaf) { out.push_back(&n); return; }
    for (auto& k : n.kids) leavesOf(*k, out);
}
static uint32_t shownPanes() {
    uint32_t m = 0;
    std::vector<Node*> ls;
    if (g_root) leavesOf(*g_root, ls);
    for (Node* l : ls)
        for (int p : l->panes) m |= 1u << p;
    return m;
}
static Node* parentOf(Node& n, const Node* target, size_t& index) {
    if (n.leaf) return nullptr;
    for (size_t i = 0; i < n.kids.size(); i++) {
        if (n.kids[i].get() == target) { index = i; return &n; }
        if (Node* p = parentOf(*n.kids[i], target, index)) return p;
    }
    return nullptr;
}

// Tidy up after a change: empty leaves go, a split with one child becomes that
// child, and a split inside a split of the same direction is folded into it.
static bool normalize(std::unique_ptr<Node>& n) {
    if (n->leaf) {
        if (n->panes.empty()) return false;
        n->active = std::clamp(n->active, 0, static_cast<int>(n->panes.size()) - 1);
        return true;
    }
    for (size_t i = 0; i < n->kids.size();) {
        if (!normalize(n->kids[i])) { n->kids.erase(n->kids.begin() + i); continue; }
        Node& k = *n->kids[i];
        if (!k.leaf && k.vert == n->vert) {
            float sum = 0;
            for (auto& g : k.kids) sum += g->size;
            std::vector<std::unique_ptr<Node>> moved = std::move(k.kids);
            const float share = k.size;
            n->kids.erase(n->kids.begin() + i);
            for (size_t j = 0; j < moved.size(); j++) {
                moved[j]->size = sum > 0 ? share * moved[j]->size / sum : share;
                n->kids.insert(n->kids.begin() + i + j, std::move(moved[j]));
            }
            i += moved.size();
            continue;
        }
        i++;
    }
    if (n->kids.empty()) return false;
    if (n->kids.size() == 1) {
        std::unique_ptr<Node> only = std::move(n->kids[0]);
        only->size = n->size;
        n = std::move(only);
    }
    return true;
}

// The machine list, and anything stacked in its column, is as wide as the
// user made it rather than a share of the window.
static bool pinned(const Node& n) {
    if (n.leaf) return std::find(n.panes.begin(), n.panes.end(), static_cast<int>(P_MACHINES)) != n.panes.end();
    if (!n.vert) return false;
    for (auto& k : n.kids)
        if (k->leaf && pinned(*k)) return true;
    return false;
}
static float minLen(const Node& n, bool vertical) {
    if (n.leaf) return vertical ? 96.f : pinned(n) ? 200.f : 150.f;
    float v = 0;
    if (n.vert == vertical) {
        for (auto& k : n.kids) v += minLen(*k, vertical);
        v += GAP * (n.kids.size() - 1);
    } else {
        for (auto& k : n.kids) v = std::max(v, minLen(*k, vertical));
    }
    return v;
}
static void place(Node& n, const R& r) {
    n.r = r;
    if (n.leaf) return;
    const size_t k = n.kids.size();
    const float total = (n.vert ? r.h : r.w) - GAP * (k - 1);
    float fixed = 0, sum = 0;
    for (auto& c : n.kids) {
        if (!n.vert && pinned(*c)) fixed += std::min(g_machinesW, total * 0.6f);
        else sum += c->size;
    }
    float pos = n.vert ? r.y : r.x;
    const float end = n.vert ? r.b() : r.r();
    for (size_t i = 0; i < k; i++) {
        Node& c = *n.kids[i];
        const float len = (!n.vert && pinned(c)) ? std::min(g_machinesW, total * 0.6f)
                                                 : sum > 0 ? (total - fixed) * c.size / sum : 0.f;
        const float next = i + 1 == k ? end : floorf(pos + len + 0.5f);
        place(c, n.vert ? R{r.x, pos, r.w, next - pos} : R{pos, r.y, next - pos, r.h});
        pos = next + GAP;
    }
}

// The arrangement as text, for settings.ini: H(...) and V(...) for splits,
// pane names joined by + for a leaf, each followed by :size.
static std::string layoutText(const Node& n) {
    std::string s;
    if (n.leaf) {
        for (size_t i = 0; i < n.panes.size(); i++) s += (i ? "+" : "") + std::string(kPaneKey[n.panes[i]]);
        if (n.panes.size() > 1) s += "@" + std::to_string(n.active);
    } else {
        s += n.vert ? "V(" : "H(";
        for (size_t i = 0; i < n.kids.size(); i++) s += (i ? "," : "") + layoutText(*n.kids[i]);
        s += ")";
    }
    char b[32];
    snprintf(b, sizeof(b), ":%.5g", n.size);
    return s + b;
}
static std::unique_ptr<Node> parseNode(const char*& p, uint32_t& seen, int depth = 0) {
    if (depth > 12) return nullptr;
    auto n = std::make_unique<Node>();
    if ((*p == 'H' || *p == 'V') && p[1] == '(') {
        n->leaf = false;
        n->vert = *p == 'V';
        p += 2;
        for (;;) {
            auto k = parseNode(p, seen, depth + 1);
            if (!k) return nullptr;
            n->kids.push_back(std::move(k));
            if (*p == ',') { p++; continue; }
            if (*p == ')') { p++; break; }
            return nullptr;
        }
    } else {
        for (;;) {
            int found = -1;
            for (int i = 0; i < P_COUNT && found < 0; i++) {
                const size_t len = strlen(kPaneKey[i]);
                if (strncmp(p, kPaneKey[i], len) == 0 && !isalpha(static_cast<unsigned char>(p[len]))) { found = i; p += len; }
            }
            if (found < 0 || ((seen >> found) & 1)) return nullptr;   // unknown, or the same pane twice
            seen |= 1u << found;
            n->panes.push_back(found);
            if (*p == '+') { p++; continue; }
            break;
        }
        if (n->panes.size() > 1)
            for (int pane : n->panes)
                if (!isList(pane)) return nullptr;   // only the list views share a pane as tabs
        if (*p == '@') {
            char* e = nullptr;
            n->active = static_cast<int>(strtol(p + 1, &e, 10));
            p = e;
        }
    }
    if (*p != ':') return nullptr;
    char* e = nullptr;
    n->size = strtof(p + 1, &e);
    p = e;
    if (!(n->size > 1e-4f && n->size < 1e6f)) return nullptr;
    return n;
}
static std::unique_ptr<Node> parseLayout(const std::string& s) {
    const char* p = s.c_str();
    uint32_t seen = 0;
    std::unique_ptr<Node> n = parseNode(p, seen);
    if (!n || *p || !(seen & (1u << P_MACHINES)) || !normalize(n)) return nullptr;
    return n;
}

// ---- changing the arrangement ----
// Where a pane is to go.
struct Drop {
    int on = -1;     // which pane: beside it, or in exchange for it, or among its tabs; or none, along an edge of the window
    int side = -1;   // of the pane: 0 left, 1 right, 2 above, 3 below, 4 join its tabs, 5 swap; of the window: 6 left,
                     // 7 right, 8 top, 9 bottom. 10: stay in its row or column, as number `on` there. -1: nothing changes
    bool vertical() const { return side == 2 || side == 3 || side == 8 || side == 9; }
    bool after() const { return side == 1 || side == 3 || side == 7 || side == 9; }
    bool operator==(const Drop&) const = default;
};

static std::unique_ptr<Node> copyOf(const Node& n) {
    auto c = std::make_unique<Node>();
    c->leaf = n.leaf;
    c->vert = n.vert;
    c->size = n.size;
    c->panes = n.panes;
    c->active = n.active;
    c->r = n.r;
    for (auto& k : n.kids) c->kids.push_back(copyOf(*k));
    return c;
}

static void insertPane(std::unique_ptr<Node>& root, int pane, const Drop& d) {
    Node* to = d.on >= 0 ? leafOf(*root, d.on) : nullptr;
    if (d.side == 4) {
        to->panes.push_back(pane);
        to->active = static_cast<int>(to->panes.size()) - 1;
        return;
    }
    auto leaf = leafNode({pane});
    const bool vertical = d.vertical(), after = d.after();
    auto pair = [&](std::unique_ptr<Node> old, float size) {
        std::vector<std::unique_ptr<Node>> k;
        k.push_back(std::move(after ? old : leaf));
        k.push_back(std::move(after ? leaf : old));
        return splitNode(vertical, size, std::move(k));
    };
    if (!to) {   // along a whole edge of the window
        leaf->size = 0.3f;
        root->size = 1;
        root = pair(std::move(root), 1);
        return;
    }
    size_t idx = 0;
    Node* parent = parentOf(*root, to, idx);
    if (parent && parent->vert == vertical) {
        if (!vertical && pinned(*to)) {
            // The neighbour keeps its own width; the newcomer gets an average share of the rest.
            float sum = 0;
            int n = 0;
            for (auto& k : parent->kids)
                if (!pinned(*k)) { sum += k->size; n++; }
            leaf->size = n ? sum / n : 1.f;
        } else {
            // It takes half of its neighbour's place. The machine list has a width of its own, and takes only that.
            const bool own = pane == P_MACHINES && !vertical && to->r.w > 0;
            leaf->size = to->size * 0.5f;
            to->size *= own ? std::max(0.25f, 1 - (g_machinesW + GAP) / to->r.w) : 0.5f;
        }
        parent->kids.insert(parent->kids.begin() + idx + (after ? 1 : 0), std::move(leaf));
        return;
    }
    std::unique_ptr<Node>& slot = parent ? parent->kids[idx] : root;
    const float size = slot->size;
    slot->size = 1;
    slot = pair(std::move(slot), size);
}

static void removePane(Node& root, int pane) {
    if (Node* l = leafOf(root, pane)) {
        const int at = static_cast<int>(std::find(l->panes.begin(), l->panes.end(), pane) - l->panes.begin());
        l->panes.erase(l->panes.begin() + at);
        if (l->active >= at) l->active--;   // the tab to its left takes over
        l->active = std::clamp(l->active, 0, std::max(0, static_cast<int>(l->panes.size()) - 1));
    }
}

// The machine list's column is as wide as the user made it, whatever its share
// says. Written down as a share, that width stays should the list leave it.
static void keepWidths(Node& n) {
    if (n.leaf) return;
    float len = 0, sum = 0;
    for (auto& k : n.kids)
        if (!pinned(*k)) { len += k->r.w; sum += k->size; }
    for (auto& k : n.kids) {
        if (!n.vert && len > 0 && pinned(*k)) k->size = k->r.w * sum / len;
        keepWidths(*k);
    }
}

// Move a pane there; with group, all the tabs it shares its place with.
static void applyDrop(std::unique_ptr<Node>& root, int pane, bool group, const Drop& d) {
    Node* src = leafOf(*root, pane);
    Node* to = d.on >= 0 && d.side < 6 ? leafOf(*root, d.on) : nullptr;
    if (!src || d.side < 0 || (d.side < 6 && !to)) return;
    if (d.side == 5) {
        std::swap(src->panes, to->panes);
        std::swap(src->active, to->active);
        return;
    }
    const std::vector<int> all = group ? src->panes : std::vector<int>{pane};
    // Within its own row or column it only changes places with its neighbours, and every size stays what it was.
    size_t from = 0, at = 0;
    Node* row = parentOf(*root, src, from);
    if (row && d.side != 4 && all.size() == src->panes.size() &&
        (d.side == 10 || (row->vert == d.vertical() && row == (to ? parentOf(*root, to, at) : root.get())))) {
        std::unique_ptr<Node> leaf = std::move(row->kids[from]);
        row->kids.erase(row->kids.begin() + from);
        if (d.side == 10) at = d.on;
        else if (!to) at = d.after() ? row->kids.size() : 0;
        else at = at - (at > from ? 1 : 0) + (d.after() ? 1 : 0);
        row->kids.insert(row->kids.begin() + std::min(at, row->kids.size()), std::move(leaf));
        return;
    }
    if (d.side == 10) return;
    // The pane goes first; the tabs it shared its place with follow it.
    for (int p : all) removePane(*root, p);
    insertPane(root, pane, d);
    if (Node* now = leafOf(*root, pane)) {
        for (int p : all)
            if (p != pane) now->panes.push_back(p);
        std::sort(now->panes.begin(), now->panes.end());   // tabs keep their usual order
        now->active = static_cast<int>(std::find(now->panes.begin(), now->panes.end(), pane) - now->panes.begin());
    }
    normalize(root);
}

// Put a hidden pane back somewhere sensible: a list view joins the other
// lists, anything else takes half of the largest pane.
static void showPane(int pane) {
    if (!g_root || leafOf(pane)) return;
    std::vector<Node*> ls;
    leavesOf(*g_root, ls);
    Drop d;
    float best = -1;
    for (Node* l : ls)
        if (isList(pane) && isList(l->panes[0])) { d = {l->panes[0], 4}; break; }
    // A graph goes among the graphs if there are any; failing that, beside whatever is largest.
    for (int pass = 0; pass < 2 && d.on < 0; pass++)
        for (Node* l : ls) {
            if (pinned(*l) || (pass == 0 && isList(l->panes[0]) != isList(pane))) continue;
            const float area = l->r.w * l->r.h;
            if (area > best) { best = area; d = {l->panes[0], l->r.w > l->r.h * 1.4f ? 1 : 3}; }
        }
    if (d.on < 0) d.side = 7;
    insertPane(g_root, pane, d);
    normalize(g_root);
    g_layoutRev++;
}
static void hidePane(int pane) {
    if (pane == P_MACHINES || !leafOf(pane)) return;
    removePane(*g_root, pane);
    normalize(g_root);
    g_layoutRev++;
}

// A pane being moved, or a gap being dragged.
static struct {
    int kind = 0;           // 0 nothing, 1 a gap, 2 a pane's heading is held, 3 a pane is on the move
    Node* node = nullptr;   // gap: the split it belongs to,
    size_t index = 0;       //      between this child and the next
    float start = 0, a = 0, b = 0;
    int pane = -1;
    bool group = false;     // every tab of the pane's leaf moves with it
    float px = 0, py = 0;   // where the button went down,
    float handle = 0;       // and the left edge of the heading or the tab it went down on
    int edge = -1;          // the edge of the window that was at, if any: it does not count until the pointer has left it
    Drop to;                // what the others have made room for,
    Drop next;              // where the pointer is now,
    double since = 0;       // and since when
    std::unique_ptr<Node> preview;   // the arrangement as it will be if the pane is let go now; none: as it is
} g_drag;

// ---- panes in motion ----
// While a pane is being moved, the others show what letting go of it would come
// to: each glides from where it is to where it would then be.
struct Glide {
    float at[4] = {}, v[4] = {};   // left, top, right and bottom, and how fast each is moving
    uint32_t frame = 0;            // when it was last on screen

    void set(const R& r) {
        const float e[4] = {r.x, r.y, r.r(), r.b()};
        std::copy(e, e + 4, at);
        std::fill(v, v + 4, 0.f);
    }
    // One frame closer: a spring that comes to rest without overshooting. False once it is there.
    bool step(const R& to, float dt) {
        const float e[4] = {to.x, to.y, to.r(), to.b()}, k = 30.f, fade = expf(-k * dt);
        bool moving = false;
        for (int i = 0; i < 4; i++) {
            const float d = at[i] - e[i], c = v[i] + k * d;
            at[i] = e[i] + (d + c * dt) * fade;
            v[i] = (v[i] - k * c * dt) * fade;
            moving = moving || fabsf(at[i] - e[i]) > 0.5f || fabsf(v[i]) > 20.f;
        }
        if (!moving) set(to);
        return moving;
    }
    // On whole pixels, so that a pane's border and the text in it move as one.
    R rect() const {
        auto px = [](float f) { return floorf(f * G.scale + 0.5f) / G.scale; };
        return {px(at[0]), px(at[1]), px(at[2] - at[0]), px(at[3] - at[1])};
    }
};
static Glide g_glide[P_COUNT];

// The pane in hand: drawn above everything else, under the pointer, and once it is let go, on its way into its place.
static struct {
    Node leaf;               // the pane, and the tabs that come along. No panes: there is nothing in hand
    float ox = 0, fx = 0;    // the pointer holds it this far from its left edge, plus this share of its width,
    float oy = 0;            // and this far from its top
    float mx = 0, my = 0;    // where the pointer was a frame ago
    float shown = 0;         // 0..1: how far its frame, and the mark on the place kept for it, have faded in
    Glide spot;              // that mark
    bool on = false;         // panes may still be on their way
    bool still = false;      // Windows is set not to animate: everything goes to its place at once
} g_hand;

// A pane's heading doubles as its handle. With group, the handle moves all the
// tabs that share the pane; a single tab is pulled out by its own title.
static void grip(int pane, const R& r, bool group = false, bool hint = true) {
    if (g_pass != 1 || g_drag.kind != 0) return;
    if (hint && hover(r)) {
        Dyn dyn;
        for (int i = -1; i <= 1; i++) rfill({r.x + r.w * 0.5f + i * 7.f - 1.5f, r.y + 3, 3, 3}, 1.5f, col(0xFFFFFF, 0.16f));
    }
    for (auto& c : in.clicks)
        if (c.button == 0 && r.has(c.x, c.y) && !g_block) {
            g_drag.kind = 2;
            g_drag.pane = pane;
            g_drag.group = group;
            g_drag.px = c.x;
            g_drag.py = c.y;
            g_drag.handle = r.x;
            break;   // the click itself is left for whatever else sits in the heading (a tab)
        }
}

// Which edge of the window the pane in hand is at, numbered as in Drop; -1: none.
static int edgeAt(float mx, float my) {
    const R& a = g_root->r;
    if (g_root->leaf) return -1;
    return mx < a.x + 14 ? 6 : mx > a.r() - 14 ? 7 : my - g_hand.oy < a.y - 34 ? 8 : my > a.b() - 14 ? 9 : -1;
}

// Moved this far along its own row or column, where does a pane belong? It
// changes places with a neighbour once it covers half of it.
static Drop amongNeighbours(const Node& row, size_t from, float by) {
    auto start = [&](size_t i) { return row.vert ? row.kids[i]->r.y : row.kids[i]->r.x; };
    auto end = [&](size_t i) { return row.vert ? row.kids[i]->r.b() : row.kids[i]->r.r(); };
    size_t to = from;
    if (by > 0) while (to + 1 < row.kids.size() && end(from) + by > (start(to + 1) + end(to + 1)) * 0.5f) to++;
    else while (to > 0 && start(from) + by < (start(to - 1) + end(to - 1)) * 0.5f) to--;
    return to == from ? Drop{} : Drop{static_cast<int>(to), 10};
}

// What letting go of the pane here would come to. It goes by where everything
// was when the pane was picked up: the places to choose from must not move off
// because the others make room for the one that was chosen.
static Drop dropTarget(float mx, float my) {
    const Node* src = leafOf(g_drag.pane);
    if (!src || !R{-24, 0, G.W + 48, G.H + 24}.has(mx, my)) return {};
    if (const int edge = edgeAt(mx, my); edge >= 0 && edge != g_drag.edge) return {-1, edge};
    // A pane hangs from its heading, so what it is over is what its heading is over.
    const float top = my - g_hand.oy;
    std::vector<Node*> ls;
    leavesOf(*g_root, ls);
    const Node* best = src;
    float bestD = 1e9f;
    for (const Node* l : ls) {
        const float dx = std::max({l->r.x - mx, 0.f, mx - l->r.r()}), dy = std::max({l->r.y - GAP - (top + 20), 0.f, top + 20 - l->r.b()});
        if (dx + dy < bestD) { bestD = dx + dy; best = l; }
    }
    const R& r = best->r;
    const bool alone = g_drag.group || src->panes.size() == 1;
    const bool level = top > r.y - 18 && top < r.y + 44;   // heading beside heading
    size_t from = 0, at = 0;
    Node* row = parentOf(*g_root, src, from);
    if (alone && !row) return {};

    int other = -1;   // one of the panes there that is not the one being moved
    bool lists = isList(g_drag.pane);
    for (int p : best->panes) {
        if (p != g_drag.pane) other = p;
        lists = lists && isList(p);
    }
    if (lists && my < r.y + 38 && (!alone || top > r.y - 18)) {   // in a row of tabs
        if (best != src) return {other, 4};
        if (!alone) return {};
    }
    Drop along;
    const bool neighbour = alone && best != src && row == parentOf(*g_root, best, at);
    if (alone) {
        along = amongNeighbours(*row, from, row->vert ? my - g_drag.py : mx - g_drag.px);
        if (best == src) return along;
        for (auto& k : row->kids)
            if (level && k->r.y == r.y && leafOf(*k, best->panes[0])) return along;
    }

    // Beside it, or in its place? A pane goes where it would have to move least; a tab is so small that it goes by the pointer.
    const float x = (mx - r.x) / std::max(1.f, r.w), y = ((alone ? top : my) - r.y) / std::max(1.f, r.h);
    const float away[4] = {x, 1 - x, y, 1 - y};
    float zone[4] = {0.27f, 0.27f, 0.27f, 0.27f};
    if (alone) {
        // Lying squarely over it, it would have the pointer at this share of the width.
        const float held = 0.5f + (g_hand.fx - 0.5f) * std::min(1.f, src->r.w / std::max(1.f, r.w));
        const bool tall = r.h > src->r.h * 1.6f;   // there is room for it above, and in the middle
        zone[0] = std::max(0.05f, held - 0.2f);
        zone[1] = std::max(0.05f, 0.8f - held);
        zone[2] = tall ? 0.15f : 0.f;
        zone[3] = tall ? 0.55f : 0.65f;
        if (neighbour) zone[row->vert ? 2 : 0] = zone[row->vert ? 3 : 1] = 0;
    }
    int side = -1;
    float most = 0;
    for (int i = 0; i < 4; i++)
        if (zone[i] > 0 && 1 - away[i] / zone[i] > most) { most = 1 - away[i] / zone[i]; side = i; }
    if (alone && top <= r.y - 18) {
        if (neighbour && row->vert) return along;
        side = 2;
    }
    if (side < 0) {
        if (neighbour) return along;
        if (best == src) return {};
        side = lists ? 4 : alone ? 5 : static_cast<int>(std::min_element(away, away + 4) - away);
    }
    return other < 0 ? Drop{} : Drop{other, side};
}

// The same, except that what is on show stays until the pointer is clearly past its edge.
static Drop dropAt(float mx, float my) {
    const Drop d = dropTarget(mx, my);
    const float slack = 6;
    if (d == g_drag.to || dropTarget(mx - slack, my) == g_drag.to || dropTarget(mx + slack, my) == g_drag.to ||
        dropTarget(mx, my - slack) == g_drag.to || dropTarget(mx, my + slack) == g_drag.to)
        return g_drag.to;
    return d;
}

// The pane comes off the page: from here on it goes where the pointer goes.
static void pickUp(double now) {
    const Node* src = leafOf(g_drag.pane);
    if (!src) { g_drag.kind = 0; return; }
    const bool whole = g_drag.group || src->panes.size() == 1;
    g_drag.kind = 3;
    g_drag.to = g_drag.next = {};
    g_drag.since = now;
    g_drag.preview.reset();
    std::copy(std::begin(g_scrollTarget), std::end(g_scrollTarget), g_scrollKept);

    Node& card = g_hand.leaf;
    card.panes = whole ? src->panes : std::vector<int>{g_drag.pane};
    card.active = whole ? src->active : 0;
    // A tab comes out by its title, which sits 8 inside the tab and 16 inside a pane.
    const R from = whole ? src->at : R{g_drag.handle - 8, src->at.y, 100, 40};
    g_hand.ox = whole ? 0 : g_drag.px - from.x;
    g_hand.fx = whole ? (g_drag.px - from.x) / std::max(1.f, from.w) : 0;
    g_hand.oy = g_drag.py - from.y;
    g_drag.edge = edgeAt(g_drag.px, g_drag.py);
    g_hand.mx = g_drag.px;
    g_hand.my = g_drag.py;
    g_hand.shown = 0;
    g_hand.spot.set(src->r);
    g_glide[card.panes[card.active]].set(from);
    BOOL animate = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animate, 0);
    g_hand.still = !animate;
    g_hand.on = true;
}

// Once a frame, before anything is placed: follow the mouse while something is
// being dragged, and finish when the button comes up.
static void updateDrag(bool modalOpen, double now) {
    // A place that is only passed over may be too tall for a list to stay scrolled as it was: that must not last.
    if (g_drag.kind == 3) std::copy(std::begin(g_scrollKept), std::end(g_scrollKept), g_scrollTarget);
    if (!g_root) { g_drag.kind = 0; return; }
    if (modalOpen) { g_drag.kind = 0; return; }
    for (int k : in.keys)
        if (k == VK_ESCAPE) g_drag.kind = 0;
    if (g_drag.kind == 3 && in.lost) g_drag.kind = 0;   // nobody let go of it: it goes back
    if (g_drag.kind == 1) {
        Node& n = *g_drag.node;
        Node &ka = *n.kids[g_drag.index], &kb = *n.kids[g_drag.index + 1];
        const float d = (n.vert ? in.my : in.mx) - g_drag.start;
        const float lo = minLen(ka, n.vert), hi = g_drag.a + g_drag.b - minLen(kb, n.vert);
        const float a = hi >= lo ? std::clamp(g_drag.a + d, lo, hi) : g_drag.a;
        ka.size = a;
        kb.size = g_drag.a + g_drag.b - a;
        if (!n.vert && pinned(ka)) g_machinesW = ka.size;
        if (!n.vert && pinned(kb)) g_machinesW = kb.size;
        if (!in.down) {
            g_drag.kind = 0;
            g_layoutRev++;
            if (fabsf(a - g_drag.a) > 2) usage::did(usage::Did::ResizePane);
        }
    } else if (g_drag.kind == 2) {
        if (!in.down) g_drag.kind = 0;
        else if (fabsf(in.mx - g_drag.px) + fabsf(in.my - g_drag.py) > 7) pickUp(now);
    } else if (g_drag.kind == 3) {
        if (edgeAt(in.mx, in.my) != g_drag.edge) g_drag.edge = -1;
        const Drop d = dropAt(in.mx, in.my);
        if (d != g_drag.next) { g_drag.next = d; g_drag.since = now; }
        // The others make room once the pointer has been there for a moment, not for every place it passes over on its way.
        if (d != g_drag.to && (!in.down || now - g_drag.since > 0.06)) {
            g_drag.to = d;
            g_drag.preview = copyOf(*g_root);
            keepWidths(*g_drag.preview);
            const std::string before = layoutText(*g_drag.preview);
            applyDrop(g_drag.preview, g_drag.pane, g_drag.group, d);
            if (layoutText(*g_drag.preview) == before) g_drag.preview.reset();   // that is where it is already
            g_layoutRev++;
        }
        if (!in.down) {
            // What was on show is how it stays.
            if (g_drag.preview) {
                g_root = std::move(g_drag.preview);
                usage::layoutChanged("moved", paneView(g_drag.pane));
            }
            g_drag.kind = 0;
            g_layoutRev++;
        }
    }
}

// Work out where each pane is drawn in this frame: in its place, or on its way
// there. The pane in hand goes with the pointer, as large as the place it would
// get; where it would become a tab, only its heading is left of it.
static void movePanes(const std::vector<Node*>& leaves, float headingW, float dt) {
    static R area;
    std::vector<int>& hand = g_hand.leaf.panes;
    const bool held = g_drag.kind == 3 && !hand.empty();
    // At once, without gliding, when the window changed size, and under a click: that has to find everything in its place.
    const R& all = g_root->r;
    const bool jump = !g_hand.on || g_hand.still || (!held && !in.clicks.empty()) ||
                      all.x != area.x || all.y != area.y || all.w != area.w || all.h != area.h;
    area = all;

    Node* home = nullptr;   // where the pane in hand will be
    bool moving = false;
    for (Node* l : leaves) {
        int other = -1;     // one of its panes that is not in hand: those know where it was
        for (int p : l->panes) {
            if (std::find(hand.begin(), hand.end(), p) == hand.end()) other = p;
            else home = l;
        }
        l->at = l->r;
        l->moving = false;
        l->kept = other < 0;
        if (l->kept) continue;
        Glide g = g_glide[other];
        if (!jump && g.frame + 1 == G.frame && g.step(l->r, dt)) {
            l->moving = moving = true;
            l->at = g.rect();
        } else {
            g.set(l->r);
        }
        g.frame = G.frame;
        for (int p : l->panes)
            if (std::find(hand.begin(), hand.end(), p) == hand.end()) g_glide[p] = g;
    }
    if (hand.empty()) { g_hand.on = moving; return; }

    const bool tab = home && !home->kept;   // it shares that place with others
    if (!home || (!held && tab)) {          // let go, as one of the tabs there
        hand.clear();
        g_hand.on = moving;
        return;
    }
    Glide& g = g_glide[hand[g_hand.leaf.active]];
    R to = home->r;
    if (held) {
        to.w = tab ? headingW : std::max(to.w, 150.f);
        to.h = tab ? 40.f : std::max(to.h, 96.f);
        const float dx = in.mx - g_hand.mx, dy = in.my - g_hand.my;
        g.at[0] += dx; g.at[2] += dx;
        g.at[1] += dy; g.at[3] += dy;
        g_hand.mx = in.mx;
        g_hand.my = in.my;
        to.x = in.mx - std::min(g_hand.ox + g_hand.fx * to.w, to.w - 12);
        to.y = in.my - std::min(g_hand.oy, to.h - 12);
    }
    const bool going = g_hand.leaf.moving = !jump && g.step(to, dt);
    if (!going) g.set(to);
    g.frame = G.frame;
    g_hand.leaf.r = home->r;
    g_hand.leaf.at = g.rect();
    if (jump) g_hand.spot.set(home->r);
    else g_hand.spot.step(home->r, dt);
    g_hand.shown += ((held ? 1.f : 0.f) - g_hand.shown) * (jump ? 1.f : 1.f - expf(-dt * 20.f));
    if (!held && !going) {   // it is in its place
        hand.clear();
        home->kept = false;
    }
    g_hand.on = held || going || moving;
}

// The gaps between panes: highlight under the mouse, and start a resize on a press.
static void gaps(Node& n, int& cursor) {
    if (n.leaf) return;
    for (size_t i = 0; i + 1 < n.kids.size(); i++) {
        const R& a = n.kids[i]->r;
        const R hit = n.vert ? R{n.r.x, a.b(), n.r.w, GAP} : R{a.r(), n.r.y, GAP, n.r.h};
        const bool active = g_drag.kind == 1 && g_drag.node == &n && g_drag.index == i;
        if (active || (g_drag.kind == 0 && hover(hit))) {
            Dyn dyn;
            cursor = n.vert ? 2 : 1;
            const R line = n.vert ? R{hit.x + 8, hit.y + GAP * 0.5f - 1, hit.w - 16, 2} : R{hit.x + GAP * 0.5f - 1, hit.y + 8, 2, hit.h - 16};
            rfill(line, 1, acc(pal::cpu, active ? 0.9f : 0.45f, 0.3f));
        }
        if (g_drag.kind == 0 && clicked(hit)) {
            // From here on the children's sizes are their lengths in pixels, so the two
            // neighbours can trade length while the rest stay exactly as they are.
            for (auto& k : n.kids) k->size = std::max(1.f, n.vert ? k->r.h : k->r.w);
            g_drag.kind = 1;
            g_drag.node = &n;
            g_drag.index = i;
            g_drag.start = n.vert ? in.my : in.mx;
            g_drag.a = n.kids[i]->size;
            g_drag.b = n.kids[i + 1]->size;
        }
    }
    for (auto& k : n.kids) gaps(*k, cursor);
}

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
    // In a narrow pane the big readout gives way to the title: a smaller size
    // first, and if that does not fit either it takes the place of the second line.
    const float titleW = std::min(textW(F_TITLE, title), r.w - 32);
    float bw = big.empty() ? 0 : textW(bigFont, big);
    if (bw && bigFont == F_BIG && bw > r.w - 32 - titleW - 12) {
        bigFont = F_MED;
        bw = textW(bigFont, big);
    }
    const bool bigBelow = bw && bw > r.w - 32 - titleW - 12;
    if (bigBelow) bw = 0;
    float room = r.w - 32 - (bw ? bw + 14 : 0);
    float tw = text(r.x + 16, r.y + 12, F_TITLE, acc(accent, 1.f, 0.25f), fit(F_TITLE, title, r.w - 32));
    if (room - tw - 10 >= 40) text(r.x + 16 + tw + 10, r.y + 12, F_SMALL, col(pal::dim), fit(F_SMALL, sub, room - tw - 10));
    if (bigBelow) text(r.x + 16, r.y + 31, F_SMALL, acc(accent, 1.f, 0.25f), fit(F_SMALL, big, room));
    else text(r.x + 16, r.y + 31, F_SMALL, col(pal::dim), fit(F_SMALL, stats, room));
    if (bw) text(r.r() - 16, r.y + (bigFont == F_BIG ? 7 : 16), bigFont, acc(accent, 1.f, 0.35f), big, 2);
    return {r.x + 12, r.y + 58, r.w - 24, std::max(8.f, r.h - 70)};
}

static uint64_t gkey(const Host& h, int slot, int variant = 0) {
    return (uint64_t(h.id) << 32) | (uint64_t(slot) << 8) | uint64_t(variant);
}

// ------------------------------------------------------ in-app dialogs ----
// Adding and removing machines happens in the app's own UI. A dialog is drawn
// entirely in the per-frame pass, so it sits above the graphs, which keep
// running dimmed underneath.
enum { M_NONE, M_ADD, M_REMOVE, M_PURGE, M_SETTINGS, M_USAGE, M_UPDATES };
constexpr wchar_t kVersion[] = L"" FARSIGHT_VERSION;

static bool isElevated() {
    static const bool yes = [] {
        HANDLE t = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return false;
        TOKEN_ELEVATION e{};
        DWORD n = 0;
        const bool ok = GetTokenInformation(t, TokenElevation, &e, sizeof(e), &n) && e.TokenIsElevated;
        CloseHandle(t);
        return ok;
    }();
    return yes;
}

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
    int purgeId = 0;             // clear standby memory: which machine, and what was on show when asked
    std::wstring purgeName;
    double purgeBytes = 0;
    bool purgeCan = false, purgeOther = false;   // it may be done there; it is not this PC
    double openedAt = 0;         // adding a machine: since when, which commands were copied on the way,
    bool sshCopied = false, winrmCopied = false, refused = false;   // and whether a name was turned down
} g_modal;
static std::atomic<int> g_copied{0};      // window thread -> UI: the clipboard now holds a setup command
static std::atomic<int> g_askRemove{0};   // window thread -> UI: ask before removing this machine

static std::vector<std::wstring> wrapText(int font, const std::wstring& s, float maxW);

// What a detailed start-up event says about how Farsight is set up: counts and
// choices only, never a machine's name or address. Call with g_mu held.
static telemetry::Props usageExtras() {
    int remote = 0, ssh = 0, winrm = 0;
    for (auto& h : g_hosts) {
        if (h->local || g_demo) continue;
        remote++;
        const Transport p = h->pref.load();
        ssh += p == Transport::Ssh;
        winrm += p == Transport::WinRm;
    }
    int hidden = 0;
    const uint32_t shown = g_root ? shownPanes() : ~0u;
    for (int p = P_CPU; p < P_COUNT; p++) hidden += !((shown >> p) & 1);
    using usage::Setting;
    telemetry::Props p;
    p.b("demo", g_demo)
        .b("elevated", isElevated())
        .n("machines", remote)
        .s("other_pcs", g_demo ? telemetry::Word("demo") : usage::howMany(remote))
        .n("machines_ssh_only", ssh)
        .n("machines_winrm_only", winrm)
        .s("sample_rate", usage::word(Setting::SampleRate, g_rateIdx))
        .s("time_window", usage::word(Setting::TimeWindow, g_windowIdx))
        .b("hdr_display", G.hdr)
        .s("hdr", usage::word(Setting::HdrLevel, g_hdrLevel))
        .s("processors", usage::word(Setting::Processors, g_coresView))
        .s("health_chips", usage::word(Setting::HealthChips, g_chipLevel))
        .b("custom_layout", g_root && layoutText(*g_root) != layoutText(*defaultLayout()))
        .b("update_check", update::automatic())
        .n("panes_hidden", hidden);
    static constexpr telemetry::Word names[P_COUNT] = {"machines_hidden", "cpu_hidden", "processors_hidden", "memory_hidden", "gpu_hidden", "disks_hidden",
                                                       "network_hidden", "processes_hidden", "files_hidden", "connections_hidden", "health_hidden"};
    for (int k = P_CPU; k < P_COUNT; k++)
        if (!((shown >> k) & 1)) p.b(names[k], true);
    return p;
}

static void openAdd() {
    g_modal.kind = M_ADD;
    g_modal.name = TextField{};
    g_modal.via = 0;
    g_modal.error.clear();
    g_modal.copied = 0;
    g_modal.openedAt = nowSec();
    g_modal.sshCopied = g_modal.winrmCopied = g_modal.refused = false;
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

// ------------------------------------------------------------- updates ----
// A newer version is offered in a bar along the bottom; Settings has an Updates
// dialog with the switch for the daily check. The work is in update.cpp.
static bool g_restart = false;        // window thread: a new version is in place; start it once settings are saved
static std::wstring g_updatedFrom;    // --updated=: this run replaced that version (a note until it is dismissed)
static int64_t g_updateHiddenAt = -1; // "Not now": the bar stays away until a later check finds the version again

// "today at 14:05", "yesterday at 09:12", "on 3 Dec at 14:05", as this PC writes times.
static std::wstring whenStr(int64_t unixSec) {
    const uint64_t t = (static_cast<uint64_t>(unixSec) + 11644473600ull) * 10000000ull;
    const FILETIME ft{static_cast<DWORD>(t), static_cast<DWORD>(t >> 32)};
    SYSTEMTIME utc{}, st{}, now{};
    FileTimeToSystemTime(&ft, &utc);
    if (!SystemTimeToTzSpecificLocalTime(nullptr, &utc, &st)) st = utc;
    GetLocalTime(&now);
    auto day = [](const SYSTEMTIME& s) {
        FILETIME f{};
        SystemTimeToFileTime(&s, &f);
        return static_cast<int64_t>(((static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime) / 864000000000ull);
    };
    wchar_t clock[32] = L"", date[32] = L"";
    GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &st, nullptr, clock, 32);
    const int64_t ago = day(now) - day(st);
    if (ago == 0) return std::wstring(L"today at ") + clock;
    if (ago == 1) return std::wstring(L"yesterday at ") + clock;
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, L"d MMM", date, 32, nullptr);
    return std::wstring(L"on ") + date + L" at " + clock;
}

// A note from the updater as a sentence of its own.
static std::wstring sentence(std::wstring s) {
    if (s.empty()) return s;
    s[0] = towupper(s[0]);
    if (s.back() != L'.') s += L'.';
    return s;
}

// Where updating stands, in a line.
static std::wstring updateLine(const update::Status& u) {
    using update::Phase;
    switch (u.phase) {
        case Phase::Off: return u.note;
        case Phase::Idle: return u.checkedAt ? L"Last checked " + whenStr(u.checkedAt) + L"." : L"Not checked yet.";
        case Phase::Checking: return L"Asking GitHub for the latest release\x2026";
        case Phase::Latest: return L"Farsight " + u.current + L" is the latest version. Checked " + whenStr(u.checkedAt) + L".";
        case Phase::CheckFailed: return L"Could not check for updates: " + u.note + L".";
        case Phase::Available:
            return L"Farsight " + u.latest + L" is available" + (u.published.empty() ? std::wstring() : L", released " + u.published) +
                   L". You have " + u.current + L".";
        case Phase::Downloading:
            return fmt(L"Downloading Farsight %s\x2026 %d%%", u.latest.c_str(), static_cast<int>(u.progress * 100 + 0.5));
        case Phase::Installing: return L"Checking the download and putting Farsight " + u.latest + L" in place\x2026";
        case Phase::Restarting: return L"Restarting with Farsight " + u.latest + L"\x2026";
        case Phase::Failed: return L"Farsight " + u.latest + L" could not be installed: " + u.note + L". This copy is unchanged.";
    }
    return {};
}

static bool updateBarShown(const update::Status& u) {
    using update::Phase;
    switch (u.phase) {
        case Phase::Available:
        case Phase::Failed: return u.checkedAt != g_updateHiddenAt;
        case Phase::Downloading:
        case Phase::Installing:
        case Phase::Restarting: return true;
        default: return !g_updatedFrom.empty();
    }
}

// The bar along the bottom: a newer version, its download, or (on the first run
// after an update) a note that it happened.
static void updateBar(const R& bar, const update::Status& u) {
    using update::Phase;
    rfill(bar, 12, col(pal::panel));
    rstroke(bar, 12, acc(pal::ok, 0.45f, 0.15f));
    float right = bar.r() - 12;
    auto btn = [&](const wchar_t* label, int style = 0) {   // laid out from the right-hand end leftwards
        const float w = std::max(100.f, textW(style ? F_BOLD : F_BODY, label) + 32);
        const R r{right - w, bar.y + 8, w, 32};
        right = r.x - 8;
        return button(r, label, style);
    };
    std::wstring title, sub;
    D2D1_COLOR_F subColor = col(pal::dim);
    switch (u.phase) {
        case Phase::Available:
        case Phase::Failed: {
            const bool failed = u.phase == Phase::Failed;
            title = failed ? L"Farsight " + u.latest + L" could not be installed"
                           : L"Farsight " + u.latest + L" is available. You have " + u.current + L".";
            if (failed) {
                sub = sentence(u.note) + L" This copy is unchanged.";
                subColor = acc(pal::bad, 1.f);
            } else if (!u.canInstall) {
                sub = u.note;
                subColor = acc(pal::warn, 1.f);
            } else {
                sub = L"Install update downloads it, checks it against the checksum published with it and restarts Farsight. "
                      L"Your machines and settings carry over.";
            }
            if (btn(L"Not now")) {
                g_updateHiddenAt = u.checkedAt;
                usage::did(usage::Did::UpdateNotNow);
            }
            if (!u.canInstall) {
                if (btn(L"Download page", 1)) {
                    post(new UiReq{REQ_OPEN_URL, 0, 0, u.notesUrl});
                    usage::did(usage::Did::ReleasePage);
                }
            } else {
                if (btn(failed ? L"Release page" : L"What's new")) {
                    post(new UiReq{REQ_OPEN_URL, 0, 0, u.notesUrl});
                    usage::did(failed ? usage::Did::ReleasePage : usage::Did::WhatsNew);
                }
                if (btn(failed ? L"Try again" : L"Install update", 1)) {
                    update::install();
                    usage::did(usage::Did::InstallUpdate);
                }
            }
            break;
        }
        case Phase::Downloading:
        case Phase::Installing:
        case Phase::Restarting: {
            title = updateLine(u);
            sub = L"Farsight restarts by itself when the new version is in place. Your machines and settings carry over.";
            const float track = bar.w - 32, part = u.phase == Phase::Downloading ? static_cast<float>(u.progress) : 1.f;
            fill({bar.x + 16, bar.b() - 7, track, 3}, col(pal::track));
            fill({bar.x + 16, bar.b() - 7, track * part, 3}, acc(pal::ok, 0.9f, 0.3f));
            break;
        }
        default: {   // the first run after an update
            title = L"Farsight is now " + u.current + L".";
            sub = L"Updated from " + g_updatedFrom + L". Your machines, settings and sign-ins carried over.";
            if (btn(L"What's new")) {
                post(new UiReq{REQ_OPEN_URL, 0, 0, update::notesUrl(u.current)});
                usage::did(usage::Did::WhatsNew);
            }
            if (btn(L"OK", 1)) g_updatedFrom.clear();
            break;
        }
    }
    const float tw = right - 8 - (bar.x + 16);
    text(bar.x + 16, bar.y + 6, F_BOLD, col(pal::text), fit(F_BOLD, title, tw));
    text(bar.x + 16, bar.y + 26, F_SMALL, subColor, fit(F_SMALL, sub, tw));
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

    if (g_modal.kind == M_PURGE) {
        // Windows only lets an administrator do this. That is always the case
        // on a remote machine that offers it; this PC may need a restart first.
        const bool can = g_modal.purgeCan;
        R box{(G.W - 500) * 0.5f, std::max(20.f, (G.H - (can ? 228.f : 258.f)) * 0.5f - 20), 500, can ? 228.f : 258.f};
        rfill(box, 14, col(0x0F131B));
        rstroke(box, 14, col(0x2A3550));
        text(box.x + 26, box.y + 22, F_MED, col(pal::text),
             fit(F_MED, L"Clear standby memory on " + g_modal.purgeName + L"?", box.w - 52));
        float y = box.y + 60;
        auto line = [&](const std::wstring& s, const D2D1_COLOR_F& c) {
            text(box.x + 26, y, F_BODY, c, s);
            y += 22;
        };
        line(bytesStr(g_modal.purgeBytes) + L" of cached file data will be dropped from memory.", col(pal::dim));
        line(L"Nothing is lost: it is read from disk again when next needed,", col(pal::dim));
        line(L"so that machine can be slower for a while. Standby memory", col(pal::dim));
        line(L"already counts as available, so programs gain no extra room.", col(pal::dim));
        if (!can) {
            y += 8;
            line(L"Farsight has to be running as administrator to do this here.", acc(pal::warn, 1.f));
        }
        const float okW = can ? 116.f : 216.f;
        R ok{box.r() - 26 - okW, box.b() - 24 - 36, okW, 36};
        R cancel{ok.x - 10 - 116, ok.y, 116, 36};
        bool yes = button(ok, can ? L"Clear" : L"Restart as administrator", 1) || (enter && can);
        bool no = button(cancel, L"Cancel") || esc;
        if (yes && can) post(new UiReq{REQ_PURGE, g_modal.purgeId});
        else if (yes) postElevate("standby");
        else if (no) usage::standbyCleared(can ? telemetry::Word("cancelled") : telemetry::Word("needs_admin"), g_modal.purgeOther);
        if (yes || no) g_modal.kind = M_NONE;
        return;
    }

    if (g_modal.kind == M_SETTINGS) {
        const float bh = std::min(632.f, G.H - 24);   // room for two rows of panes
        R box{(G.W - 640) * 0.5f, (G.H - bh) * 0.5f, 640, bh};
        rfill(box, 14, col(0x0F131B));
        rstroke(box, 14, col(0x2A3550));
        const float x0 = box.x + 28, w = box.w - 56;
        float y = box.y + 22;
        text(x0, y, F_MED, col(pal::text), L"Settings");
        y += 40;
        auto section = [&](const wchar_t* title) {
            const float tw = text(x0, y, F_TITLE, col(pal::faint), title);
            fill({x0 + tw + 10, y + 8, w - tw - 10, 1}, col(pal::border));
            y += 26;
        };
        auto choice = [&](const wchar_t* label, const std::vector<std::wstring>& items, int cur, const std::wstring& hint) {
            text(x0, y + 6, F_BODY, col(pal::dim), label);
            float endX = 0;
            const int v = segmentedAt(x0 + 150, y, items, cur, endX);
            text(endX + 12, y + 7, F_SMALL, col(pal::faint), fit(F_SMALL, hint, x0 + w - endX - 12));
            y += 36;
            return v;
        };
        section(L"DISPLAY");
        using usage::Setting;
        if (int v = choice(L"Time window", {L"30 s", L"1 min", L"5 min"}, g_windowIdx, L"how much history the graphs show"); v >= 0)
            choose(g_windowIdx, v, Setting::TimeWindow, "settings");
        if (int v = choice(L"Sample rate", {L"2 Hz", L"5 Hz", L"10 Hz", L"20 Hz"}, g_rateIdx, L"readings a second, on every machine"); v >= 0) {
            choose(g_rateIdx, v, Setting::SampleRate, "settings");
            g_intervalMs = kRates[v];
        }
        if (int v = choice(L"HDR intensity", {L"Off", L"Subtle", L"Vivid", L"Max"}, g_hdrLevel,
                           G.hdr ? L"how far colours go above SDR white" : L"this display is in SDR mode");
            v >= 0) {
            choose(g_hdrLevel, v, Setting::HdrLevel, "settings");
            applyTheme();
        }
        if (int v = choice(L"Processors", {L"Graphs", L"Heat map"}, g_coresView, L"or right-click that pane"); v >= 0)
            choose(g_coresView, v, Setting::Processors, "settings");
        if (int v = choice(L"Health chips", {L"Off", L"Warnings", L"Notes too"}, g_chipLevel, L"flags on the pane concerned"); v >= 0)
            choose(g_chipLevel, v, Setting::HealthChips, "settings");
        if (int v = choice(L"Frame time", {L"Hidden", L"Shown"}, g_showStats ? 1 : 0, L"also F3"); v >= 0) {
            int shown = g_showStats ? 1 : 0;
            choose(shown, v, Setting::FrameTime, "settings");
            g_showStats = shown == 1;
        }

        y += 6;
        section(L"PANES");
        {
            const uint32_t shown = shownPanes();
            float px = x0;
            for (int p = P_CPU; p < P_COUNT; p++) {
                const float pw = textW(F_BODY, kPaneName[p]) + 26;
                if (px + pw > x0 + w) { px = x0; y += 36; }
                R pill{px, y, pw, 28};
                const bool on = (shown >> p) & 1, hov = hover(pill);
                rfill(pill, 8, on ? acc(pal::cpu, hov ? 0.26f : 0.16f, 0.1f) : col(hov ? 0x1B2130 : 0x131722));
                rstroke(pill, 8, on ? acc(pal::cpu, 0.6f, 0.2f) : col(pal::border));
                text(pill.x + pw * 0.5f, pill.y + 5, F_BODY, col(on ? pal::text : pal::faint), kPaneName[p], 1);
                if (clicked(pill)) pushCmd(C_TOGGLE_PANE, p);
                px += pw + 8;
            }
            y += 38;
            R reset{x0 + w - 130, y, 130, 30};
            if (button(reset, L"Reset layout")) pushCmd(C_RESET_LAYOUT);
            text(x0, y - 1, F_SMALL, col(pal::dim), L"Drag a pane by its heading to move it. The others make room as it goes.");
            text(x0, y + 15, F_SMALL, col(pal::dim), L"Drag the gap between two panes to resize them.");
            y += 44;
        }

        section(L"THIS PC");
        {
            float bx = x0;
            if (!isElevated()) {
                if (button({bx, y, 220, 32}, L"Restart as administrator")) postElevate("settings");
                bx += 230;
            }
            if (button({bx, y, 170, 32}, L"Open settings folder")) {
                post(new UiReq{REQ_OPEN_FOLDER});
                usage::did(usage::Did::SettingsFolder);
            }
            y += 40;
            text(x0, y, F_SMALL, col(pal::dim),
                 isElevated() ? L"Running as administrator: files, per-program network traffic and drive health are shown for this PC."
                              : L"As administrator, this PC also shows files, per-program network traffic and drive health.");
        }

        text(x0, box.b() - 38, F_SMALL, col(pal::faint), fmt(L"Farsight %s", kVersion));
        R done{box.r() - 28 - 110, box.b() - 24 - 36, 110, 36};
        R usage{done.x - 10 - 160, done.y, 160, 36};
        R updates{usage.x - 10 - 110, done.y, 110, 36};
        const update::Phase up = update::status().phase;
        const bool openUpdates = button(updates, L"Updates", up == update::Phase::Available || up == update::Phase::Failed ? 1 : 0);
        const bool openUsage = button(usage, L"Usage statistics");
        const bool close = button(done, L"Done", 1) || enter || esc;
        if (openUsage) {
            g_modal.kind = M_USAGE;
            usage::did(usage::Did::UsageDialog);
        } else if (openUpdates) {
            g_modal.kind = M_UPDATES;
            usage::did(usage::Did::UpdatesDialog);
        } else if (close) {
            g_modal.kind = M_NONE;
        }
        return;
    }

    if (g_modal.kind == M_UPDATES) {
        // Where updating stands, the switch for the daily check, and a check on demand.
        using update::Phase;
        const update::Status u = update::status();
        const bool on = u.phase != Phase::Off;
        const bool busy = u.phase == Phase::Checking || u.phase == Phase::Downloading || u.phase == Phase::Installing ||
                          u.phase == Phase::Restarting;
        const float bh = on ? 356.f : 190.f;
        R box{(G.W - 620) * 0.5f, std::max(12.f, (G.H - bh) * 0.5f), 620, bh};
        rfill(box, 14, col(0x0F131B));
        rstroke(box, 14, col(0x2A3550));
        const float x0 = box.x + 28, w = box.w - 56;
        float y = box.y + 22;
        text(x0, y, F_MED, col(pal::text), L"Updates");
        y += 42;
        auto note = [&](const std::wstring& s, const D2D1_COLOR_F& c) {
            for (auto& line : wrapText(F_SMALL, s, w)) {
                text(x0, y, F_SMALL, c, line);
                y += 18;
            }
        };
        if (!on) {
            note(u.note, col(pal::dim));
        } else {
            note(L"When Farsight starts, and once a day while it runs, it asks GitHub whether there is a newer release. A new "
                 L"version is only offered: nothing is downloaded until you choose to install it.",
                 col(pal::dim));
            y += 12;
            text(x0, y + 6, F_BOLD, col(pal::text), L"Check for updates");
            float endX = 0;
            if (int v = segmentedAt(x0 + w - 104, y, {L"Off", L"On"}, update::automatic() ? 1 : 0, endX); v >= 0) {
                int check = update::automatic() ? 1 : 0;
                choose(check, v, usage::Setting::UpdateCheck, "updates_dialog");
                update::setAutomatic(v == 1);
            }
            y += 38;
            note(L"Installing downloads farsight.exe from the release, checks it against the SHA-256 checksum published with "
                 L"it, puts it in place of this copy and restarts Farsight. Machines, settings and sign-ins carry over.",
                 col(pal::dim));
            y += 14;
            note(updateLine(u), u.phase == Phase::Latest ? acc(pal::ok, 1.f)
                                : u.phase == Phase::CheckFailed || u.phase == Phase::Failed ? acc(pal::bad, 1.f)
                                                                                            : col(pal::text));
            if (u.phase == Phase::Available && !u.canInstall) note(u.note, acc(pal::warn, 1.f));
        }
        R done{box.r() - 28 - 110, box.b() - 24 - 36, 110, 36};
        float bx = x0;
        if (on) {
            if (button({bx, done.y, 130, 36}, L"Check now") && !busy) {
                update::check();
                usage::did(usage::Did::CheckForUpdates);
            }
            bx += 140;
        }
        const std::wstring all = update::releasesUrl();
        if (!all.empty() && button({bx, done.y, 130, 36}, L"All releases")) {
            post(new UiReq{REQ_OPEN_URL, 0, 0, all});
            usage::did(usage::Did::AllReleases);
        }
        const bool offer = (u.phase == Phase::Available || u.phase == Phase::Failed) && u.canInstall;
        if (offer && button({done.x - 10 - 150, done.y, 150, 36}, u.phase == Phase::Failed ? L"Try again" : L"Install update", 1)) {
            update::install();
            usage::did(usage::Did::InstallUpdate);
            g_updateHiddenAt = -1;   // the bar along the bottom shows how it goes, even after "Not now"
            g_modal.kind = M_NONE;
        }
        if (button(done, L"Done", offer ? 0 : 1) || enter || esc) g_modal.kind = M_NONE;
        return;
    }

    if (g_modal.kind == M_USAGE) {
        // What Farsight reports about its own use, and the switches for it.
        const bool can = telemetry::available();
        const float bh = can ? 428.f : 190.f;
        R box{(G.W - 620) * 0.5f, std::max(12.f, (G.H - bh) * 0.5f), 620, bh};
        rfill(box, 14, col(0x0F131B));
        rstroke(box, 14, col(0x2A3550));
        const float x0 = box.x + 28, w = box.w - 56;
        float y = box.y + 22;
        text(x0, y, F_MED, col(pal::text), L"Usage statistics");
        y += 42;
        auto note = [&](const std::wstring& s, const D2D1_COLOR_F& c) {
            for (auto& line : wrapText(F_SMALL, s, w)) {
                text(x0, y, F_SMALL, c, line);
                y += 18;
            }
        };
        auto toggle = [&](const wchar_t* label, bool on) {
            text(x0, y + 6, F_BOLD, col(pal::text), label);
            float endX = 0;
            const int v = segmentedAt(x0 + w - 104, y, {L"Off", L"On"}, on ? 1 : 0, endX);
            y += 38;
            return v;
        };
        if (!can) {
            note(L"This build has no usage statistics: nothing is collected and nothing is sent.", col(pal::dim));
        } else {
            note(L"Farsight can tell its author how many people use it and what they use it for. Both kinds below are "
                 L"anonymous and go to Aptabase, an analytics service that records the country and region a report came "
                 L"from but does not store your IP address.",
                 col(pal::dim));
            y += 12;
            if (int v = toggle(L"Count this install", telemetry::basic()); v >= 0) telemetry::setBasic(v == 1);
            note(L"On unless you turn it off. Sent when Farsight starts and once a day while it runs: Farsight's "
                 L"version, the Windows version and a random id made on this PC.",
                 col(pal::dim));
            y += 12;
            if (int v = toggle(L"Share detailed usage", telemetry::detailed()); v >= 0)
                telemetry::setDetailed(v == 1, "settings", usageExtras());
            note(L"Off unless you turn it on. Adds what you use Farsight for: the views you look at and for how long, what "
                 L"you sort by, the settings and layout you choose, how many machines you watch and why one could not be "
                 L"reached, and whether ending a process or clearing memory worked. Also this PC's processor count, "
                 L"memory and screen size.",
                 col(pal::dim));
            y += 4;
            note(L"Never sent: the name or address of any machine, user names, processes, files, readings, or anything you type.",
                 col(pal::text));
        }
        R done{box.r() - 28 - 110, box.b() - 24 - 36, 110, 36};
        if (can) {
            if (button({x0, done.y, 196, 36}, L"See what has been sent")) {
                post(new UiReq{REQ_OPEN_USAGE_LOG});
                usage::did(usage::Did::SentLog);
            }
            static const bool hasPrivacy = !telemetry::privacyUrl().empty();
            if (hasPrivacy && button({x0 + 206, done.y, 150, 36}, L"Privacy details")) {
                post(new UiReq{REQ_OPEN_PRIVACY});
                usage::did(usage::Did::PrivacyDetails);
            }
        }
        if (button(done, L"Done", 1) || enter || esc) g_modal.kind = M_NONE;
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
        if (c == 1) g_modal.sshCopied = true;
        if (c == 2) g_modal.winrmCopied = true;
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
    auto close = [&](telemetry::Word result, int connectUsing) {
        usage::addDialogClosed(result, connectUsing, g_modal.sshCopied, g_modal.winrmCopied, g_modal.refused, (now - g_modal.openedAt) / 60);
        g_modal.kind = M_NONE;
    };
    if (no) return close("cancelled", g_modal.via);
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
        g_modal.refused = true;
        return;
    }
    for (auto& h : g_hosts)
        if (!h->local && h->port == port && _wcsicmp(h->target.c_str(), target.c_str()) == 0) {
            g_sel = h->id;   // already in the list: just show it
            return close("already_listed", static_cast<int>(pref));
        }
    post(new UiReq{REQ_ADD, 0, 0, spec});
    close("added", static_cast<int>(pref));
}

// ------------------------------------------------------------- sidebar ----
// The machine list: a card per machine, and the way to add another.
static void machinesPane(const R& r, double now, float dt) {
    rfill(r, 12, col(pal::side));
    rstroke(r, 12, col(pal::border));
    text(r.x + 16, r.y + 14, F_TITLE, acc(pal::cpu, 1.f, 0.3f), L"F A R S I G H T");
    if (r.w >= 230) text(r.r() - 16, r.y + 14, F_SMALL, col(pal::faint), fmt(L"%zu machines", g_hosts.size()), 2);
    grip(P_MACHINES, {r.x, r.y, r.w, 40});

    // The cards scroll when there are more than fit.
    const R list{r.x, r.y + 44, r.w, std::max(0.f, r.h - 44 - 52)};
    const float cardH = 106, pitch = cardH + 8;
    const float maxScroll = std::max(0.f, g_hosts.size() * pitch - 8 - list.h);
    float& scroll = g_scroll[P_MACHINES];
    float& target = g_scrollTarget[P_MACHINES];
    if (g_pass == 1) {
        if (hover(list) && in.wheel != 0) target -= in.wheel / 120.f * pitch;
        target = std::clamp(target, 0.f, maxScroll);
        scroll += (target - scroll) * (1.f - expf(-dt * 22.f));
        if (fabsf(target - scroll) < 0.3f) scroll = target;
    }
    clipPush(list);
    float y = list.y - scroll;
    for (auto& hp : g_hosts) {
        Host& h = *hp;
        R card{r.x + 10, y, r.w - 20, cardH};
        y += pitch;
        if (card.b() < list.y || card.y > list.b()) continue;
        bool sel = h.id == g_sel;
        bool over = hover(card) && hover(list);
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
        // How this machine is reached, and a mark while it has a hardware finding worth a look (see the health view).
        float markX = card.r() - 14;
        const Transport via = h.active.load();
        if (!h.local && via != Transport::Auto && h.haveHello) {
            const wchar_t* tag = via == Transport::WinRm ? L"WinRM" : L"SSH";
            const float tw = textW(F_SMALL, tag);
            R pill{markX - tw - 10, card.y + 29, tw + 10, 16};
            rfill(pill, 4, col(pal::side));
            rstroke(pill, 4, col(pal::border));
            text(pill.x + 5, pill.y - 1, F_SMALL, col(h.state == HostState::Online ? pal::dim : pal::faint), tag);
            markX = pill.x - 6;
        }
        if (h.healthWorst >= proto::HL_WARN && h.state == HostState::Online)
            rfill({markX - 7, card.y + 34, 7, 7}, 3.5f, acc(h.healthWorst >= proto::HL_BAD ? pal::bad : pal::warn, 1.f, 0.3f));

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
        bool menu = hover(list) && clicked(card, 1);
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
        if (hover(list) && clicked(card)) {
            if (g_sel != h.id) usage::did(usage::Did::SwitchMachine);
            g_sel = h.id;
            resetScroll();
        }
    }
    clipPop();
    if (maxScroll > 0) {
        const float th = std::max(24.f, list.h * list.h / (list.h + maxScroll));
        rfill({r.r() - 6, list.y + (list.h - th) * (scroll / maxScroll), 3, th}, 1.5f, col(0xFFFFFF, 0.06f));
    }

    R add{r.x + 10, r.b() - 44, r.w - 20, 34};
    rfill(add, 9, col(hover(add) ? 0x161B28 : pal::card));
    rstroke(add, 9, col(pal::border));
    text(add.x + add.w * 0.5f, add.y + 8, F_BODY, col(hover(add) ? pal::text : pal::dim), L"+  Add machine", 1);
    if (clicked(add)) openAdd();
}

// -------------------------------------------------------------- header ----
static void header(Host& h, double now) {
    float x0 = 22;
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
    {
        const std::wstring s = L"Settings";
        float w = textW(F_SMALL, s) + 22;
        R chip{xr - w, 12, w, 24};
        const bool hov = hover(chip);
        rfill(chip, 7, col(hov ? 0x161B28 : pal::panel));
        rstroke(chip, 7, col(hov ? 0x33405C : pal::border));
        text(chip.x + w * 0.5f, chip.y + 4, F_SMALL, col(hov ? pal::text : pal::dim), s, 1);
        if (clicked(chip)) {
            g_modal.kind = M_SETTINGS;
            usage::did(usage::Did::Settings);
        }
        xr = chip.x - 10;
    }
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
            choose(g_hdrLevel, (g_hdrLevel + 1) % 4, usage::Setting::HdrLevel, "header");
            applyTheme();
        }
        xr = chip.x - 18;
    }
    int r = segmented(xr, 12, roomy ? L"Rate" : L"", {L"2 Hz", L"5 Hz", L"10 Hz", L"20 Hz"}, g_rateIdx);
    if (r >= 0) {
        choose(g_rateIdx, r, usage::Setting::SampleRate, "header");
        g_intervalMs = kRates[r];
    }
    int w = segmented(xr, 12, roomy ? L"Window" : L"", {L"30 s", L"1 min", L"5 min"}, g_windowIdx);
    if (w >= 0) choose(g_windowIdx, w, usage::Setting::TimeWindow, "header");

    text(x0, 12, F_HEAD, col(pal::text), fit(F_HEAD, h.name.empty() ? h.target : h.name, std::max(40.f, xr - x0)));
    float full = G.W - x0 - 18;
    if (g_showStats) {
        const std::wstring s = fmt(L"%.2f ms  \x00B7  %.0f fps  \x00B7  %s", g_frameMs, g_fps, G.hdr ? L"HDR" : L"SDR");
        full -= text(G.W - 18, 41, F_SMALL, col(pal::faint), s, 2) + 16;
    }
    if (h.state != HostState::Online) {
        float sw = text(x0, 41, F_SMALL, acc(stateColor(h, now), 1.f, 0.2f), fit(F_SMALL, h.status, full));
        if (!sub.empty()) text(x0 + sw + 14, 41, F_SMALL, col(pal::faint), fit(F_SMALL, sub, full - sw - 14));
    } else {
        text(x0, 41, F_SMALL, col(pal::dim), fit(F_SMALL, sub, full));
    }
}

// ------------------------------------------------------ process table ----
// A folder path cut down to fit: the drive and the deepest folders survive,
// the middle goes. "C:\Users\sam\AppData\Local\Temp" -> "C:\...\Local\Temp".
static const std::wstring& fitPath(int font, const std::wstring& s, float maxW) {
    if (textW(font, s) <= maxW) return s;
    static std::unordered_map<std::wstring, std::wstring> cache;
    if (cache.size() > 2000) cache.clear();
    std::wstring key;
    key.push_back(static_cast<wchar_t>(font + 1));
    key.push_back(static_cast<wchar_t>(std::clamp(static_cast<int>(maxW), 1, 60000)));
    key += s;
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    const wchar_t sep = 92;   // backslash
    size_t first = s.find(sep);
    std::wstring head = first == std::wstring::npos ? L"" : s.substr(0, first + 1) + L"\x2026";
    std::wstring out;
    // Longest tail, starting at a folder boundary, that still fits.
    for (size_t cut = first == std::wstring::npos ? 0 : first + 1; cut < s.size();) {
        size_t next = s.find(sep, cut);
        if (next == std::wstring::npos) break;
        std::wstring cand = head + s.substr(next);
        if (textW(font, cand) <= maxW) { out = cand; break; }
        cut = next + 1;
    }
    if (out.empty()) out = fit(font, s, maxW);
    return cache.emplace(std::move(key), std::move(out)).first->second;
}

// The list's own scrolling, shared by both views. Returns the first visible row.
// `more` is what the list takes besides its rows: the air above the headings in it.
static size_t tableScroll(int pane, const R& body, size_t count, float rowH, float dt, float more = 0) {
    float maxScroll = std::max(0.f, count * rowH + more - body.h);
    float& scroll = g_scroll[pane];
    float& target = g_scrollTarget[pane];
    if (g_pass == 1) {
        if (hover(body) && in.wheel != 0) {
            target -= in.wheel / 120.f * rowH * 3;
            usage::scrolled(viewOf(pane));
        }
        target = std::clamp(target, 0.f, maxScroll);
        scroll += (target - scroll) * (1.f - expf(-dt * 22.f));
        if (fabsf(target - scroll) < 0.3f) scroll = target;
    }
    return static_cast<size_t>(scroll / rowH);
}
static void tableScrollbar(int pane, const R& r, const R& body, size_t count, float rowH, float more = 0) {
    float maxScroll = std::max(0.f, count * rowH + more - body.h);
    if (maxScroll <= 0 || body.h < 24) return;
    float th = std::max(24.f, body.h * body.h / (count * rowH + more));
    float ty = body.y + (body.h - th) * (g_scroll[pane] / maxScroll);
    rfill({r.r() - 7, ty, 3, th}, 1.5f, col(0xFFFFFF, 0.06f));
}

// What an empty list says instead, if its pane is tall enough for a line.
static void emptyNote(const R& body, const wchar_t* s) {
    if (body.h >= 18) text(body.x + body.w * 0.5f, body.y + std::min(40.f, (body.h - 18) * 0.5f), F_SMALL, col(pal::faint), s, 1);
}

// Tint behind a transfer rate: nothing below ~16 KB/s, full at ~160 MB/s.
static float rateHeat(float bps) { return bps < 16384.f ? 0.f : std::min(1.f, 0.12f + log10f(bps / 16384.f) / 4.f); }

// One of a row of choices above a list. Returns how much of the row it takes.
static float choicePill(float x, float y, const wchar_t* name, const std::wstring& count, bool on, bool& chosen, float pad = 10) {
    const float nw = textW(F_SMALL, name), pw = nw + pad * 2 + (count.empty() ? 0 : textW(F_SMALL, count) + 8);
    R pill{x, y, pw, 22};
    const bool hov = hover(pill);
    rfill(pill, 7, on ? acc(pal::cpu, 0.16f, 0.1f) : col(hov ? 0x1B2130 : 0x131722));
    rstroke(pill, 7, on ? acc(pal::cpu, 0.6f, 0.2f) : col(pal::border));
    text(pill.x + pad, pill.y + 3, F_SMALL, col(on || hov ? pal::text : pal::dim), name);
    if (!count.empty()) text(pill.x + pad + nw + 8, pill.y + 3, F_SMALL, col(pal::dim), count);
    chosen = !on && clicked(pill);
    return pw + 6;
}

// What some files come to, and how hard the disk, or everything on the controller, that they are on is working.
struct Moved {
    float read = 0, write = 0;     // bytes/sec
    float busy = 0;                // see proto::FileIo
};
struct DiskLoad : Moved {
    int disks = 0;                 // how many it is of; 0 = there are no figures for it
    float active = 0;              // percent of the time there was work, averaged over its disks
    float ms = -1;                 // the longest response time among them, <0 = none to measure
    float link = -1;               // percent of what its PCIe link carries, <0 = not known
    float most() const { return std::max(active, link); }
    bool full() const { return most() >= 90.f; }
};
static const DiskDesc* diskOf(const Host& h, int number) {
    for (auto& d : h.disks)
        if (d.number == number) return &d;
    return nullptr;
}
static const ControllerDesc* controllerOf(const Host& h, int place) {
    return place >= 0 && place < static_cast<int>(h.controllers.size()) ? &h.controllers[place] : nullptr;
}
static DiskLoad loadOf(const Host& h, bool controller, int id, const Moved& files) {
    DiskLoad l{files};
    for (auto& d : h.disks) {
        if ((controller ? d.controller : d.number) != id) continue;
        l.disks++;
        l.active += d.active;
        l.ms = std::max(l.ms, d.ms);
    }
    if (l.disks) l.active /= l.disks;
    // A link carries as much each way at the same time.
    const ControllerDesc* c = controller ? controllerOf(h, id) : nullptr;
    if (c && l.disks && c->linkBps > 0) l.link = std::min(100.f, std::max(l.read, l.write) / c->linkBps * 100.f);
    return l;
}
static std::wstring diskLabel(int number) { return number < 0 ? std::wstring(L"Unknown disk") : fmt(L"Disk %d", number); }
static std::wstring msStr(float ms) { return fmt(ms < 0.095f ? L"%.2f ms" : ms < 10 ? L"%.1f ms" : L"%.0f ms", ms); }

// Some disks, in words: "Disk 0", "Disks 1–4", "Disks 1, 3, 6".
static std::wstring disksText(std::vector<int> n) {
    if (n.empty()) return {};
    if (n.size() == 1) return diskLabel(n[0]);
    std::sort(n.begin(), n.end());
    if (n.size() > 2 && n.back() - n.front() == static_cast<int>(n.size()) - 1) return fmt(L"Disks %d\x2013%d", n.front(), n.back());
    std::wstring s = L"Disks ";
    for (size_t i = 0; i < n.size(); i++) s += (i ? L", " : L"") + std::to_wstring(n[i]);
    return s;
}

// What to call a disk or a controller above its files, and what else there is to say where there is room.
static std::pair<std::wstring, std::wstring> loadName(const Host& h, bool controller, int id) {
    if (controller) {
        const ControllerDesc* c = controllerOf(h, id);
        std::vector<int> on;
        for (auto& d : h.disks)
            if (d.controller == id) on.push_back(d.number);
        return {c ? c->name : std::wstring(L"Controller not known"), disksText(std::move(on))};
    }
    const DiskDesc* d = diskOf(h, id);
    const std::wstring name = d ? d->name : diskLabel(id);
    const size_t dot = name.find(L" \x00B7 "), drive = name.rfind(L" (");
    if (dot == std::wstring::npos) return {name, {}};
    // "Disk 0 · Samsung 990 PRO (C:)" as "Disk 0 (C:)" and the model
    const bool drives = drive != std::wstring::npos && drive > dot && name.ends_with(L":)");
    return {name.substr(0, dot) + (drives ? name.substr(drive) : std::wstring()), name.substr(dot + 3, drives ? drive - dot - 3 : std::wstring::npos)};
}

// The heading above a disk's or a controller's files: what it is and how hard it is working. `r` is
// the part left of the rates, and `column` where in it the figures start (0 = as far right as they
// go); the bar below shows the same over the whole width.
static void loadHeading(const Host& h, const R& r, float column, float barW, bool controller, int id, const DiskLoad& l) {
    const auto [name, more] = loadName(h, controller, id);
    // The figures, the one that matters most first; the second only where there is room for it.
    struct Part { std::wstring s; bool hot; };
    std::vector<Part> parts;
    if (l.disks) parts.push_back({fmt(L"%.0f%% active", l.active), l.active >= 90.f});
    if (l.link >= 0.5f) parts.insert(l.link > l.active ? parts.begin() : parts.end(), {fmt(L"%.0f%% of link", l.link), l.link >= 90.f});
    if (!controller && l.ms >= 0) parts.push_back({msStr(l.ms), l.ms >= 100.f});
    const std::wstring dot = L"  \x00B7  ";
    const float dotW = textW(F_SMALL, dot), nameW = textW(F_BOLD, name);
    const float space = column > 0 ? r.r() + 8 - column : r.w;   // (a rate seldom fills its column)
    float w = -dotW;
    size_t n = 0;
    for (; n < parts.size(); n++) {   // the first one beside a shortened name, but not in place of it: the bar says the same
        const float pw = dotW + textW(F_SMALL, parts[n].s);
        if (w + pw + (column > 0 ? 0.f : 14 + (n ? nameW : std::min(nameW, 90.f))) > space) break;
        w += pw;
    }
    float x = column > 0 ? column : r.r() - std::max(0.f, w);
    const float room = n ? x - 14 - r.x : r.w;
    for (size_t i = 0; i < n; i++) {
        if (i) x += text(x, r.y + 4, F_SMALL, col(pal::faint), dot);
        x += text(x, r.y + 4, F_SMALL, parts[i].hot ? acc(pal::warn, 1.f, 0.2f) : col(i ? pal::dim : pal::text), parts[i].s);
    }
    const float used = text(r.x, r.y + 2, F_BOLD, col(pal::text), fit(F_BOLD, name, room));
    // (A few letters of a model still help; half of "Disks 1–4" does not.)
    if (room - used - 8 >= std::min(controller ? 1e9f : 60.f, textW(F_SMALL, more)))
        text(r.x + used + 8, r.y + 4, F_SMALL, col(pal::dim), fit(F_SMALL, more, room - used - 8));
    const R bar{r.x, r.b() - 3, barW, 2};
    rfill(bar, 1, col(pal::track));
    if (l.most() >= 0.5f)
        rfill({bar.x, bar.y, std::max(2.f, bar.w * std::min(1.f, l.most() / 100.f)), bar.h}, 1, acc(l.full() ? pal::warn : pal::diskR, 0.9f, 0.2f));
}

// The whole story behind such a heading, for the tooltip. `disks`: what the files on each disk come to.
static std::vector<TipLine> loadTip(const Host& h, bool controller, int id, const DiskLoad& l, std::unordered_map<int, Moved>& disks) {
    std::vector<TipLine> lines;
    auto figures = [](float active, float ms, float rd, float wr) {
        std::wstring s = fmt(L"%.0f%% active", active);
        if (ms >= 0) s += L"   \x00B7   " + msStr(ms) + L" response";
        return s + L"   \x00B7   read " + rateStr(rd) + L"   \x00B7   write " + rateStr(wr);
    };
    const ControllerDesc* c = nullptr;
    if (controller) {
        c = controllerOf(h, id);
        lines.push_back({pal::text, c ? c->name : std::wstring(L"Windows does not say which controller this is on")});
    } else {
        const DiskDesc* d = diskOf(h, id);
        lines.push_back({pal::text, d ? d->name : diskLabel(id)});
        if (!d) {
            lines.push_back({pal::dim, L"Connected after Farsight began to watch this machine, so only its files are known."});
            return lines;
        }
        lines.push_back({l.full() ? pal::warn : pal::diskR, figures(l.active, l.ms, l.read, l.write)});
        c = controllerOf(h, d->controller);
        if (c) lines.push_back({pal::dim, L"on " + c->name});
    }
    if (c && !c->where.empty()) lines.push_back({pal::dim, c->where});
    if (controller) {
        for (auto& d : h.disks)
            if (d.controller == id) {
                lines.push_back({d.active >= 90.f ? pal::warn : pal::diskR, d.name});
                lines.push_back({pal::dim, figures(d.active, d.ms, disks[d.number].read, disks[d.number].write), 14});
            }
        if (l.link >= 0)
            lines.push_back({l.link >= 90.f ? pal::warn : pal::dim,
                             (l.link < 1 ? L"under 1%" : fmt(L"%.0f%%", l.link)) + L" of the " + rateStr(c->linkBps) + L" its " + c->link +
                                 L" link carries each way"});
        if (l.disks > 1) lines.push_back({pal::dim, L"Active is the average over its disks: Windows does not time a controller itself."});
    } else {
        lines.push_back({pal::dim, L"Active is the share of the time it had work. A fast drive takes on more even at 100%:"});
        lines.push_back({pal::dim, L"it is falling behind when the response time climbs as well."});
    }
    return lines;
}

// ---- files view: what the disks are reading and writing, by file ----
static void filesView(Host& h, const R& r, float hy, float dt) {
    if (h.ioTrace != 0) {
        // Windows only hands this out to an administrator.
        if (!h.haveHello) return;
        const float tall = h.ioTrace != 1 ? 50.f : h.local ? 116.f : 90.f, end = r.b() - 4;   // all of it, and where the pane ends
        float cx = r.x + r.w * 0.5f, y = std::max(hy + 2, std::min(r.y + std::min(150.f, r.h * 0.3f), end - tall));
        float wrap = r.w - 56;
        const bool explain = y + tall <= end;   // a short pane keeps the button and leaves the explanation out
        auto line = [&](int font, uint32_t color, const std::wstring& s) {
            if (font == F_SMALL && !explain) return;
            text(cx, y, font, col(color), fit(font, s, wrap), 1);
            y += font == F_MED ? 30.f : 20.f;
        };
        if (h.ioTrace == 1) {
            line(F_MED, pal::text, L"Needs administrator rights");
            if (h.local) {
                line(F_SMALL, pal::dim, L"Windows shows which files are in use, and each program's");
                line(F_SMALL, pal::dim, L"network traffic, only to a program running as administrator.");
                if (explain) y += 12;
                if (y + 34 <= end && button({cx - 110, y, 220, 34}, L"Restart as administrator", 1)) postElevate("files");
            } else {
                line(F_SMALL, pal::dim, L"Windows shows which files are in use, and each program's");
                line(F_SMALL, pal::dim, L"network traffic, only to an administrator. The account Farsight");
                line(F_SMALL, pal::dim, L"signs in with on " + h.name + L" is a standard user.");
            }
        } else {
            line(F_MED, pal::text, L"Not available here");
            line(F_SMALL, pal::dim, L"Windows would not start the event trace this view relies on.");
        }
        return;
    }

    {
        static const struct { const wchar_t* name; int sort; } ways[] = {{L"Activity", -1}, {L"Disk", kByDisk}, {L"Controller", kByController}};
        const std::wstring label = L"Sort by";
        float pills = 0;
        for (auto& way : ways) pills += textW(F_SMALL, way.name) + 26;
        const bool named = pills + textW(F_SMALL, label) + 10 < r.w - 30, tight = pills > r.w - 24;
        float px = r.x + (named ? 16 : 12);
        if (named) px += text(px, hy + 4, F_SMALL, col(pal::faint), label) + 10;
        for (auto& way : ways) {
            bool chosen = false;
            px += choicePill(px, hy + 1, way.name, {}, g_fileSort == way.sort, chosen, tight ? 5.f : 10.f);
            if (!chosen) continue;
            g_fileSort = way.sort;
            g_fileDesc = true;
            g_scrollTarget[P_FILES] = 0;
            usage::sorted(usage::View::Files);
        }
        hy += 28;
    }
    if (hy + 26 > r.b() - 4) return;   // too short a pane for a list

    // In a narrow pane the process column goes first, then read and write share one column.
    const bool merged = r.w < 330;
    const float readW = merged ? 0.f : 82.f, writeW = merged ? 78.f : 82.f;
    const float procW = r.w < 440 ? 0.f : std::clamp(r.w * 0.24f, 96.f, 170.f);
    const float fileW = r.w - 24 - readW - writeW - procW - 8;
    const float x0 = r.x + 12, xProc = x0 + fileW, xRead = xProc + procW, xWrite = xRead + readW, xEnd = xWrite + writeW;
    // A heading sorts by its column: once for the usual direction, again for
    // the other, and a third time to go back to the busiest files first.
    auto heading = [&](int column, const wchar_t* name, float x, float w, bool right) {
        if (w <= 0) return;
        R hc{x, hy, w, 22};
        const bool act = g_fileSort == column;
        std::wstring label = name;
        if (act) label += g_fileDesc ? L" \x25BE" : L" \x25B4";
        D2D1_COLOR_F c = act ? col(pal::text) : hover(hc) ? col(pal::text, 0.8f) : col(pal::faint);
        if (right) text(hc.r() - 8, hy + 3, F_SMALL, c, label, 2);
        else text(hc.x + 6, hy + 3, F_SMALL, c, label);
        if (!clicked(hc)) return;
        const bool usual = column >= 2;   // rates start with the largest, names with A
        if (!act) { g_fileSort = column; g_fileDesc = usual; }
        else if (g_fileDesc == usual) g_fileDesc = !usual;
        else { g_fileSort = -1; g_fileDesc = true; }
        g_scrollTarget[P_FILES] = 0;
        usage::sorted(usage::View::Files);
    };
    heading(0, L"File", x0, fileW, false);
    heading(1, L"Process", xProc, procW, false);
    if (!merged) heading(2, L"Read", xRead, readW, true);
    heading(merged ? 4 : 3, merged ? L"Rate" : L"Write", xWrite, writeW, true);
    fill({r.x + 12, hy + 23, r.w - 24, 1}, col(pal::border));

    // The machine's own order is by recent activity; a chosen column is sorted
    // on top of that, so equal rows (the idle ones above all) keep it. By disk or
    // by controller, a file stands under every one it is on, the one that takes
    // the most of its time first.
    const bool byDisk = g_fileSort == kByDisk, byCtl = g_fileSort == kByController, grouped = byDisk || byCtl;
    struct Line : Moved {           // a file, and what it comes to on those disks
        int group = 0, row = -1;    // place in h.files; -1 = the heading of a group
        float score = 0;
        uint32_t more = 0;
        std::vector<int> disks;
    };
    auto add = [](Moved& m, const FileRow::On& o) { m.read += o.read; m.write += o.write; m.busy += o.busy; };
    static struct {
        int host = 0;
        uint64_t seq = ~0ull, hello = 0;
        int col = -2;
        bool desc = false;
        std::vector<int> groups;                    // the disks' numbers or the controllers' places, hardest working first
        std::vector<Line> lines;
        std::unordered_map<int, DiskLoad> load;     // of each group, as it was last painted
        std::unordered_map<int, Moved> disk, group; // what the files on each come to
    } shown;
    if (shown.host != h.id || shown.seq != h.procSeq || shown.hello != h.helloSeq || shown.col != g_fileSort || shown.desc != g_fileDesc) {
        const bool again = shown.host == h.id && shown.hello == h.helloSeq && shown.col == g_fileSort;   // the same list a second later
        shown.host = h.id; shown.seq = h.procSeq; shown.hello = h.helloSeq; shown.col = g_fileSort; shown.desc = g_fileDesc;
        shown.lines.clear();
        shown.load.clear();
        shown.disk.clear();
        shown.group.clear();
        std::vector<Line> files;
        for (int i = 0; i < static_cast<int>(h.files.size()); i++) {
            const FileRow& f = h.files[i];
            const size_t own = files.size();
            for (auto& o : f.on) {
                add(shown.disk[o.disk], o);
                if (!grouped && f.path.empty()) continue;   // what belongs to no file says little there
                const DiskDesc* d = byCtl ? diskOf(h, o.disk) : nullptr;
                const int group = byDisk ? o.disk : d ? d->controller : -1;
                auto l = std::find_if(files.begin() + own, files.end(), [&](const Line& x) { return x.group == group; });
                if (l == files.end()) l = files.insert(l, Line{{}, group, i});
                add(*l, o);
                l->score += o.score;
                l->more = std::max(l->more, o.more);
                l->disks.push_back(o.disk);
                add(shown.group[group], o);
            }
        }
        if (grouped) {
            auto has = [](const std::vector<int>& v, int id) { return std::find(v.begin(), v.end(), id) != v.end(); };
            std::vector<int> present;
            for (auto& l : files)
                if (!has(present, l.group)) present.push_back(l.group);
            // A disk can be hard at work with nothing to show for it, one that has stopped answering above all.
            for (auto& d : h.disks) {
                const int id = byDisk ? d.number : d.controller;
                if (!has(present, id) && d.active >= (again && has(shown.groups, id) ? 1.f : 5.f)) present.push_back(id);
            }
            std::sort(present.begin(), present.end());
            std::vector<int> order;
            if (again)
                for (int id : shown.groups)
                    if (has(present, id)) order.push_back(id);
            for (int id : present)
                if (!has(order, id)) order.push_back(id);
            // Two that are both flat out would change places every second. So once they are listed,
            // one only moves ahead of another when it is clearly working harder.
            std::unordered_map<int, float> rank;
            for (int id : order) {
                const DiskLoad& l = shown.load[id] = loadOf(h, byCtl, id, shown.group[id]);
                rank[id] = l.most() + std::clamp(l.ms, 0.f, 1000.f) / 1000.f;
            }
            const float margin = again ? 8.f : 0.f;
            for (size_t i = 1; i < order.size(); i++)
                for (size_t j = 0; j < i; j++)
                    if (rank[order[i]] > rank[order[j]] + margin) {
                        std::rotate(order.begin() + j, order.begin() + i, order.begin() + i + 1);
                        break;
                    }
            shown.groups = std::move(order);
            std::stable_sort(files.begin(), files.end(), [](const Line& a, const Line& b) { return a.score > b.score; });
            for (int id : shown.groups) {
                shown.lines.push_back(Line{{}, id});
                for (auto& l : files)
                    if (l.group == id) shown.lines.push_back(l);
            }
        } else {
            shown.groups.clear();
            shown.lines = std::move(files);
            if (g_fileSort >= 0) {
                const int c = g_fileSort;
                const bool d = g_fileDesc;
                auto words = [](const std::wstring& a, const std::wstring& b) {
                    return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(), static_cast<int>(b.size()), TRUE) == CSTR_LESS_THAN;
                };
                std::stable_sort(shown.lines.begin(), shown.lines.end(), [&](const Line& a, const Line& b) {
                    const FileRow &x = h.files[d ? b.row : a.row], &y = h.files[d ? a.row : b.row];
                    switch (c) {
                        case 0: return words(x.file, y.file);
                        case 1: return words(x.proc, y.proc);
                        case 2: return x.read < y.read;
                        case 3: return x.write < y.write;
                        default: return x.read + x.write < y.read + y.write;
                    }
                });
            }
        }
    }
    const std::vector<Line>& lines = shown.lines;

    const float rowH = 23, gap = 9;   // the gap: some air above every heading but the first
    const float air = shown.groups.empty() ? 0.f : gap * (shown.groups.size() - 1);
    R body{r.x + 6, hy + 26, r.w - 12, r.b() - (hy + 26) - 8};
    tableScroll(P_FILES, body, lines.size(), rowH, dt, air);
    if (lines.empty()) {
        emptyNote(body, L"No disk activity right now");
        return;
    }
    // The rows are painted in the static layer; the per-frame pass only has
    // the hovered row's path to show.
    if (g_pass == 1 && !hover(body)) return;

    auto tipBeside = [&](float y, const std::vector<TipLine>& tip) {
        const bool below = y + rowH + 2 + 8 + 16.f * tip.size() < G.H - 8;
        floatTip(in.mx, below ? y + rowH + 2 : y - 2, tip, !below);
    };
    const float xRates = merged ? xWrite : xRead;
    bool inColumn = procW > 0;   // the headings' figures stand above the processes, unless a name is too long for that
    for (int id : shown.groups) inColumn = inColumn && textW(F_BOLD, loadName(h, byCtl, id).first) + 20 <= fileW;
    auto headingAt = [&](int id, float y) {
        if (g_pass == 0) shown.load[id] = loadOf(h, byCtl, id, shown.group[id]);
        const DiskLoad& l = shown.load[id];
        if (g_pass == 1) {
            if (hover({body.x, y, body.w, rowH})) tipBeside(y, loadTip(h, byCtl, id, l, shown.disk));
            return;
        }
        loadHeading(h, {x0 + 6, y, xRates - x0 - 12, rowH}, inColumn ? xProc + 6 : 0.f, xEnd - x0 - 14, byCtl, id, l);
        if (merged) {
            if (l.read + l.write >= 1) text(xEnd - 8, y + 2, F_BODY, col(pal::text, 0.9f), rateStr(l.read + l.write), 2);
        } else {
            if (l.read >= 1) text(xWrite - 8, y + 2, F_BODY, col(pal::text, 0.9f), rateStr(l.read), 2);
            if (l.write >= 1) text(xEnd - 8, y + 2, F_BODY, col(pal::text, 0.9f), rateStr(l.write), 2);
        }
    };
    // The heading of the rows on top stays in sight while they scroll by, until the next one pushes it out.
    R rows = body;
    if (grouped) {
        int top = shown.groups[0];
        float pinY = body.y, y = body.y - g_scroll[P_FILES];
        for (size_t k = 1; k < lines.size(); k++) {
            y += rowH;
            if (lines[k].row >= 0) continue;
            y += gap;
            if (y > body.y) { pinY = std::min(body.y, y - gap - rowH); break; }
            top = lines[k].group;
        }
        clipPush(body);
        headingAt(top, pinY);
        clipPop();
        rows.y = std::max(body.y, pinY + rowH);
        rows.h = body.b() - rows.y;
    }
    clipPush(rows);
    float y = body.y - g_scroll[P_FILES] - rowH;
    for (size_t k = 0; k < lines.size(); k++) {
        const Line& ln = lines[k];
        y += rowH + (ln.row < 0 && k ? gap : 0.f);
        if (y + rowH <= rows.y) continue;
        if (y > body.b()) break;
        R row{body.x, y, body.w, rowH};
        bool hov = hover(row) && hover(rows);
        if (ln.row < 0) {
            if (g_pass == 0 || hov) headingAt(ln.group, y);
            continue;
        }
        const FileRow& f = h.files[ln.row];
        const float rd = ln.read, wt = ln.write;
        bool live = rd + wt > 0;   // a row lingers, dimmed, for a few seconds after its last transfer
        if (hov) rfill({row.x, row.y + 1, row.w, row.h - 2}, 5, col(0x171C28));
        if (grouped && ln.busy > 0) {   // its part of what the heading above it is busy with
            const float part = ln.busy / shown.group[ln.group].busy;
            rfill({x0, y + 3, std::max(3.f, (xRates - x0 - 6) * part), rowH - 6}, 4, col(0x1A2433));
        }
        float fr = rateHeat(rd), fw = rateHeat(wt);
        if (merged) {   // one figure, in the colour of whichever direction is doing more
            const bool wr = wt >= rd;
            const float fm = rateHeat(rd + wt);
            if (fm > 0) rfill({xWrite + 3, y + 3, writeW - 6, rowH - 6}, 4, acc(wr ? pal::diskW : pal::diskR, 0.025f + 0.20f * fm, fm * 0.4f));
        } else {
            if (fr > 0) rfill({xRead + 3, y + 3, readW - 6, rowH - 6}, 4, acc(pal::diskR, 0.025f + 0.20f * fr, fr * 0.4f));
            if (fw > 0) rfill({xWrite + 3, y + 3, writeW - 6, rowH - 6}, 4, acc(pal::diskW, 0.025f + 0.20f * fw, fw * 0.4f));
        }

        float avail = fileW - 14;
        // Under a controller with more than one, which of its disks it is on. What has no path says what it is instead.
        const std::wstring disk = byCtl && shown.load[ln.group].disks != 1 ? disksText(ln.disks) : std::wstring();
        const std::wstring what = !f.path.empty() ? f.file
                                  : !f.rest ? std::wstring(L"Not tied to a file")
                                  : ln.disks.size() > 1 ? std::wstring(L"More files")   // the same ones or others: each disk counts its own
                                                        : fmt(L"%u more file%s", ln.more, ln.more == 1 ? L"" : L"s");
        float diskW = disk.empty() ? 0.f : textW(F_SMALL, disk) + 10;
        if (avail - diskW < std::min(90.f, textW(F_BODY, what))) diskW = 0;   // the name comes first
        float used = text(x0 + 6, y + 3, F_BODY, col(f.path.empty() ? pal::dim : pal::text, live ? (hov ? 1.f : 0.92f) : 0.45f), fit(F_BODY, what, avail - diskW));
        if (diskW > 0) {
            text(x0 + 6 + used + 10, y + 5, F_SMALL, col(pal::dim, live ? 1.f : 0.6f), disk);
            used += diskW;
        }
        if (avail - used > 70 && !f.dir.empty())
            text(x0 + 6 + used + 10, y + 5, F_SMALL, col(pal::faint, live ? 1.f : 0.6f), fitPath(F_SMALL, f.dir, avail - used - 10));
        if (procW > 0)
            text(xProc + 6, y + 3, F_BODY, col(pal::dim, live ? 1.f : 0.5f),
                 fit(F_BODY, f.proc.empty() ? fmt(L"PID %u", f.pid) : f.proc, procW - 12));
        if (merged) {
            if (rd + wt >= 1) text(xEnd - 8, y + 3, F_BODY, col(pal::text, 0.9f), rateStr(rd + wt), 2);
        } else {
            if (rd >= 1) text(xWrite - 8, y + 3, F_BODY, col(pal::text, 0.9f), rateStr(rd), 2);
            if (wt >= 1) text(xEnd - 8, y + 3, F_BODY, col(pal::text, 0.9f), rateStr(wt), 2);
        }

        if (hov && g_pass == 1) {
            // The whole path, which the row rarely has room for, and whatever the pane is too narrow to show.
            std::vector<TipLine> tip;
            if (!f.path.empty()) tip.push_back({pal::text, fitPath(F_SMALL, f.path, G.W - 60)});
            else if (f.rest) tip.push_back({pal::text, L"Files that took less of the disk's time than the ones listed, added up"});
            else tip.push_back({pal::text, L"Transfers Windows names no file for, such as a program reading the disk itself"});
            if (procW == 0 || merged) {
                std::wstring more = f.proc.empty() ? fmt(L"PID %u", f.pid) : f.proc;
                if (rd >= 1) more += L"   \x00B7   read " + rateStr(rd);
                if (wt >= 1) more += L"   \x00B7   write " + rateStr(wt);
                tip.push_back({pal::dim, more});
            }
            // Where it is, and how much of what keeps that disk busy it is: small transfers count for more than their size.
            size_t told = 0;
            for (auto& o : f.on) {
                if (std::find(ln.disks.begin(), ln.disks.end(), o.disk) == ln.disks.end() || told++ >= 8) continue;
                const DiskDesc* d = diskOf(h, o.disk);
                const ControllerDesc* c = d && ln.disks.size() == 1 ? controllerOf(h, d->controller) : nullptr;
                std::wstring s = d ? d->name : diskLabel(o.disk);
                if (c) s += L"   \x00B7   " + c->name;
                if (o.busy > 0) s += fmt(L"   \x00B7   %.0f%% of its load", o.busy / shown.disk[o.disk].busy * 100.f);
                tip.push_back({pal::diskR, s});
            }
            tipBeside(y, tip);
        }
    }
    clipPop();
    tableScrollbar(P_FILES, r, body, lines.size(), rowH, air);
}

// ---- health view: the things that should be boring ----
// One line per check, grouped by the part of the machine it is about. The
// machine words them itself (proto::Health); anything that is not fine is
// coloured and explained underneath.
static uint32_t healthColor(int level) {
    return level >= proto::HL_BAD ? pal::bad : level >= proto::HL_NOTE ? pal::warn : pal::ok;
}

static std::vector<std::wstring> wrapText(int font, const std::wstring& s, float maxW) {
    std::vector<std::wstring> lines;
    std::wstring cur;
    size_t i = 0;
    while (i < s.size()) {
        size_t j = s.find(L' ', i);
        if (j == std::wstring::npos) j = s.size();
        std::wstring word = s.substr(i, j - i);
        std::wstring trial = cur.empty() ? word : cur + L" " + word;
        if (!cur.empty() && textW(font, trial) > maxW) {
            lines.push_back(cur);
            cur = word;
        } else {
            cur = trial;
        }
        i = j + 1;
    }
    if (!cur.empty()) lines.push_back(cur);
    return lines;
}

static void healthView(Host& h, const R& r, float hy, float dt) {
    if (h.health.empty()) {
        if (h.haveHello) emptyNote({r.x, hy + 20, r.w, r.b() - (hy + 20) - 8}, L"Checking\x2026");
        return;
    }
    // Laid out once per update into lines of equal height, so it scrolls like the other views.
    struct Line { int kind; int level; std::wstring a, b, tip; };   // 0 heading, 1 check, 2 more of its value, 3 explanation, 4 gap
    static std::vector<Line> lines;
    static uint64_t builtSeq = 0;
    static int builtHost = -1;
    static float builtW = 0;
    const float x0 = r.x + 18, labelW = std::clamp(r.w * 0.30f, 112.f, 176.f);
    const float valueX = x0 + 18 + labelW, valueW = r.r() - 22 - valueX;
    if (builtSeq != h.healthSeq || builtHost != h.id || builtW != r.w) {
        builtSeq = h.healthSeq; builtHost = h.id; builtW = r.w;
        lines.clear();
        static const wchar_t* titles[proto::HG_COUNT] = {L"SYSTEM", L"PROCESSOR", L"MEMORY", L"GPU", L"STORAGE", L"NETWORK", L"USB"};
        int group = -1, index = -1;
        for (auto& it : h.health) {
            const bool perCard = it.group == proto::HG_GPU && h.gpus.size() > 1;
            if (it.group != group || (perCard && it.index != index)) {
                if (!lines.empty()) lines.push_back({4, 0, {}, {}});
                std::wstring title = titles[it.group];
                if (it.group == proto::HG_GPU && it.index < h.gpus.size())
                    title = (perCard ? fmt(L"GPU %d", it.index) : std::wstring(L"GPU")) + L"  \x00B7  " + shortGpu(h.gpus[it.index].name);
                lines.push_back({0, 0, title, {}});
                group = it.group;
                index = it.index;
            }
            // Every line of a check carries what it shows on hover.
            const std::wstring& tip = it.detail;
            std::vector<std::wstring> value = wrapText(F_BODY, it.value, valueW);
            lines.push_back({1, it.level, it.label, value.empty() ? std::wstring() : value[0], tip});
            for (size_t k = 1; k < value.size(); k++) lines.push_back({2, it.level, {}, value[k], tip});
            for (auto& n : wrapText(F_SMALL, it.note, valueW)) lines.push_back({3, it.level, {}, n, tip});
        }
    }

    const float rowH = 22;
    R body{r.x + 6, hy + 4, r.w - 12, r.b() - (hy + 4) - 8};
    size_t first = tableScroll(P_HEALTH, body, lines.size(), rowH, dt);
    if (g_pass == 1) {
        // The facts behind a line (every USB device, say) while the mouse is over it. '#' heads a group, '!' is not fine.
        const float at = in.my - body.y + g_scroll[P_HEALTH];
        const size_t k = hover(body) && at >= 0 ? static_cast<size_t>(at / rowH) : lines.size();
        if (k < lines.size() && !lines[k].tip.empty()) {
            std::vector<TipLine> tip;
            const std::wstring& d = lines[k].tip;
            for (size_t a = 0; a < d.size();) {
                size_t b = d.find(L'\n', a);
                if (b == std::wstring::npos) b = d.size();
                std::wstring s = d.substr(a, b - a);
                uint32_t c = pal::text;
                if (!s.empty() && (s[0] == L'#' || s[0] == L'!')) {
                    c = s[0] == L'#' ? pal::dim : pal::warn;
                    s.erase(0, 1);
                }
                const size_t lead = std::min(s.find_first_not_of(L' '), s.size());
                if (lead < s.size()) tip.push_back({c, s.substr(lead), 7.f * lead});
                a = b + 1;
            }
            const float y = body.y + k * rowH - g_scroll[P_HEALTH];
            const bool below = y + rowH + 2 + 8 + 16.f * tip.size() < G.H - 8;
            floatTip(in.mx, below ? y + rowH + 2 : y - 2, tip, !below);
        }
        return;   // the rest sits in the static layer
    }

    clipPush(body);
    for (size_t k = first; k < lines.size(); k++) {
        float y = body.y + k * rowH - g_scroll[P_HEALTH];
        if (y > body.b()) break;
        const Line& l = lines[k];
        if (l.kind == 0) {
            text(x0, y + 4, F_SMALL, col(pal::faint), l.a);
            float tw = textW(F_SMALL, l.a);
            fill({x0 + tw + 10, y + 12, r.r() - 22 - (x0 + tw + 10), 1}, col(pal::border));
        } else if (l.kind == 1) {
            const uint32_t c = healthColor(l.level);
            if (l.level) rfill({x0 + 1, y + 7, 8, 8}, 4, acc(c, 1.f, 0.3f));
            else rfill({x0 + 2.5f, y + 8.5f, 5, 5}, 2.5f, acc(c, 0.55f));
            text(x0 + 18, y + 2, F_BODY, col(pal::dim), fit(F_BODY, l.a, labelW - 8));
            const float tw = text(valueX, y + 2, F_BODY, l.level ? acc(c, 1.f, 0.15f) : col(pal::text, 0.92f), l.b);
            if (!l.tip.empty())   // dotted underline: there is more on hover
                for (float dx = 0; dx < tw; dx += 3) fill({valueX + dx, y + 19, 1, 1}, col(pal::faint));
        } else if (l.kind == 2) {
            text(valueX, y + 2, F_BODY, l.level ? acc(healthColor(l.level), 1.f, 0.15f) : col(pal::text, 0.92f), l.b);
        } else if (l.kind == 3) {
            text(valueX, y + 2, F_SMALL, col(pal::dim, 0.9f), l.b);
        }
    }
    clipPop();
    tableScrollbar(P_HEALTH, r, body, lines.size(), rowH);
}

// An amber chip in a panel's graph corner while something about that part of
// the machine is not fine. Clicking it opens the health view. Returns the
// space it took, so a legend can flow around it.
static R healthChip(Host& h, const R& g, int group, int index = -1, float maxFrac = 0.9f, float dy = 0, int also = -1) {
    const Host::HealthRow* worst = nullptr;
    int n = 0;
    const int least = g_chipLevel == 2 ? proto::HL_NOTE : g_chipLevel == 1 ? proto::HL_WARN : 99;
    for (auto& row : h.health) {
        if ((row.group != group && row.group != also) || row.level < least || (index >= 0 && row.index != index)) continue;
        if (!worst || row.level > worst->level) worst = &row;
        n++;
    }
    if (!worst || g.w < 120) return {};
    Dyn dyn;
    std::wstring label = worst->label + L": " + worst->value;
    const std::wstring more = n > 1 ? fmt(L"  +%d", n - 1) : std::wstring();
    const float room = g.w * maxFrac - 26 - textW(F_SMALL, more);
    std::wstring shown = fit(F_SMALL, label, room) + more;
    const float w = textW(F_SMALL, shown) + 26;
    R chip{g.r() - 4 - w, g.y + 3 + dy, w, 19};
    const uint32_t c = healthColor(worst->level);
    const bool strong = worst->level >= proto::HL_WARN, hov = hover(chip);
    rfill(chip, 6, col(pal::panel, 0.9f));
    rfill(chip, 6, acc(c, hov ? 0.32f : strong ? 0.20f : 0.10f, 0.1f));
    rstroke(chip, 6, acc(c, strong ? 0.85f : 0.5f, 0.2f));
    rfill({chip.x + 7, chip.y + 6, 7, 7}, 3.5f, acc(c, 1.f, 0.3f));
    text(chip.x + 19, chip.y + 1, F_SMALL, col(pal::text, 0.95f), shown);
    if (clicked(chip)) {
        pushCmd(C_SHOW_HEALTH);
        usage::did(usage::Did::HealthChip);
    }
    return chip;
}

// One live figure in a graph's top right corner, under the health chip when there is one.
static void cornerNote(const R& g, const R& chip, const std::wstring& s, uint32_t color) {
    if (g.w < 150 || g.h < 60) return;
    Dyn dyn;
    text(g.r() - 6, g.y + 2 + (chip.w > 0 ? chip.h + 5 : 0), F_SMALL, color == pal::faint ? col(pal::faint) : acc(color, 1.f, 0.15f),
         fit(F_SMALL, s, g.w - 80), 2);
}

static void procsView(Host& h, const R& r, float hy, float dt);
static void connsView(Host& h, const R& r, float hy, float dt);

// Processes, Files, Connections and Health. Each can have a pane to itself, or
// several can share one, in which case their titles are the tabs.
static void listPane(Node& n, Host& h, float dt) {
    const R& r = n.at;
    rfill(r, 12, col(pal::panel));
    rstroke(r, 12, col(pal::border));
    const int cur = n.panes[n.active];
    const bool tabs = n.panes.size() > 1;

    clipPush({r.x, r.y, r.w - 8, 38});
    float tx = r.x + 16;
    for (int i = 0; i < static_cast<int>(n.panes.size()); i++) {
        const int pane = n.panes[i];
        const wchar_t* title = kPaneTitle[pane];
        float w = textW(F_TITLE, title);
        // Health carries a count while anything on this machine is not fine.
        const bool badge = pane == P_HEALTH && h.healthFlags > 0;
        const std::wstring count = badge ? std::to_wstring(h.healthFlags) : std::wstring();
        const float bw = badge ? textW(F_SMALL, count) + 12 : 0;
        R hit{tx - 8, r.y + 6, w + 16 + (badge ? bw + 5 : 0), 28};
        bool on = n.active == i;
        if (tabs) grip(pane, hit, false, false);   // a tab can be dragged out into a pane of its own
        text(tx, r.y + 12, F_TITLE, on ? acc(pal::cpu, 1.f, 0.25f) : col(hover(hit) ? pal::text : pal::faint), title);
        if (on && tabs) fill({tx, r.y + 31, w, 2}, acc(pal::cpu, 0.85f, 0.25f));
        if (!on && clicked(hit)) {
            n.active = i;
            g_layoutRev++;
            usage::opened(viewOf(pane));
        }
        if (badge) {
            const uint32_t c = h.healthWorst >= proto::HL_BAD ? pal::bad : pal::warn;
            R b{tx + w + 5, r.y + 12, bw, 17};
            rfill(b, 8.5f, acc(c, 0.22f, 0.1f));
            rstroke(b, 8.5f, acc(c, 0.8f, 0.2f));
            text(b.x + b.w * 0.5f, b.y, F_SMALL, col(pal::text), count, 1);
            tx += bw + 5;
        }
        tx += w + 20;
    }
    std::wstring stats = cur == P_PROCS
                             ? fmt(L"%zu processes  \x00B7  %u threads  \x00B7  %u handles", h.procs.size(), h.nthreads, h.nhandles)
                             : cur == P_FILES ? std::wstring(L"what the disks are reading and writing")
                             : cur == P_CONNS ? std::wstring(L"connections and listening ports")
                                              : std::wstring(L"links, error counters, drives, settings");
    text(tx - 6, r.y + 12, F_SMALL, col(pal::dim), fit(F_SMALL, stats, r.r() - 16 - (tx - 6)));
    clipPop();
    grip(cur, {r.x, r.y, r.w, 36}, tabs);   // the rest of the heading moves the pane, tabs and all

    float hy = r.y + 38;
    if (r.h < 80) return;
    if (cur == P_FILES) filesView(h, r, hy, dt);
    else if (cur == P_HEALTH) healthView(h, r, hy, dt);
    else if (cur == P_CONNS) connsView(h, r, hy, dt);
    else procsView(h, r, hy, dt);
}

// As wide as the titles in that heading need, and no wider.
static float headingWidth(const Node& n, const Host* h) {
    float w = 26;
    for (int pane : n.panes) {
        w += textW(F_TITLE, kPaneTitle[pane]) + 20;
        if (pane == P_HEALTH && h && h->healthFlags > 0) w += textW(F_SMALL, std::to_wstring(h->healthFlags)) + 17;
    }
    return w;
}

static std::wstring agoStr(uint64_t seconds) {
    const uint64_t m = seconds / 60, hrs = m / 60, d = hrs / 24;
    if (d) return fmt(L"%llud %lluh ago", d, hrs % 24);
    if (hrs) return fmt(L"%lluh %llum ago", hrs, m % 60);
    if (m) return fmt(L"%llu min ago", m);
    return fmt(L"%llu s ago", seconds);
}

// Who a process is, as tooltip lines: the account, when it started and what
// started it; the command line; the services it hosts.
static void describeProc(Host& h, uint32_t pid, std::vector<TipLine>& lines, bool services = true) {
    auto it = h.procInfo.find(pid);
    if (it == h.procInfo.end()) return;
    const ProcInfo& info = it->second;
    std::wstring who = info.user;
    auto add = [&](const std::wstring& s) { who += (who.empty() ? L"" : L"   \x00B7   ") + s; };
    if (info.started && h.agentClock >= info.started) add(L"started " + agoStr(h.agentClock - info.started));
    if (info.parent) {
        // The number of the process that started it outlives that process, and can be handed to another.
        auto parent = h.procInfo.find(info.parent);
        if (parent != h.procInfo.end() && parent->second.started <= info.started)
            for (auto& p : h.procs)
                if (p.pid == info.parent) { add(L"started by " + p.name + fmt(L" (%u)", p.pid)); break; }
    }
    if (!who.empty()) lines.push_back({pal::dim, who});
    if (!info.command.empty()) {
        const float wrap = std::min(620.f, G.W - 80);
        std::vector<std::wstring> cmd = wrapText(F_SMALL, info.command, wrap);
        const bool more = cmd.size() > 3;
        if (more) { cmd.resize(3); cmd.back() += L" \x2026"; }
        for (auto& l : cmd) lines.push_back({pal::text, fit(F_SMALL, l, wrap + 20)});
    }
    if (services && !info.services.empty()) {
        const size_t most = 8;
        for (size_t i = 0; i < info.services.size() && i < most; i++)
            lines.push_back({pal::cpu, info.services[i].second.empty() || info.services[i].second == info.services[i].first
                                           ? info.services[i].first
                                           : info.services[i].first + L"   \x2013   " + info.services[i].second});
        if (info.services.size() > most) lines.push_back({pal::dim, fmt(L"and %zu more services", info.services.size() - most)});
    }
}

static void procsView(Host& h, const R& r, float hy, float dt) {
    // The numbers are what settings.ini remembers the sort column by.
    enum { K_NAME, K_PID, K_CPU, K_MEM, K_GPU, K_IO, K_NET, K_VRAM, K_N };
    static const wchar_t* names[K_N] = {L"Name", L"PID", L"CPU", L"Memory", L"GPU", L"I/O", L"Net", L"VRAM"};
    static const float widths[K_N] = {0, 54, 52, 74, 48, 76, 76, 72};
    static const int across[K_N] = {K_NAME, K_PID, K_CPU, K_MEM, K_GPU, K_VRAM, K_IO, K_NET};   // left to right
    const bool showNet = h.ioTrace == 0;   // per-process traffic comes from the same trace as the files view
    const bool showVram = !h.gpus.empty();
    // Columns are let in while the name still has room to be read, the most
    // useful first. Whatever is left out is in the row's tooltip.
    float w[K_N] = {};
    float room = r.w - 24 - 8 - 128;
    w[K_CPU] = widths[K_CPU];
    room -= w[K_CPU];
    for (int k : {K_MEM, K_GPU, K_VRAM, K_NET, K_IO, K_PID}) {
        if ((k == K_NET && !showNet) || (k == K_VRAM && !showVram) || widths[k] > room) continue;
        w[k] = widths[k];
        room -= w[k];
    }
    const float nameW = room + 128;
    w[K_NAME] = nameW;
    float cx[K_N];
    {
        float at = r.x + 12;
        for (int k : across) { cx[k] = at; at += w[k]; }
    }
    auto right = [&](int k) { return cx[k] + w[k]; };

    for (int i : across) {
        if (w[i] == 0) continue;
        R hc{cx[i], hy, w[i], 22};
        bool act = g_sortCol == i;
        std::wstring label = names[i];
        if (act) label += g_sortDesc ? L" \x25BE" : L" \x25B4";
        D2D1_COLOR_F c = act ? col(pal::text) : hover(hc) ? col(pal::text, 0.8f) : col(pal::faint);
        if (i == 0) text(hc.x + 6, hy + 3, F_SMALL, c, label);
        else text(hc.r() - 8, hy + 3, F_SMALL, c, label, 2);
        if (clicked(hc)) {
            if (g_sortCol == i) g_sortDesc = !g_sortDesc;
            else { g_sortCol = i; g_sortDesc = i != 0; }
            usage::sorted(usage::View::Processes);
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
                case 6: if (x.net != y.net) return x.net < y.net; break;
                case 7: if (x.gpuMem != y.gpuMem) return x.gpuMem < y.gpuMem; break;
            }
            return c == 1 ? x.pid < y.pid : p[a].pid < p[b].pid;
        });
    }

    const float rowH = 23;
    R body{r.x + 6, hy + 26, r.w - 12, r.b() - (hy + 26) - 8};
    size_t first = tableScroll(P_PROCS, body, g_order.order.size(), rowH, dt);
    // The table is painted in the static layer; the per-frame pass only has
    // the row under the pointer to deal with: its tooltip, and a right-click.
    // The tooltip waits a moment, so that crossing the list does not set it off.
    static struct { int host = -1; uint32_t pid = 0; double since = 0; } rest;
    if (g_pass == 1 && !hover(body)) { rest.pid = 0; return; }

    clipPush(body);
    double ram = h.ramTotal ? double(h.ramTotal) : 1.0;
    double vram = 1.0;
    for (auto& g : h.gpus) vram = std::max(vram, double(g.dedicatedTotal));
    for (size_t k = first; k < g_order.order.size(); k++) {
        float y = body.y + k * rowH - g_scroll[P_PROCS];
        if (y > body.b()) break;
        const ProcRow& p = h.procs[g_order.order[k]];
        R row{body.x, y, body.w, rowH};
        bool hov = hover(row) && hover(body);
        if (g_pass == 1 && !hov) continue;
        if (hov) rfill({row.x, row.y + 1, row.w, row.h - 2}, 5, col(0x171C28));

        auto heat = [&](int ci, float f, uint32_t color) {
            f = std::clamp(f, 0.f, 1.f);
            if (f < 0.004f || w[ci] == 0) return;
            rfill({cx[ci] + 3, y + 3, w[ci] - 6, rowH - 6}, 4, acc(color, 0.025f + 0.20f * f, f * 0.4f));
        };
        heat(K_CPU, p.cpu / 50.f, pal::cpu);
        heat(K_MEM, float(p.mem / ram) * 4.f, pal::mem);
        heat(K_GPU, p.gpu / 60.f, pal::gpu);
        heat(K_VRAM, float(p.gpuMem / vram) * 1.5f, pal::gpu);
        heat(K_IO, rateHeat(p.io), pal::diskR);
        heat(K_NET, rateHeat(p.net), pal::netRx);

        // The name, and for a service host (most of the svchost.exe rows) what it is hosting.
        const float avail = nameW - 14;
        const float used = text(cx[K_NAME] + 6, y + 3, F_BODY, col(pal::text, hov ? 1.f : 0.92f), fit(F_BODY, p.name, avail));
        if (!p.hosts.empty() && avail - used > 44)
            text(cx[K_NAME] + 6 + used + 9, y + 5, F_SMALL, col(pal::faint), fit(F_SMALL, p.hosts, avail - used - 9));
        if (w[K_PID] > 0) text(right(K_PID) - 8, y + 3, F_BODY, col(pal::faint), fmt(L"%u", p.pid), 2);
        text(right(K_CPU) - 8, y + 3, F_BODY, col(p.cpu >= 0.05f ? pal::text : pal::faint), fmt(L"%.1f", p.cpu), 2);
        if (w[K_MEM] > 0) text(right(K_MEM) - 8, y + 3, F_BODY, col(pal::text, 0.9f), bytesStr(double(p.mem)), 2);
        if (w[K_GPU] > 0) text(right(K_GPU) - 8, y + 3, F_BODY, col(p.gpu >= 0.05f ? pal::text : pal::faint), fmt(L"%.1f", p.gpu), 2);
        if (w[K_VRAM] > 0 && p.gpuMem >= (1u << 20)) text(right(K_VRAM) - 8, y + 3, F_BODY, col(pal::text, 0.85f), bytesStr(double(p.gpuMem)), 2);
        if (w[K_IO] > 0 && p.io >= 1024.f) text(right(K_IO) - 8, y + 3, F_BODY, col(pal::text, 0.85f), rateStr(p.io), 2);
        if (w[K_NET] > 0 && p.net >= 1024.f) text(right(K_NET) - 8, y + 3, F_BODY, col(pal::text, 0.85f), rateStr(p.net), 2);

        if (hov && clicked(row, 1)) {
            auto* q = new UiReq{REQ_PROC_MENU, h.id, p.pid, p.name, h.name, h.local};
            q->from = usage::View::Processes;
            q->sortedBy = g_sortCol;
            post(q);
        }
        if (hov && g_pass == 1) {
            const double t = nowSec();
            if (rest.host != h.id || rest.pid != p.pid) { rest.host = h.id; rest.pid = p.pid; rest.since = t; }
            if (t - rest.since < 0.35) continue;
            std::vector<TipLine> lines = {{pal::text, p.name + fmt(L"   \x00B7   PID %u", p.pid)}};
            describeProc(h, p.pid, lines);
            // The figures the row has no column for at this width, and the ones it never has.
            std::wstring more = fmt(L"%u threads   \x00B7   %u handles", p.threads, p.handles);
            if (p.faults >= 1) more += fmt(L"   \x00B7   %.0f hard faults/s", p.faults);
            lines.push_back({pal::dim, more});
            std::wstring hidden;
            auto add = [&](const std::wstring& s) { hidden += (hidden.empty() ? L"" : L"   \x00B7   ") + s; };
            if (!w[K_MEM]) add(L"memory " + bytesStr(double(p.mem)));
            if (!w[K_GPU] && p.gpu >= 0.05f) add(fmt(L"GPU %.1f%%", p.gpu));
            if (!w[K_VRAM] && p.gpuMem >= (1u << 20)) add(L"video memory " + bytesStr(double(p.gpuMem)));
            if (!w[K_IO] && p.io >= 1024.f) add(L"I/O " + rateStr(p.io));
            if (!w[K_NET] && showNet && p.net >= 1024.f) add(L"network " + rateStr(p.net));
            if (!hidden.empty()) lines.push_back({pal::dim, hidden});
            // What it has open on the network (the Connections view has the detail).
            int open = 0;
            std::vector<uint16_t> ports;
            for (auto& c : h.conns) {
                if (c.c.pid != p.pid || c.c.udp) continue;
                if (c.c.state != proto::CS_LISTEN) open++;
                else if (std::find(ports.begin(), ports.end(), c.c.localPort) == ports.end()) ports.push_back(c.c.localPort);
            }
            if (open || !ports.empty()) {
                std::sort(ports.begin(), ports.end());
                std::wstring net = open ? fmt(L"%d connection%s", open, open == 1 ? L"" : L"s") : std::wstring();
                if (!ports.empty()) {
                    net += (net.empty() ? L"" : L"   \x00B7   ") + std::wstring(L"listening on ");
                    for (size_t i = 0; i < ports.size() && i < 6; i++) net += (i ? L", " : L"") + std::to_wstring(ports[i]);
                    if (ports.size() > 6) net += fmt(L" and %zu more", ports.size() - 6);
                }
                lines.push_back({pal::netRx, net});
            }
            const bool below = y + rowH + 2 + 8 + 16.f * lines.size() < G.H - 8;
            floatTip(in.mx, below ? y + rowH + 2 : y - 2, lines, !below);
        }
    }
    clipPop();
    tableScrollbar(P_PROCS, r, body, g_order.order.size(), rowH);
}

// ---- connections view: who the machine is talking to, and what it answers on ----
// Two tables behind one switch. Connections are the TCP connections that are
// open; Listening is every port a program has bound, TCP and UDP, one row per
// program and port however many addresses it is bound on.
static bool isLoopback(const uint8_t* a, bool v6) {
    if (!v6) return a[0] == 127;
    for (int i = 0; i < 15; i++)
        if (a[i]) return false;
    return a[15] == 1;
}

static void connsView(Host& h, const R& r, float hy, float dt) {
    if (!h.haveConns) {
        if (h.haveHello) emptyNote({r.x, hy + 20, r.w, r.b() - (hy + 20) - 8}, L"Reading\x2026");
        return;
    }
    struct Row {
        uint32_t pid = 0;
        std::wstring proc, where, what, local, state, reach;
        std::wstring hosts;                // a service host's label, as in the process list
        std::vector<std::wstring> addrs;   // listening: each address it is bound on
        uint16_t port = 0;
        uint8_t udp = 0;
        bool quiet = false;                // stays on this machine: drawn dimmer
        bool any = false, onlyLocal = true;
        float rx = 0, tx = 0;
    };
    static struct {
        int host = -1;
        uint64_t seq = ~0ull;
        int sort[2] = {-2, -2};
        bool desc[2] = {};
        std::vector<Row> rows[2];
    } built;
    const int mode = g_connMode;
    auto words = [](const std::wstring& a, const std::wstring& b) {
        return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(), static_cast<int>(b.size()), TRUE);
    };
    if (built.host != h.id || built.seq != h.connSeq) {
        built.host = h.id; built.seq = h.connSeq;
        built.sort[0] = built.sort[1] = -2;
        built.rows[0].clear();
        built.rows[1].clear();
        std::unordered_map<uint64_t, size_t> ports;   // program, protocol and port -> its row
        static const wchar_t* states[4] = {L"", L"", L"opening", L"closing"};
        for (const ConnRow& c : h.conns) {
            const proto::Conn& k = c.c;
            const std::wstring proc = c.proc.empty() ? fmt(L"PID %u", k.pid) : c.proc;
            if (!k.udp && k.state != proto::CS_LISTEN) {
                Row row;
                row.pid = k.pid; row.proc = proc; row.where = c.remote; row.what = c.service; row.local = c.local;
                row.port = k.localPort; row.state = states[k.state & 3]; row.rx = k.rxBps; row.tx = k.txBps;
                row.quiet = isLoopback(k.remote, k.v6 != 0);
                built.rows[0].push_back(std::move(row));
                continue;
            }
            const uint64_t key = (uint64_t(k.pid) << 17) | (uint64_t(k.udp) << 16) | k.localPort;
            auto it = ports.find(key);
            if (it == ports.end()) {
                Row row;
                row.pid = k.pid; row.proc = proc; row.what = c.service; row.port = k.localPort; row.udp = k.udp;
                it = ports.emplace(key, built.rows[1].size()).first;
                built.rows[1].push_back(std::move(row));
            }
            Row& row = built.rows[1][it->second];
            row.addrs.push_back(c.local);
            if (addrIsAny(k.local, k.v6 != 0)) row.any = true;
            if (!isLoopback(k.local, k.v6 != 0)) row.onlyLocal = false;
            row.rx = std::max(row.rx, k.rxBps);
            row.tx = std::max(row.tx, k.txBps);
        }
        std::unordered_map<uint32_t, const std::wstring*> hosting;
        for (auto& p : h.procs)
            if (!p.hosts.empty()) hosting[p.pid] = &p.hosts;
        for (auto& table : built.rows)
            for (Row& row : table)
                if (auto it = hosting.find(row.pid); it != hosting.end()) row.hosts = *it->second;
        for (Row& row : built.rows[1]) {
            // Who can reach it: the thing to know about a listening port.
            row.quiet = !row.any && row.onlyLocal;
            row.reach = row.any ? L"any address" : row.onlyLocal ? L"this machine only"
                        : row.addrs.size() == 1 ? row.addrs[0].substr(0, row.addrs[0].rfind(L':'))
                                                : fmt(L"%zu addresses", row.addrs.size());
        }
    }
    std::vector<Row>& rows = built.rows[mode];
    if (built.sort[mode] != g_connSort[mode] || built.desc[mode] != g_connDesc[mode]) {
        built.sort[mode] = g_connSort[mode]; built.desc[mode] = g_connDesc[mode];
        const int c = g_connSort[mode];
        const bool d = g_connDesc[mode];
        // The usual order first; a chosen column is then sorted on top of it.
        std::sort(rows.begin(), rows.end(), [&](const Row& x, const Row& y) {
            if (mode == 0) {
                if (x.rx + x.tx != y.rx + y.tx) return x.rx + x.tx > y.rx + y.tx;
                if (x.quiet != y.quiet) return y.quiet;
                if (int k = words(x.proc, y.proc); k != CSTR_EQUAL) return k == CSTR_LESS_THAN;
                return words(x.where, y.where) == CSTR_LESS_THAN;
            }
            if (x.port != y.port) return x.port < y.port;
            if (x.udp != y.udp) return x.udp < y.udp;
            return words(x.proc, y.proc) == CSTR_LESS_THAN;
        });
        if (c >= 0)
            std::stable_sort(rows.begin(), rows.end(), [&](const Row& p, const Row& q) {
                const Row &x = d ? q : p, &y = d ? p : q;
                if (c == 0) return words(x.proc, y.proc) == CSTR_LESS_THAN;
                if (mode == 0) {
                    if (c == 1) return words(x.where, y.where) == CSTR_LESS_THAN;
                    if (c == 2) return x.port < y.port;
                } else {
                    if (c == 1) return x.udp < y.udp;
                    if (c == 2) return x.port < y.port;
                    if (c == 3) return words(x.reach, y.reach) == CSTR_LESS_THAN;
                }
                return x.rx + x.tx < y.rx + y.tx;
            });
    }

    // The switch between the two tables, each with its count.
    {
        float px = r.x + 14;
        static const wchar_t* names[2] = {L"Connections", L"Listening"};
        for (int i = 0; i < 2; i++) {
            bool chosen = false;
            px += choicePill(px, hy + 1, names[i], std::to_wstring(built.rows[i].size()), mode == i, chosen);
            if (!chosen) continue;
            g_connMode = i;
            g_scroll[P_CONNS] = g_scrollTarget[P_CONNS] = 0;
            usage::opened(viewOf(P_CONNS));
        }
        // How much each one is carrying comes from the same trace as the Files view.
        std::wstring note;
        if (h.connDropped) note = fmt(L"%u more not shown", h.connDropped);
        else if (!h.connRates && h.ioTrace == 1) note = L"traffic figures need administrator rights";
        if (!note.empty() && r.r() - 16 - px > 90) text(r.r() - 16, hy + 4, F_SMALL, col(pal::faint), fit(F_SMALL, note, r.r() - 16 - px - 8), 2);
    }
    hy += 28;
    if (hy + 26 > r.b() - 4) return;   // too short a pane for a list

    // Columns: [0] is the process and takes what is left.
    struct Col { int id; const wchar_t* name; float w; bool right; };
    const float rateW = h.connRates && r.w >= 300 ? 78.f : 0.f;
    std::vector<Col> cols;
    if (mode == 0) {
        const float localW = r.w >= 430 ? 58.f : 0.f;
        const float whereW = std::clamp(r.w - 24 - 8 - rateW - localW - 120, 110.f, 250.f);
        cols = {{0, L"Process", 0, false}, {1, L"Remote", whereW, false}, {2, L"Local port", localW, true}, {3, L"Rate", rateW, true}};
    } else {
        const float reachW = r.w >= 400 ? 122.f : 0.f;
        // No rate here: a listening port carries nothing itself (a UDP port's traffic is in its tooltip),
        // and the room is better spent on which service a svchost.exe is.
        cols = {{0, L"Process", 0, false}, {2, L"Port", r.w >= 360 ? 124.f : 62.f, false}, {1, L"Proto", r.w >= 330 ? 48.f : 0.f, false},
                {3, L"Reach", reachW, false}};
    }
    float fixed = 0;
    for (auto& c : cols) fixed += c.w;
    cols[0].w = std::max(60.f, r.w - 24 - 8 - fixed);
    std::vector<float> cx(cols.size() + 1);
    cx[0] = r.x + 12;
    for (size_t i = 0; i < cols.size(); i++) cx[i + 1] = cx[i] + cols[i].w;
    for (size_t i = 0; i < cols.size(); i++) {
        const Col& c = cols[i];
        if (c.w <= 0) continue;
        R hc{cx[i], hy, c.w, 22};
        const bool act = g_connSort[mode] == c.id;
        std::wstring label = c.name;
        if (act) label += g_connDesc[mode] ? L" \x25BE" : L" \x25B4";
        D2D1_COLOR_F color = act ? col(pal::text) : hover(hc) ? col(pal::text, 0.8f) : col(pal::faint);
        if (c.right) text(hc.r() - 8, hy + 3, F_SMALL, color, label, 2);
        else text(hc.x + 6, hy + 3, F_SMALL, color, label);
        if (!clicked(hc)) continue;
        // Once for the usual direction, again for the other, a third time for the usual order.
        const bool usual = c.right && !(mode == 0 && c.id == 2);   // rates start with the largest; names and ports with the first
        if (!act) { g_connSort[mode] = c.id; g_connDesc[mode] = usual; }
        else if (g_connDesc[mode] == usual) g_connDesc[mode] = !usual;
        else { g_connSort[mode] = -1; g_connDesc[mode] = mode == 0; }
        g_scrollTarget[P_CONNS] = 0;
        usage::sorted(viewOf(P_CONNS));
    }
    fill({r.x + 12, hy + 23, r.w - 24, 1}, col(pal::border));

    const float rowH = 23;
    R body{r.x + 6, hy + 26, r.w - 12, r.b() - (hy + 26) - 8};
    size_t first = tableScroll(P_CONNS, body, rows.size(), rowH, dt);
    if (rows.empty()) {
        emptyNote(body, mode == 0 ? L"No connections open" : L"Nothing is listening");
        return;
    }
    if (g_pass == 1 && !hover(body)) return;

    clipPush(body);
    for (size_t k = first; k < rows.size(); k++) {
        const float y = body.y + k * rowH - g_scroll[P_CONNS];
        if (y > body.b()) break;
        const Row& row = rows[k];
        R line{body.x, y, body.w, rowH};
        const bool hov = hover(line) && hover(body);
        if (g_pass == 1 && !hov) continue;
        if (hov) rfill({line.x, line.y + 1, line.w, line.h - 2}, 5, col(0x171C28));
        const float dimmed = row.quiet ? 0.5f : 1.f;
        for (size_t i = 0; i < cols.size(); i++) {
            const Col& c = cols[i];
            if (c.w <= 0) continue;
            const float x = cx[i] + 6, avail = c.w - 12;
            if (c.id == 0) {
                const float used = text(x, y + 3, F_BODY, col(pal::text, (hov ? 1.f : 0.92f) * dimmed), fit(F_BODY, row.proc, avail));
                if (!row.hosts.empty() && avail - used > 44)
                    text(x + used + 9, y + 5, F_SMALL, col(pal::faint), fit(F_SMALL, row.hosts, avail - used - 9));
            } else if (mode == 0 && c.id == 1) {
                // Where it goes, then what that port usually is, or that the connection is half open.
                const float used = text(x, y + 3, F_BODY, col(pal::text, 0.9f * dimmed), fit(F_BODY, row.where, avail));
                const std::wstring& tag = row.state.empty() ? row.what : row.state;
                if (!tag.empty() && avail - used > 34)
                    text(x + used + 8, y + 5, F_SMALL, row.state.empty() ? col(pal::faint) : acc(pal::warn, 0.9f, 0.1f), fit(F_SMALL, tag, avail - used - 8));
            } else if (mode == 0 && c.id == 2) {
                text(cx[i + 1] - 8, y + 3, F_BODY, col(pal::faint), std::to_wstring(row.port), 2);
            } else if (mode == 1 && c.id == 1) {
                text(x, y + 3, F_BODY, col(pal::dim, dimmed), row.udp ? L"UDP" : L"TCP");
            } else if (mode == 1 && c.id == 2) {
                const float used = text(x, y + 3, F_BODY, col(pal::text, 0.9f * dimmed), std::to_wstring(row.port));
                if (!row.what.empty() && avail - used > 34) text(x + used + 8, y + 5, F_SMALL, col(pal::faint), fit(F_SMALL, row.what, avail - used - 8));
            } else if (mode == 1 && c.id == 3) {
                text(x, y + 3, F_BODY, col(row.quiet ? pal::faint : pal::dim), fit(F_BODY, row.reach, avail));
            } else {
                const float rate = row.rx + row.tx, heat = rateHeat(rate);
                if (heat > 0) rfill({cx[i] + 3, y + 3, c.w - 6, rowH - 6}, 4, acc(row.tx > row.rx ? pal::netTx : pal::netRx, 0.025f + 0.20f * heat, heat * 0.4f));
                if (rate >= 1) text(cx[i + 1] - 8, y + 3, F_BODY, col(pal::text, 0.9f), rateStr(rate), 2);
            }
        }

        if (hov && clicked(line, 1)) {
            auto* q = new UiReq{REQ_PROC_MENU, h.id, row.pid, row.proc, h.name, h.local};
            q->from = viewOf(P_CONNS);
            q->sortedBy = g_connSort[mode];
            post(q);
        }
        if (hov && g_pass == 1) {
            std::vector<TipLine> lines = {{pal::text, row.proc + fmt(L"   \x00B7   PID %u", row.pid)}};
            if (mode == 0) {
                // Windows lists the two ends, not which of them made the call.
                lines.push_back({pal::netRx, L"remote " + row.where + (row.what.empty() ? L"" : L"   \x00B7   " + row.what) +
                                                 (row.state.empty() ? L"" : L"   \x00B7   " + row.state)});
                lines.push_back({pal::dim, L"local " + row.local + (row.quiet ? L"   \x00B7   stays on this machine" : L"")});
            } else {
                lines.push_back({pal::netRx, std::wstring(row.udp ? L"UDP" : L"TCP") + fmt(L" port %u", row.port) +
                                                 (row.what.empty() ? L"" : L"   \x00B7   " + row.what) + L"   \x00B7   " + row.reach});
                if (!row.any)
                    for (size_t i = 0; i < row.addrs.size() && i < 6; i++) lines.push_back({pal::dim, row.addrs[i]});
            }
            if (h.connRates && row.rx + row.tx >= 1)
                lines.push_back({pal::dim, L"receiving " + rateStr(row.rx) + L"   \x00B7   sending " + rateStr(row.tx)});
            describeProc(h, row.pid, lines, false);
            const bool below = y + rowH + 2 + 8 + 16.f * lines.size() < G.H - 8;
            floatTip(in.mx, below ? y + rowH + 2 : y - 2, lines, !below);
        }
    }
    clipPop();
    tableScrollbar(P_CONNS, r, body, rows.size(), rowH);
}

// ---------------------------------------------------------------- panes ----
// What every graph pane needs to draw the selected machine.
struct PaneCtx {
    Host& h;
    const proto::Fast& f;   // the readout snapshot
    double now, window, tR, tL;
};

// A graph pane is picked up by the strip its title sits in.
static void paneGrip(int pane, const R& r) { grip(pane, {r.x, r.y, r.w, std::min(52.f, r.h)}); }

// The machine is not connected (yet): the pane keeps its place, and the
// largest one says what is going on.
static void waitingPane(const Host& h, int pane, const R& r, bool message) {
    rfill(r, 12, col(pal::panel));
    rstroke(r, 12, col(pal::border));
    text(r.x + 16, r.y + 12, F_TITLE, col(pal::faint), fit(F_TITLE, kPaneTitle[pane], r.w - 32));
    paneGrip(pane, r);
    if (!message || r.h < 110) return;
    const std::wstring what = h.state == HostState::Offline ? L"Can't reach " + h.target : L"Connecting to " + h.target;
    text(r.x + r.w * 0.5f, r.y + r.h * 0.5f - 22, F_MED, col(pal::text), fit(F_MED, what, r.w - 32), 1);
    text(r.x + r.w * 0.5f, r.y + r.h * 0.5f + 6, F_SMALL, col(h.state == HostState::Offline ? pal::bad : pal::dim),
         fit(F_SMALL, h.status, r.w - 32), 1);
}

static void cpuPane(const PaneCtx& c, const R& r) {
    Host& h = c.h;
    const proto::Fast& f = c.f;
    const double window = c.window, tR = c.tR;
    {
        R g = panel(r, L"CPU", pal::cpu, shortCpu(h.cpuName), fmt(L"%.0f%%", f.cpu),
                    fmt(L"kernel %.0f%%   \x00B7   %u processes   \x00B7   %u threads", f.cpuKernel, h.nproc, h.nthreads));
        paneGrip(P_CPU, r);
        drawGrid(g, window, tR);
        GraphStyle k;
        k.color = pal::kernel; k.fillA = 0.07f; k.lineW = 1.f; k.glow = false; k.boost = 0.2f;
        GraphStyle c;
        c.color = pal::cpu;
        drawSeries(gkey(h, 1), h, h.cpu, g, 100, window, tR, c);
        drawSeries(gkey(h, 2), h, h.cpuKernel, g, 100, window, tR, k);
        {   // whole-machine findings (hardware errors, a pending restart, USB) share this panel with the processor's own
            R sys = healthChip(h, g, proto::HG_SYSTEM, -1, 0.9f, 0, proto::HG_USB);
            healthChip(h, g, proto::HG_CPU, -1, 0.9f, sys.w > 0 ? 22.f : 0.f);
        }
        uint64_t idx; float x;
        if (graphProbe(h, g, window, tR, idx, x))
            tooltip(g, x, {{pal::dim, fmt(L"%.1f s ago", tR - h.timeAt(idx))},
                           {pal::cpu, fmt(L"CPU %.1f%%", h.cpu.at(idx))},
                           {pal::kernel, fmt(L"Kernel %.1f%%", h.cpuKernel.at(idx))}});
    }
}

// Every logical processor: a small graph each, or the heat map.
static void coresPane(const PaneCtx& c, const R& r) {
    Host& h = c.h;
    float peak = 0;
    for (float v : c.f.cores) peak = std::max(peak, v);
    R hm = panel(r, L"LOGICAL PROCESSORS", pal::cpu, L"", L"",
                 fmt(L"%u cores   \x00B7   %u threads   \x00B7   busiest %.0f%%", h.cores, h.logical, peak));
    paneGrip(P_CORES, r);
    if (g_coresView == 1) coreHeat(h, hm, c.window, c.tR);
    else coreTiles(h, hm, c.window, c.tR, c.f.cores);
}

static void memoryPane(const PaneCtx& c, const R& r) {
    Host& h = c.h;
    const proto::Fast& f = c.f;
    const double window = c.window, tR = c.tR, now = c.now;
    {
        double used = double(f.memTotal - f.memAvail);
        R g = panel(r, L"MEMORY", pal::mem,
                    bytesStr(used) + L" / " + bytesStr(double(f.memTotal)),
                    f.memTotal ? fmt(L"%.0f%%", used / double(f.memTotal) * 100.0) : L"",
                    L"committed " + bytesStr(double(f.commitUsed)) + L" / " + bytesStr(double(f.commitLimit)) +
                        (h.memLists ? L"" : L"   \x00B7   cached " + bytesStr(double(f.cached))));
        paneGrip(P_MEMORY, r);

        // What the memory is doing, under the graph: a bar split into in use,
        // modified, standby and free, their sizes, and the one thing that can
        // be done about it. Standby is cache that Windows gives up on demand.
        if (h.memLists && f.memTotal && g.h >= 120) {
            Dyn dyn;
            const double total = double(f.memTotal);
            const double parts[4] = {
                std::max(0.0, total - double(h.memModified) - double(h.memStandby) - double(h.memFree)),
                double(h.memModified), double(h.memStandby), double(h.memFree)};
            static const uint32_t colors[4] = {pal::mem, pal::warn, pal::standby, pal::faint};
            static const wchar_t* names[4] = {L"In use", L"Modified", L"Standby", L"Free"};
            static const wchar_t* notes[4] = {L"held by programs and Windows", L"waiting to be written to disk",
                                              L"cache, given up the moment it is needed", L"holds nothing"};
            std::wstring labels[4];
            float cw[4] = {};
            for (int i = 1; i < 4; i++) {
                labels[i] = std::wstring(names[i]) + L" " + bytesStr(parts[i]);
                cw[i] = 12 + textW(F_SMALL, labels[i]);
            }

            // The button, or for a while after it was used, what came of it.
            const bool offer = h.canPurge || h.local;
            const double age = now - h.purgeAt.load();
            std::wstring status;
            uint32_t statusColor = pal::dim;
            if (age < 20.0) {
                if (h.purgeWorked()) {
                    status = L"Cleared " + bytesStr(double(h.purgeFreed));
                    statusColor = pal::ok;
                } else if (age < 8.0) {
                    status = L"Clearing\x2026";
                } else {
                    status = L"No change";
                    statusColor = pal::warn;
                }
            }
            const std::wstring btnLabel = L"Clear standby";
            const float slotW = !status.empty() ? textW(F_SMALL, status) : offer ? textW(F_BODY, btnLabel) + 22 : 0;

            // Flow the three sizes, then the button at the right end of the last row if it fits there.
            const float W = g.w - 4, gap = 12, rowH = 22;
            float cx[4] = {}, x = 0;
            int row[4] = {}, rows = 1;
            for (int i = 1; i < 4; i++) {
                if (x > 0 && x + cw[i] > W) { rows++; x = 0; }
                cx[i] = x;
                row[i] = rows - 1;
                x += cw[i] + gap;
            }
            if (slotW > 0 && x + slotW > W) rows++;
            const float stripH = 6 + 7 + rows * rowH;
            R strip{g.x + 2, g.b() - stripH + 2, W, stripH - 2};
            g.h -= stripH + 8;

            R bar{strip.x, strip.y, strip.w, 6};
            rfill(bar, 3, col(pal::track));
            float bx = bar.x;
            for (int i = 0; i < 4; i++) {
                float w = static_cast<float>(bar.w * parts[i] / total);
                if (i < 3 && w >= 1.5f)
                    rfill({bx, bar.y, w - 1, bar.h}, 2, i == 0 ? acc(colors[i], 0.95f, 0.25f) : acc(colors[i], 0.85f, 0.1f));
                bx += w;
            }
            const float y0 = bar.b() + 7;
            for (int i = 1; i < 4; i++) {
                float px = strip.x + cx[i], py = y0 + row[i] * rowH;
                if (i == 3) rstroke({px + 0.5f, py + 7.5f, 6, 6}, 2, col(pal::faint));
                else rfill({px, py + 7, 7, 7}, 2, acc(colors[i], 1.f, 0.2f));
                text(px + 12, py + 2, F_SMALL, col(pal::dim), labels[i]);
            }
            R slot{strip.r() - slotW, y0 + (rows - 1) * rowH, slotW, 20};
            if (!status.empty()) {
                text(slot.r(), slot.y + 2, F_SMALL, statusColor == pal::dim ? col(pal::dim) : acc(statusColor, 1.f, 0.15f), status, 2);
            } else if (offer && button(slot, btnLabel)) {
                g_modal.kind = M_PURGE;
                g_modal.purgeId = h.id;
                g_modal.purgeName = h.name.empty() ? h.target : h.name;
                g_modal.purgeBytes = double(h.memStandby);
                g_modal.purgeCan = h.canPurge;
                g_modal.purgeOther = !h.local;
            }
            if (g_pass == 1 && hover(strip) && !hover(slot)) {
                std::vector<TipLine> tip;
                for (int i = 0; i < 4; i++)
                    tip.push_back({colors[i], fmt(L"%s %s  (%.0f%%)   \x00B7   %s", names[i], bytesStr(parts[i]).c_str(),
                                                  parts[i] / total * 100.0, notes[i])});
                floatTip(in.mx, strip.y - 6, tip, true);
            }
        }
        drawGrid(g, window, tR);
        // The standby cache sits on top of what is in use, in the colour it has in the bar below:
        // the band between the two lines is memory that holds something but is there for the taking.
        if (h.memLists) {
            GraphStyle sb;
            sb.color = pal::standby; sb.fillA = 0.09f; sb.lineW = 1.3f; sb.glow = false; sb.boost = 0.3f;
            drawSeries(gkey(h, 8), h, h.memWithStandby, g, 100, window, tR, sb);
        }
        GraphStyle m;
        m.color = pal::mem;
        drawSeries(gkey(h, 3), h, h.mem, g, 100, window, tR, m);
        const R chip = healthChip(h, g, proto::HG_MEMORY);
        // Memory read back from disk because RAM ran short: the figure that tells "full" from "short".
        if (h.procSeq) cornerNote(g, chip, fmt(L"%.0f hard faults/s", h.hardFaults), h.hardFaults >= 1000 ? pal::warn : pal::faint);
        uint64_t idx; float x;
        if (graphProbe(h, g, window, tR, idx, x)) {
            std::vector<TipLine> tip = {{pal::dim, fmt(L"%.1f s ago", tR - h.timeAt(idx))},
                                        {pal::mem, fmt(L"In use %.1f%%", h.mem.at(idx))}};
            if (h.memLists) tip.push_back({pal::standby, fmt(L"Standby %.1f%%", std::max(0.f, h.memWithStandby.at(idx) - h.mem.at(idx)))});
            tooltip(g, x, tip);
        }
    }
}

// Every graphics adapter shares the one pane: side by side while there is the
// width for it, otherwise one above the other.
static void gpuPane(const PaneCtx& c, const R& r) {
    Host& h = c.h;
    const proto::Fast& f = c.f;
    const double window = c.window, tR = c.tR, tL = c.tL;
    {
        const int ng = static_cast<int>(std::min<size_t>(h.gpus.size(), 3));
        if (!ng) {
            rfill(r, 12, col(pal::panel));
            rstroke(r, 12, col(pal::border));
            text(r.x + 16, r.y + 12, F_TITLE, acc(pal::gpu, 1.f, 0.25f), L"GPU");
            text(r.x + 16, r.y + 31, F_SMALL, col(pal::dim), fit(F_SMALL, L"no graphics adapter reported", r.w - 32));
            paneGrip(P_GPU, r);
            return;
        }
        const float pw = (r.w - GAP * (ng - 1)) / ng, ph = (r.h - GAP * (ng - 1)) / ng;
        const bool stack = ng > 1 && pw < 190 && ph >= 110;
        uint64_t idx; float x;
        for (int gi = 0; gi < ng; gi++) {
            const GpuDesc& gd = h.gpus[gi];
            proto::GpuSample gs;
            if (gi < static_cast<int>(f.gpus.size())) gs = f.gpus[gi];
            std::wstring stats = L"VRAM " + bytesStr(double(gs.dedicatedUsed)) + L" / " + bytesStr(double(gd.dedicatedTotal));
            if (gs.temp > 0) stats += fmt(L"   \x00B7   %.0f \x00B0" L"C", gs.temp);
            R pr = stack ? R{r.x, r.y + floorf(gi * (ph + GAP)), r.w, floorf(ph)} : R{r.x + floorf(gi * (pw + GAP)), r.y, floorf(pw), r.h};
            std::wstring big = fmt(L"%.0f%%", gs.util);
            R gg = panel(pr, ng > 1 ? fmt(L"GPU %d", gi) : L"GPU", pal::gpu, shortGpu(gd.name), big, stats);
            paneGrip(P_GPU, pr);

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

            // Legend in the graph's top-left corner, over the lines, wrapping if
            // needed, and leaving the top-right corner to a health chip if there is one.
            const R flagged = healthChip(h, gg, proto::HG_GPU, gi, 0.62f);
            {
                Dyn dyn;
                float lx = gg.x + 4, ly = gg.y + 3;
                auto chip = [&](uint32_t color, const std::wstring& label) {
                    float w = 22 + textW(F_SMALL, label);
                    float edge = flagged.w > 0 && ly < flagged.b() ? flagged.x - 2 : gg.r() - 2;
                    if (lx + w > edge && lx > gg.x + 4) { lx = gg.x + 4; ly += 19; }
                    else if (lx + w > edge) ly += 22;   // not even the first fits beside the chip: start below it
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
}

static void diskPane(const PaneCtx& c, const R& r) {
    Host& h = c.h;
    const proto::Fast& f = c.f;
    const double window = c.window, tR = c.tR, tL = c.tL;
    {
        float rd = 0, wr = 0, busiest = 0;
        int busyIdx = -1;
        for (int i = 0; i < static_cast<int>(f.disks.size()); i++) {
            rd += f.disks[i].readBps;
            wr += f.disks[i].writeBps;
            if (f.disks[i].active > busiest) { busiest = f.disks[i].active; busyIdx = i; }
        }
        std::wstring stats = L"read " + rateStr(rd) + L"   \x00B7   write " + rateStr(wr);
        const int busyNo = busyIdx >= 0 && busyIdx < static_cast<int>(h.disks.size()) ? h.disks[busyIdx].number : busyIdx;
        if (busyIdx >= 0 && busiest >= 1.f) stats += fmt(L"   \x00B7   Disk %d %.0f%% active", busyNo, busiest);
        std::wstring sub;
        for (size_t i = 0; i < h.vols.size() && i < 4; i++)
            sub += (i ? L"   " : L"") + h.vols[i].name + L" " + bytesStr(double(h.vols[i].free)) + L" free";
        R g = panel(r, fmt(L"DISK%s", h.disks.size() > 1 ? fmt(L"S  \x00D7%zu", h.disks.size()).c_str() : L""),
                    pal::diskR, sub, rateStr(rd + wr), stats, F_MED);
        paneGrip(P_DISK, r);
        float vmax = niceBytes(std::max(seriesMax(h, h.diskR, tL), seriesMax(h, h.diskW, tL)), 1048576.f);
        drawGrid(g, window, tR);
        GraphStyle a;
        a.color = pal::diskR; a.fillA = 0.07f;
        GraphStyle b;
        b.color = pal::diskW; b.fillA = 0.07f;
        drawSeries(gkey(h, 6), h, h.diskR, g, vmax, window, tR, a);
        drawSeries(gkey(h, 7), h, h.diskW, g, vmax, window, tR, b);
        { Dyn dyn; text(g.x + 4, g.y + 2, F_SMALL, col(pal::faint), rateStr(vmax)); }
        const R chip = healthChip(h, g, proto::HG_STORAGE, -1, 0.8f);
        // How long a transfer takes on the disk that is working hardest: a busy disk that
        // answers in a millisecond is fine, one that takes a hundred is what everything waits for.
        if (busyIdx >= 0 && busiest >= 1.f && f.disks[busyIdx].responseMs >= 0) {
            const float ms = f.disks[busyIdx].responseMs;
            std::wstring note = msStr(ms) + L" response";
            if (f.disks.size() > 1) note = fmt(L"Disk %d  \x00B7  ", busyNo) + note;
            cornerNote(g, chip, note, ms >= 100 ? pal::warn : pal::faint);
        }
        uint64_t idx; float x;
        if (graphProbe(h, g, window, tR, idx, x))
            tooltip(g, x, {{pal::dim, fmt(L"%.1f s ago", tR - h.timeAt(idx))},
                           {pal::diskR, L"Read " + rateStr(h.diskR.at(idx))},
                           {pal::diskW, L"Write " + rateStr(h.diskW.at(idx))}});
    }
}

static void netPane(const PaneCtx& c, const R& r) {
    Host& h = c.h;
    const proto::Fast& f = c.f;
    const double window = c.window, tR = c.tR, tL = c.tL;
    {
        uint64_t idx; float x;
        R n = panel(r, L"NETWORK", pal::netRx, h.netLink.empty() ? L"physical adapters" : h.netLink,
                    L"\x2193 " + rateStr(f.netRx) + L"   \x2191 " + rateStr(f.netTx), L"receive   \x00B7   send", F_MED);
        paneGrip(P_NET, r);
        float nmax = niceBytes(std::max(seriesMax(h, h.netRx, tL), seriesMax(h, h.netTx, tL)), 102400.f);
        drawGrid(n, window, tR);
        GraphStyle rx;
        rx.color = pal::netRx; rx.fillA = 0.07f;
        GraphStyle tx;
        tx.color = pal::netTx; tx.fillA = 0.07f;
        drawSeries(gkey(h, 4), h, h.netRx, n, nmax, window, tR, rx);
        drawSeries(gkey(h, 5), h, h.netTx, n, nmax, window, tR, tx);
        { Dyn dyn; text(n.x + 4, n.y + 2, F_SMALL, col(pal::faint), rateStr(nmax)); }
        healthChip(h, n, proto::HG_NETWORK, -1, 0.8f);
        if (graphProbe(h, n, window, tR, idx, x))
            tooltip(n, x, {{pal::dim, fmt(L"%.1f s ago", tR - h.timeAt(idx))},
                           {pal::netRx, L"\x2193 " + rateStr(h.netRx.at(idx))},
                           {pal::netTx, L"\x2191 " + rateStr(h.netTx.at(idx))}});
    }
}

// Right-click anywhere on a pane that has not used the click itself: views,
// hiding, bringing panes back.
static void paneMenu(int pane, const R& r) {
    if (g_pass != 1 || !clicked(r, 1)) return;
    auto* q = new UiReq{REQ_PANE_MENU};
    q->pane = pane;
    q->shown = shownPanes();
    q->coresView = g_coresView;
    post(q);
    usage::did(usage::Did::PaneMenu);
}

// The place kept for the pane in hand: an empty frame, or one around the list whose tabs it would join.
static void drawSpot(const R& r, bool empty, float k) {
    Dyn dyn;
    if (empty) rfill(r, 12, acc(pal::cpu, 0.012f * k, 0.f));
    rstroke(r, 12, acc(pal::cpu, 0.35f * k, 0.f), 1.5f);
}
// What lifts that pane off the page: a shadow under it, and a bright frame.
static void drawLift(const R& r, bool frame, float k) {
    Dyn dyn;
    if (frame) return rstroke({r.x - 1, r.y - 1, r.w + 2, r.h + 2}, 13, acc(pal::cpu, 0.95f * k, 0.35f), 2.f);
    for (int i = 7; i > 0; i--) rfill({r.x - i * 3, r.y - i * 3 + 5, r.w + i * 6, r.h + i * 6}, 12.f + i * 3, col(0x000000, 0.12f * k));
    rfill(r, 12, col(pal::bg));   // several graphics cards leave gaps in their pane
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
        in.down = g_in.down;
        in.released = g_in.ups > 0;
        in.lost = std::exchange(g_in.lost, false);
        g_in.clicks.clear();
        g_in.keys.clear();
        g_in.chars.clear();
        g_in.wheel = 0;
        g_in.ups = 0;
    }
    for (auto& c : in.clicks) { c.x /= G.scale; c.y /= G.scale; }

    // What the menus and buttons asked for since the last frame.
    {
        std::vector<std::pair<int, int>> cmds;
        {
            std::lock_guard<std::mutex> lk(g_cmdMu);
            cmds.swap(g_cmds);
        }
        if (!g_root) g_root = defaultLayout();
        for (auto [kind, arg] : cmds) {
            g_drag.kind = 0;   // the tree is about to change under whatever was being dragged
            g_dirty = 2;
            switch (kind) {
                case C_TOGGLE_PANE:
                    if (arg > P_MACHINES && arg < P_COUNT) {
                        if (leafOf(arg)) {
                            hidePane(arg);
                            usage::layoutChanged("hidden", paneView(arg));
                        } else {
                            showPane(arg);
                            usage::layoutChanged("shown", paneView(arg));
                        }
                    }
                    break;
                case C_RESET_LAYOUT:
                    g_root = defaultLayout();
                    g_machinesW = 252;
                    g_layoutRev++;
                    usage::layoutChanged("reset", usage::View::Count);
                    break;
                case C_CORES_VIEW: choose(g_coresView, arg ? 1 : 0, usage::Setting::Processors, "pane_menu"); break;
                case C_SETTINGS:
                    if (g_modal.kind == M_NONE) {
                        g_modal.kind = M_SETTINGS;
                        usage::did(usage::Did::Settings);
                    }
                    break;
                case C_SHOW_HEALTH: {
                    if (!((g_look.views >> static_cast<int>(usage::View::Health)) & 1)) usage::opened(usage::View::Health);
                    if (!leafOf(P_HEALTH)) showPane(P_HEALTH);
                    if (Node* l = leafOf(P_HEALTH))
                        l->active = static_cast<int>(std::find(l->panes.begin(), l->panes.end(), static_cast<int>(P_HEALTH)) - l->panes.begin());
                    g_scroll[P_HEALTH] = g_scrollTarget[P_HEALTH] = 0;
                    g_layoutRev++;
                    break;
                }
            }
        }
    }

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
        if (k == VK_DOWN || k == VK_TAB) {
            selIdx = (selIdx + 1) % n;
        } else if (k == VK_UP) {
            selIdx = (selIdx + n - 1) % n;
        } else if (k == VK_F3) {
            g_showStats = !g_showStats;
            usage::changed(usage::Setting::FrameTime, g_showStats, "keyboard");
            continue;
        } else {
            continue;
        }
        if (n > 1) usage::did(usage::Did::SwitchMachineByKey);
        sel = g_hosts[selIdx].get();
        g_sel = sel->id;
        resetScroll();
    }

    if (!modalOpen && !in.chars.empty()) {
        // Nothing here takes typed text. That someone tried is worth knowing (never what they typed): once for each go at it.
        static double typedAt = -1e9;
        bool typed = false;
        for (wchar_t ch : in.chars) {
            if (ch == 3) usage::did(usage::Did::TriedCopy);
            else if (ch == 6) usage::did(usage::Did::TriedFind);
            else if (ch > 32) typed = true;
        }
        if (typed && now - std::exchange(typedAt, now) > 3) usage::did(usage::Did::TriedTyping);
    }

    // Place the panes. A drag in progress is followed first, so the frame shows where things are now.
    updateDrag(modalOpen, now);
    // Until detailed usage statistics have been answered, a bar along the bottom asks, once.
    const bool askUsage = telemetry::undecided() && G.W >= 700;
    // Above it, while there is a newer version (or this run is one), the update bar.
    static update::Status ust;
    if (update::seq() != ust.seq) ust = update::status();
    const bool showUpdate = updateBarShown(ust) && G.W >= 700;
    const float barsH = (askUsage ? 58.f : 0.f) + (showUpdate ? 58.f : 0.f);
    const R area{12, 62, G.W - 24, G.H - 62 - 12 - barsH};
    const bool roomForPanes = area.w >= 200 && area.h >= 150;
    if (!roomForPanes) { g_drag.kind = 0; g_hand.leaf.panes.clear(); }
    Node* shown = g_drag.kind == 3 && g_drag.preview ? g_drag.preview.get() : g_root.get();
    std::vector<Node*> leaves;
    leavesOf(*shown, leaves);
    if (roomForPanes) {
        place(*g_root, area);
        if (shown != g_root.get()) place(*shown, area);
        movePanes(leaves, headingWidth(g_hand.leaf, sel), dt);
    }
    const bool inHand = !g_hand.leaf.panes.empty();
    // While the selected machine is not connected, the largest graph pane says so.
    Node* largest = nullptr;
    for (Node* l : leaves)
        if (!isList(l->panes[0]) && l->panes[0] != P_MACHINES && (!largest || l->r.w * l->r.h > largest->r.w * largest->r.h)) largest = l;

    // Anything the static layer shows goes into this signature; when it
    // changes, the layer is repainted.
    uint64_t sig = 1469598103934665603ull;
    auto mix = [&](uint64_t v) { sig = (sig ^ v) * 1099511628211ull; };
    mix(g_hosts.size()); mix(g_sel); mix(G.theme); mix(G.pw); mix(G.ph); mix(g_windowIdx); mix(g_rateIdx);
    mix(g_sortCol); mix(g_sortDesc); mix(g_fileSort); mix(g_fileDesc); mix(g_showStats); mix(static_cast<uint64_t>(now * 4.0));
    mix(g_connMode); mix(g_connSort[0]); mix(g_connSort[1]); mix(g_connDesc[0]); mix(g_connDesc[1]);
    mix(g_modal.kind); mix(g_layoutRev); mix(g_coresView); mix(g_chipLevel); mix(g_drag.kind); mix(askUsage);
    mix(showUpdate); mix(ust.seq); mix(inHand);
    for (Node* l : leaves) mix(l->moving + 2 * l->kept);
    for (float v : g_scroll) {
        uint32_t scrollBits;
        memcpy(&scrollBits, &v, 4);
        mix(scrollBits);
    }
    for (auto& h : g_hosts) {
        mix(h->id); mix(static_cast<uint64_t>(h->state)); mix(h->procSeq); mix(h->healthSeq); mix(h->ioTrace); mix(h->epoch); mix(h->haveHello);
        mix(h->connSeq);
        mix(h->n > 0); mix(now - h->lastArrival > 3.0);
        for (wchar_t ch : h->status) mix(ch);
    }
    static uint64_t lastSig = 0;
    if (sig != lastSig) { lastSig = sig; g_dirty = std::max(g_dirty, 1); }
    bool moved = in.mx != g_lastMx || in.my != g_lastMy;
    if (moved && g_lastMx > -1e4f && in.mx > -1e4f) g_pointerMoved = now;
    g_lastMx = in.mx; g_lastMy = in.my;
    g_busy = (inHand || g_drag.kind == 1) && (now - g_pointerMoved < 0.1 || g_hand.leaf.moving ||
             std::any_of(leaves.begin(), leaves.end(), [](const Node* l) { return l->moving; }));
    // Input can change state during the dynamic pass, after the static layer
    // was painted, so repaint on the following frame as well. (Nothing takes
    // notice of the pointer while a pane is in hand, and that is not in the layer.)
    if ((moved && g_drag.kind != 3) || !in.clicks.empty() || !in.keys.empty() || !in.chars.empty() || in.wheel != 0) g_dirty = 2;

    // For the usage statistics: what this frame shows, and whether anybody is using it.
    if (!in.clicks.empty() || !in.keys.empty() || !in.chars.empty() || in.wheel != 0 || (g_pointerMoved == now && g_look.front))
        g_look.lastInput = now;
    g_look.views = 0;
    if (modalOpen) g_look.at = usage::View::Count;
    g_look.machine = sel ? sel->id : 0;
    g_look.otherPc = sel && !sel->local;
    g_look.filesBlocked = sel && sel->haveHello ? sel->ioTrace : 0;
    const int sortedBy[4] = {g_sortCol, g_fileSort, g_connSort[0], g_connSort[1]};
    std::copy(sortedBy, sortedBy + 4, g_look.sortedBy);

    int cursor = 0;
    auto ui = [&] {
        cursor = 0;
        // While something is being dragged, nothing underneath reacts to the mouse.
        g_block = modalOpen || g_drag.kind == 1 || inHand;
        if (sel) header(*sel, now);
        std::optional<PaneCtx> ctx;
        if (sel && sel->haveHello) {
            const double tR = tRightOf(*sel, now), window = kWindows[g_windowIdx];
            ctx.emplace(PaneCtx{*sel, snapOf(*sel, now, 0).f, now, window, tR, tR - window});
        }
        auto drawPane = [&](Node& l) {
            const R& r = l.at;
            if (r.w < 60 || r.h < 36) return;
            const int pane = l.panes[l.active], tips = g_tipsShown;
            g_gliding = l.moving;
            if (pane == P_MACHINES) machinesPane(r, now, dt);
            else if (!sel) return;
            else if (isList(pane)) listPane(l, *sel, dt);
            else if (!ctx) waitingPane(*sel, pane, r, &l == largest || (&l == &g_hand.leaf && largest && largest->kept));
            else if (pane == P_CPU) cpuPane(*ctx, r);
            else if (pane == P_CORES) coresPane(*ctx, r);
            else if (pane == P_MEMORY) memoryPane(*ctx, r);
            else if (pane == P_GPU) gpuPane(*ctx, r);
            else if (pane == P_DISK) diskPane(*ctx, r);
            else if (pane == P_NET) netPane(*ctx, r);
            paneMenu(pane, r);
            if (g_pass != 1 || (!ctx && !isList(pane) && pane != P_MACHINES)) return;
            noteUse(pane, r, g_tipsShown != tips, now);
            // A click that is still here did nothing, unless it takes hold of a heading or only brought the window to the front.
            if (!in.clicks.empty() && g_drag.kind == 0 && g_look.front && clicked(r)) usage::deadClick(viewOf(pane));
        };
        // A pane on the move is no part of the static layer. It is drawn in one go every frame,
        // what stands still in it first, so that it covers whatever it passes over.
        auto drawWhole = [&](Node& l) {
            g_pass = 0;
            drawPane(l);
            g_pass = 1;
            drawPane(l);
        };
        if (roomForPanes) {
            const bool tab = inHand && std::none_of(leaves.begin(), leaves.end(), [](const Node* l) { return l->kept; });
            for (Node* l : leaves)
                if (!l->moving && !l->kept) drawPane(*l);
            if (g_pass == 1) {
                if (inHand && !tab) drawSpot(g_hand.spot.rect(), true, g_hand.shown);
                for (Node* l : leaves)
                    if (l->moving) drawWhole(*l);
                if (tab) drawSpot(g_hand.spot.rect(), false, g_hand.shown);
            }
            if (!inHand) {
                g_block = modalOpen;
                gaps(*g_root, cursor);
            }
            if (g_drag.kind == 3) cursor = 3;
        }
        if (askUsage) {
            g_block = modalOpen || g_drag.kind != 0 || inHand;
            const R bar{12, G.H - 12 - 48, G.W - 24, 48};
            rfill(bar, 12, col(pal::panel));
            rstroke(bar, 12, acc(pal::cpu, 0.45f, 0.15f));
            const R details{bar.r() - 12 - 132, bar.y + 8, 132, 32};
            const R no{details.x - 8 - 100, bar.y + 8, 100, 32};
            const R yes{no.x - 8 - 186, bar.y + 8, 186, 32};
            const float tw = yes.x - 14 - (bar.x + 16);
            const std::wstring what = L"Adds to the anonymous install count: the views you use and for how long, what you change, "
                                      L"whether connecting works. Never machine names, addresses, processes or files.";
            text(bar.x + 16, bar.y + 6, F_BOLD, col(pal::text),
                 fit(F_BOLD, telemetry::askAgain() ? L"Detailed usage now covers more than when you agreed to it. Still OK?"
                                                   : L"Share how you use Farsight, to help improve it?", tw));
            text(bar.x + 16, bar.y + 26, F_SMALL, col(pal::dim),
                 textW(F_SMALL, what) <= tw ? what
                                            : fit(F_SMALL, L"Views, settings, whether connecting works. Never names, addresses, processes or files.", tw));
            if (button(yes, L"Share detailed usage", 1)) telemetry::setDetailed(true, "banner", usageExtras());
            if (button(no, L"No thanks")) telemetry::setDetailed(false, "banner", {});
            if (button(details, L"What's collected")) g_modal.kind = M_USAGE;
        }
        if (showUpdate) {
            g_block = modalOpen || g_drag.kind != 0 || inHand;
            updateBar({12, G.H - 12 - 48 - (askUsage ? 58.f : 0.f), G.W - 24, 48}, ust);
        }
        if (inHand && g_pass == 1) {
            g_block = true;
            drawLift(g_hand.leaf.at, false, g_hand.shown);
            drawWhole(g_hand.leaf);
            drawLift(g_hand.leaf.at, true, g_hand.shown);
        }
        drawTips();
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
    if (g_cursor.exchange(cursor) != cursor) PostMessageW(g_hwnd, WM_APP_CURSOR, 0, 0);
    prof(1, tp);
    g_prof[2] += (g_buildAcc * 1000.0 - g_prof[2]) * 0.05;
    g_prof[3] += (g_buildCount - g_prof[3]) * 0.05;
    g_buildAcc = 0;
    g_buildCount = 0;
    g_reshapeAcc = 0;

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

// ----------------------------------------------------- usage statistics ----
// Can anybody see the window? Not while it is minimised, on another virtual desktop
// or behind other windows, nor while the PC is locked or its screen is off.
static std::atomic<bool> g_locked{false}, g_screenOff{false};   // the window thread's to say
static bool inView() {
    if (IsIconic(g_hwnd) || g_locked || g_screenOff) return false;
    if (g_background) return true;   // an automated run sits behind everything on purpose
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(g_hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return false;
    RECT rc;
    if (!GetWindowRect(g_hwnd, &rc)) return false;
    for (int i = 0; i < 9; i++) {
        const HWND w = WindowFromPoint({rc.left + (rc.right - rc.left) * (1 + i % 3 * 2) / 6, rc.top + (rc.bottom - rc.top) * (1 + i / 3 * 2) / 6});
        if (w && GetAncestor(w, GA_ROOT) == g_hwnd) return true;
    }
    return false;
}

// What came of ending a process or clearing standby memory, once that shows in
// the machine's own numbers. closing: Farsight is about to, so now or never.
static void followUp(double now, bool closing) {
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& h : g_hosts) {
        const bool online = h->state == HostState::Online, late = now - h->purgeAt.load() > 20;
        if (!h->purgeTold && (h->purgeWorked() || late || closing)) {
            h->purgeTold = true;
            usage::standbyCleared(h->purgeWorked()  ? telemetry::Word("cleared")
                                  : late && online ? telemetry::Word("no_change")
                                                   : telemetry::Word("unknown"), !h->local);
        }
        std::erase_if(h->endings, [&](const Host::Ending& e) {
            const bool listed = std::any_of(h->procs.begin(), h->procs.end(), [&](const auto& p) { return p.pid == e.pid; });
            const bool fresh = h->procSeq > e.seq + 1;   // a list made since, not one that was already on its way
            const bool ended = fresh && !listed, waited = now - e.at > 30;
            if (!ended && !waited && !closing) return false;
            usage::processEnded(ended                      ? telemetry::Word("ended")
                                : waited && fresh && online ? telemetry::Word("still_running")
                                                            : telemetry::Word("unknown"), e.from, e.sortedBy, !h->local);
            return true;
        });
    }
}

// From the render thread, so it sees the UI's own state: the start-up event once
// the display has been looked at, then what is on show a few times a second and
// the daily ping every minute. Also runs while the window is minimised.
static void usageTick(double now, double start) {
    static bool launched = false;
    static double nextLook = 0, nextFollow = 0, nextCount = 0, nextPing = 0;
    if (!telemetry::available()) return;
    if (!launched) {
        if (now - start < 2.0) return;
        launched = true;
        nextPing = now + 60;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            telemetry::launched(g_demo ? telemetry::Word("demo") : telemetry::Word("normal"), usageExtras(), !g_updatedFrom.empty());
        }
        usage::start(g_demo, isElevated());
    }
    if (now >= nextLook) {
        nextLook = now + 0.25;
        DWORD pid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        g_look.front = g_background || pid == GetCurrentProcessId();   // its menus and message boxes included
        g_look.visible = inView();
        usage::look(g_look, now);
    }
    if (now >= nextFollow) {
        nextFollow = now + 1;
        followUp(now, false);
    }
    if (now >= nextCount) {
        nextCount = now + 5;
        int remote = 0, online = 0, ssh = 0, winrm = 0;
        if (!g_demo) {   // the invented machines connect over nothing
            std::lock_guard<std::mutex> lk(g_mu);
            for (auto& h : g_hosts) {
                if (h->local) continue;
                remote++;
                if (h->state != HostState::Online) continue;
                online++;
                const Transport via = h->active.load();
                ssh += via == Transport::Ssh;
                winrm += via == Transport::WinRm;
            }
        }
        usage::tick(remote, online, ssh, winrm);
    }
    if (now >= nextPing) {
        nextPing = now + 60;
        telemetry::tick();
    }
}

static void copyViewSettings(double now);   // with the settings, below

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
        usageTick(nowSec(), start);
        copyViewSettings(nowSec());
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
            resetTiles();
            g_heat.bmp.Reset();
            G.target.Reset(); G.scene.Reset(); G.layer.Reset(); G.toDisplay.Reset(); G.brush.Reset(); G.dc.Reset(); G.dev.Reset(); G.sc.Reset(); G.d3dCtx.Reset(); G.d3d.Reset();
            Sleep(200);
            if (!createDevice()) { Sleep(1000); }
            G.theme++;
        }
    }
    g_graphs.clear();
    g_text.clear();
    resetTiles();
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
    g_sortCol = std::clamp(get(L"sortColumn", g_sortCol), 0, 7);
    g_connMode = std::clamp(get(L"connectionsView", g_connMode), 0, 1);
    g_connSort[0] = std::clamp(get(L"connectionsSortColumn", g_connSort[0]), -1, 3);
    g_connDesc[0] = get(L"connectionsSortDescending", g_connDesc[0] ? 1 : 0) != 0;
    g_connSort[1] = std::clamp(get(L"listeningSortColumn", g_connSort[1]), -1, 3);
    g_connDesc[1] = get(L"listeningSortDescending", g_connDesc[1] ? 1 : 0) != 0;
    g_sortDesc = get(L"sortDescending", g_sortDesc ? 1 : 0) != 0;
    g_fileSort = std::clamp(get(L"filesSortColumn", g_fileSort), -1, kByController);
    g_fileDesc = get(L"filesSortDescending", g_fileDesc ? 1 : 0) != 0;
    g_coresView = std::clamp(get(L"coresView", g_coresView), 0, 1);
    g_chipLevel = std::clamp(get(L"healthChips", g_chipLevel), 0, 2);
    g_showStats = get(L"frameTime", g_showStats ? 1 : 0) != 0;
    g_machinesW = static_cast<float>(std::clamp(get(L"machinesWidth", static_cast<int>(g_machinesW)), 200, 900));
    // The arrangement of the panes. Anything that does not read back cleanly gives the default.
    wchar_t layout[2048] = L"";
    GetPrivateProfileStringW(L"view", L"layout", L"", layout, 2048, f.c_str());
    g_root = parseLayout(narrow(layout));
    if (!g_root) {
        g_root = defaultLayout();
    } else if (get(L"layoutVersion", 1) < kLayoutVersion && !leafOf(P_CONNS)) {
        // An arrangement saved before there was a Connections view: it joins the other lists, behind the tab on show.
        Node* lists = nullptr;
        for (int p : {P_PROCS, P_FILES, P_HEALTH})
            if (!lists) lists = leafOf(p);
        if (lists) {
            const int shown = lists->panes[lists->active];
            lists->panes.push_back(P_CONNS);
            std::sort(lists->panes.begin(), lists->panes.end());
            lists->active = static_cast<int>(std::find(lists->panes.begin(), lists->panes.end(), shown) - lists->panes.begin());
        }
    }
    g_intervalMs = kRates[g_rateIdx];
    RECT r{get(L"left", 0), get(L"top", 0), get(L"right", 0), get(L"bottom", 0)};
    havePlacement = r.right - r.left >= 400 && r.bottom - r.top >= 300;
    if (havePlacement) {
        wp.length = sizeof(wp);
        wp.rcNormalPosition = r;
        wp.showCmd = get(L"maximized", 0) ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
    }
}

// The view settings as settings.ini holds them. They are the render thread's:
// only that may ask for them, or wWinMain once it has stopped.
using ViewSettings = std::vector<std::pair<const wchar_t*, std::wstring>>;
static ViewSettings viewSettings() {
    ViewSettings all;
    auto put = [&](const wchar_t* key, int v) { all.emplace_back(key, std::to_wstring(v)); };
    put(L"window", g_windowIdx);
    put(L"rate", g_rateIdx);
    put(L"hdr", g_hdrLevel);
    put(L"sortColumn", g_sortCol);
    put(L"sortDescending", g_sortDesc ? 1 : 0);
    put(L"filesSortColumn", g_fileSort);
    put(L"filesSortDescending", g_fileDesc ? 1 : 0);
    put(L"coresView", g_coresView);
    put(L"healthChips", g_chipLevel);
    put(L"frameTime", g_showStats ? 1 : 0);
    put(L"machinesWidth", static_cast<int>(g_machinesW));
    put(L"connectionsView", g_connMode);
    put(L"connectionsSortColumn", g_connSort[0]);
    put(L"connectionsSortDescending", g_connDesc[0] ? 1 : 0);
    put(L"listeningSortColumn", g_connSort[1]);
    put(L"listeningSortDescending", g_connDesc[1] ? 1 : 0);
    put(L"layoutVersion", kLayoutVersion);
    if (g_root) all.emplace_back(L"layout", widen(layoutText(*g_root)));
    return all;
}

// A copy of them, at most a second old, for the window thread. That is the one
// to hear that Windows is shutting down, and has to save them there and then.
static std::mutex g_viewMu;
static ViewSettings g_viewCopy;
static void copyViewSettings(double now) {
    static double next = 0;
    if (now < next) return;
    next = now + 1;
    ViewSettings all = viewSettings();
    std::lock_guard<std::mutex> lk(g_viewMu);
    g_viewCopy.swap(all);
}
static ViewSettings viewCopy() {
    std::lock_guard<std::mutex> lk(g_viewMu);
    return g_viewCopy;
}

static WINDOWPLACEMENT placementOf(HWND hwnd) {
    WINDOWPLACEMENT wp{sizeof(wp)};
    if (!GetWindowPlacement(hwnd, &wp)) wp.length = 0;
    return wp;
}

static void saveSettings(const ViewSettings& view, const WINDOWPLACEMENT& wp) {
    const std::wstring f = settingsFile();
    for (auto& [key, v] : view) WritePrivateProfileStringW(L"view", key, v.c_str(), f.c_str());
    auto put = [&](const wchar_t* key, int v) { WritePrivateProfileStringW(L"view", key, std::to_wstring(v).c_str(), f.c_str()); };
    if (wp.length) {
        put(L"left", wp.rcNormalPosition.left);
        put(L"top", wp.rcNormalPosition.top);
        put(L"right", wp.rcNormalPosition.right);
        put(L"bottom", wp.rcNormalPosition.bottom);
        const bool minimized = wp.showCmd == SW_SHOWMINIMIZED;   // it comes back as it was before that
        put(L"maximized", wp.showCmd == SW_SHOWMAXIMIZED || (minimized && (wp.flags & WPF_RESTORETOMAXIMIZED)) ? 1 : 0);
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
    else
        usage::did(usage::Did::CreateSshKey);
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
        Host* h = addHost(req->name, false, true);
        g_selReq = h->id;
        saveHosts();
    } else if (req->kind == REQ_REMOVE) {
        removeHost(req->hostId);
        if (!req->computer.empty()) DeleteFileW(credFile(req->computer).c_str());
        saveHosts();
        usage::did(usage::Did::RemoveMachine);
    } else if (req->kind == REQ_COPY_SSH) {
        std::wstring key = publicKey(hwnd);
        g_copied = (!key.empty() && setClipboard(hwnd, setupCommand(key))) ? 1 : -1;
        usage::did(usage::Did::CopySshSetup);
    } else if (req->kind == REQ_COPY_WINRM) {
        g_copied = setClipboard(hwnd, winrmSetupCommand()) ? 2 : -1;
        usage::did(usage::Did::CopyWinRmSetup);
    } else if (req->kind == REQ_ELEVATE) {
        // Start a second copy as administrator (Windows asks first); this one
        // closes only once that has been agreed to.
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        SHELLEXECUTEINFOW sei{sizeof(sei)};
        sei.hwnd = hwnd;
        sei.lpVerb = L"runas";
        sei.lpFile = exe;
        sei.lpParameters = g_demo ? L"--demo" : nullptr;
        sei.nShow = SW_SHOWNORMAL;
        const bool agreed = ShellExecuteExW(&sei);
        usage::restartAsAdmin(agreed ? telemetry::Word("agreed") : telemetry::Word("declined"), req->asked);
        if (agreed) PostMessageW(hwnd, WM_CLOSE, 0, 0);
    } else if (req->kind == REQ_PURGE) {
        std::lock_guard<std::mutex> lk(g_mu);
        if (Host* h = hostById(req->hostId)) h->purgeStandby();
    } else if (req->kind == REQ_OPEN_FOLDER) {
        const std::wstring f = settingsFile();
        ShellExecuteW(hwnd, L"open", f.substr(0, f.find_last_of(L"\\/")).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else if (req->kind == REQ_OPEN_USAGE_LOG) {
        // Everything sent so far, in Notepad. An empty file says nothing has been.
        if (g_background) return;   // an automated run never opens a window on the desktop
        const std::wstring f = telemetry::logFile();
        if (GetFileAttributesW(f.c_str()) == INVALID_FILE_ATTRIBUTES) {
            HANDLE made = CreateFileW(f.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
            if (made != INVALID_HANDLE_VALUE) CloseHandle(made);
        }
        ShellExecuteW(hwnd, L"open", L"notepad.exe", (L"\"" + f + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
    } else if (req->kind == REQ_OPEN_PRIVACY) {
        if (g_background) return;
        const std::wstring url = telemetry::privacyUrl();
        if (!url.empty()) ShellExecuteW(hwnd, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else if (req->kind == REQ_OPEN_URL) {
        // Web pages only: a link that came in GitHub's answer must not be able to start anything else.
        if (g_background) return;   // an automated run never opens a browser on the desktop
        const wchar_t* url = req->name.c_str();
        if (!_wcsnicmp(url, L"https://", 8) || !_wcsnicmp(url, L"http://", 7))
            ShellExecuteW(hwnd, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
    } else if (req->kind == REQ_RESTART) {
        // A new version is in place. This run closes, and once its settings are saved
        // wWinMain starts the new one, which may come to the front as this one was.
        g_restart = true;
        AllowSetForegroundWindow(ASFW_ANY);
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    } else if (req->kind == REQ_PANE_MENU) {
        if (g_background) return;   // an automated run never puts a menu on the desktop
        enum { CMD_GRAPHS = 1, CMD_HEAT, CMD_HIDE, CMD_RESET, CMD_SETTINGS, CMD_SHOW = 100 };
        HMENU m = CreatePopupMenu();
        if (req->pane == P_CORES) {
            AppendMenuW(m, MF_STRING, CMD_GRAPHS, L"A graph for each processor");
            AppendMenuW(m, MF_STRING, CMD_HEAT, L"Heat map");
            CheckMenuRadioItem(m, CMD_GRAPHS, CMD_HEAT, req->coresView ? CMD_HEAT : CMD_GRAPHS, MF_BYCOMMAND);
            AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        }
        if (req->pane > P_MACHINES && req->pane < P_COUNT) {
            AppendMenuW(m, MF_STRING, CMD_HIDE, fmt(L"Hide %s", kPaneName[req->pane]).c_str());
            AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        }
        HMENU panes = CreatePopupMenu();
        for (int p = P_MACHINES + 1; p < P_COUNT; p++)
            AppendMenuW(panes, MF_STRING | (((req->shown >> p) & 1) ? MF_CHECKED : 0), CMD_SHOW + p, kPaneName[p]);
        AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(panes), L"Panes");
        AppendMenuW(m, MF_STRING, CMD_RESET, L"Reset layout");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, CMD_SETTINGS, L"Settings\x2026");
        SetForegroundWindow(hwnd);
        int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
        DestroyMenu(m);
        if (cmd == CMD_GRAPHS || cmd == CMD_HEAT) pushCmd(C_CORES_VIEW, cmd == CMD_HEAT);
        else if (cmd == CMD_HIDE) pushCmd(C_TOGGLE_PANE, req->pane);
        else if (cmd == CMD_RESET) pushCmd(C_RESET_LAYOUT);
        else if (cmd == CMD_SETTINGS) pushCmd(C_SETTINGS);
        else if (cmd > CMD_SHOW && cmd < CMD_SHOW + P_COUNT) pushCmd(C_TOGGLE_PANE, cmd - CMD_SHOW);
    } else if (req->kind == REQ_HOST_MENU) {
        if (g_background) return;
        usage::did(usage::Did::MachineMenu);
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
            usage::did(usage::Did::Reconnect);
        } else if (cmd == CMD_REMOVE) {
            g_askRemove = req->hostId;   // the app asks first, in its own dialog
        } else if (cmd == CMD_AUTO || cmd == CMD_SSH || cmd == CMD_WINRM) {
            Transport t = cmd == CMD_SSH ? Transport::Ssh : cmd == CMD_WINRM ? Transport::WinRm : Transport::Auto;
            withHost([t](Host& h) { h.pref = t; h.reconnect(); });
            saveHosts();
            if (t != req->pref) usage::changed(usage::Setting::ConnectUsing, static_cast<int>(t), "machine_menu");
        } else if (cmd == CMD_SIGNIN) {
            if (signInForWinRm(hwnd, req->computer)) {
                withHost([](Host& h) { h.reconnect(); });
                usage::did(usage::Did::SignInWinRm);
            }
        } else if (cmd == CMD_FORGET) {
            DeleteFileW(credFile(req->computer).c_str());
            withHost([](Host& h) { h.reconnect(); });
            usage::did(usage::Did::ForgetSignIn);
        } else if (cmd == CMD_SETUP) {
            copySetupCommand(hwnd);
            usage::did(usage::Did::CopySshSetup);
        } else if (cmd == CMD_SETUP_WINRM) {
            copyWinRmSetupCommand(hwnd);
            usage::did(usage::Did::CopyWinRmSetup);
        } else if (cmd == CMD_TRUST) {
            if (trustForWinRm(hwnd, req->computer)) {
                withHost([](Host& h) { h.reconnect(); });
                usage::did(usage::Did::TrustWinRm);
            }
        }
    } else if (req->kind == REQ_PROC_MENU) {
        if (g_background) return;
        usage::did(usage::Did::ProcessMenu);
        HMENU m = CreatePopupMenu();
        AppendMenuW(m, MF_STRING, 1, fmt(L"End process  %s  (PID %u)", req->name.c_str(), req->pid).c_str());
        SetForegroundWindow(hwnd);
        int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
        DestroyMenu(m);
        if (cmd != 1) return;
        std::wstring q = fmt(L"End %s (PID %u) on %s?\n\nUnsaved data in that process will be lost.", req->name.c_str(),
                             req->pid, req->hostName.c_str());
        if (MessageBoxW(hwnd, q.c_str(), L"Farsight", MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK)
            return usage::processEnded("cancelled", req->from, req->sortedBy, !req->local);
        std::lock_guard<std::mutex> lk(g_mu);
        if (Host* h = hostById(req->hostId)) {
            h->kill(req->pid);
            h->endings.push_back({req->pid, nowSec(), h->procSeq, req->from, req->sortedBy});
        }
    }
}

static WINDOWPLACEMENT g_placement{};
// GUID_SESSION_DISPLAY_STATUS: whether the screen this session is on is lit.
static constexpr GUID kSessionDisplay{0x2b84c20e, 0xad23, 0x4ddf, {0x93, 0xdb, 0x05, 0xff, 0xbd, 0x7e, 0xfc, 0xa5}};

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
        case WM_APP_HOVER: {
            std::lock_guard<std::mutex> lk(g_inMu);
            g_in.mx = static_cast<float>(GET_X_LPARAM(lp));
            g_in.my = static_cast<float>(GET_Y_LPARAM(lp));
            return 0;
        }
        case WM_MOUSELEAVE: {
            std::lock_guard<std::mutex> lk(g_inMu);
            if (!g_in.down) g_in.mx = g_in.my = -1e5f;   // a drag carries on outside the window
            return 0;
        }
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN: {
            // Hold on to the mouse while the button is down, so a pane or a gap can be dragged past the window's edge.
            if (msg == WM_LBUTTONDOWN && !g_background) SetCapture(hwnd);
            std::lock_guard<std::mutex> lk(g_inMu);
            g_in.mx = static_cast<float>(GET_X_LPARAM(lp));
            g_in.my = static_cast<float>(GET_Y_LPARAM(lp));
            g_in.clicks.push_back({g_in.mx, g_in.my, msg == WM_LBUTTONDOWN ? 0 : 1});
            if (msg == WM_LBUTTONDOWN) g_in.down = true;
            return 0;
        }
        case WM_LBUTTONUP: {
            {
                std::lock_guard<std::mutex> lk(g_inMu);
                g_in.mx = static_cast<float>(GET_X_LPARAM(lp));
                g_in.my = static_cast<float>(GET_Y_LPARAM(lp));
                g_in.down = false;
                g_in.ups++;
            }
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        case WM_CAPTURECHANGED: {
            if (reinterpret_cast<HWND>(lp) != hwnd) {
                std::lock_guard<std::mutex> lk(g_inMu);
                if (g_in.down) { g_in.down = false; g_in.ups++; g_in.lost = true; }
            }
            return 0;
        }
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                static const wchar_t* const shapes[4] = {IDC_ARROW, IDC_SIZEWE, IDC_SIZENS, IDC_SIZEALL};
                SetCursor(LoadCursorW(nullptr, shapes[std::clamp(g_cursor.load(), 0, 3)]));
                return TRUE;
            }
            break;
        case WM_APP_CURSOR: {
            // Only when the pointer really is ours: over the window, or held by a drag.
            POINT p;
            if (GetCapture() == hwnd || (GetCursorPos(&p) && WindowFromPoint(p) == hwnd && !g_background)) {
                static const wchar_t* const shapes[4] = {IDC_ARROW, IDC_SIZEWE, IDC_SIZENS, IDC_SIZEALL};
                SetCursor(LoadCursorW(nullptr, shapes[std::clamp(g_cursor.load(), 0, 3)]));
            }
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
            } else if (ch == 1 || ch == 3 || ch == 6 || ch >= 32) {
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
        case WM_WTSSESSION_CHANGE:
            if (wp == WTS_SESSION_LOCK) g_locked = true;
            else if (wp == WTS_SESSION_UNLOCK) g_locked = false;
            return 0;
        case WM_POWERBROADCAST:
            if (wp == PBT_POWERSETTINGCHANGE) {
                const auto* s = reinterpret_cast<const POWERBROADCAST_SETTING*>(lp);
                if (s && s->PowerSetting == kSessionDisplay && s->DataLength >= sizeof(DWORD))
                    g_screenOff = *reinterpret_cast<const DWORD*>(s->Data) == 0;   // 1: on, 2: dimmed
            }
            return TRUE;
        case WM_ENDSESSION:
            if (wp) {   // Windows is shutting down, and ends the process without waiting for wWinMain to save anything
                if (!g_demo) saveSettings(viewCopy(), placementOf(hwnd));
                usage::save();
            }
            return 0;
        case WM_DESTROY:
            g_placement = placementOf(hwnd);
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
    // farsight.exe --selftest-update <file>: ask for the latest release once, as the
    // daily check does, and write down what came back. No window; nothing is installed.
    if (PWSTR arg = wcsstr(GetCommandLineW(), L"--selftest-update ")) {
        std::wstring out = arg + 18;
        while (!out.empty() && (out.back() == L' ' || out.back() == L'"')) out.pop_back();
        if (!out.empty() && out.front() == L'"') out.erase(0, 1);
        return writeUtf16(out, update::selftest()) ? 0 : 1;
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    initJob();
    prepareAgent();
    WINDOWPLACEMENT saved{};
    bool havePlacement = false;
    loadSettings(saved, havePlacement);
    bool background = GetEnvironmentVariableW(L"FARSIGHT_BACKGROUND", nullptr, 0) != 0;
    g_background = background;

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
    const bool automated = background || GetEnvironmentVariableW(L"FARSIGHT_PROBE", nullptr, 0) != 0;
    telemetry::init(appDir(), narrow(kVersion).c_str(), automated);
    // Once a new version is in place, the window thread is asked to close (and the new one is started below).
    update::init(settingsFile(), automated, g_demo, [] { post(new UiReq{REQ_RESTART}); });
    g_updatedFrom = update::updatedFrom();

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
    if (telemetry::available()) {   // time with nobody able to see the window is not time in use
        WTSRegisterSessionNotification(g_hwnd, NOTIFY_FOR_THIS_SESSION);
        RegisterPowerSettingNotification(g_hwnd, &kSessionDisplay, DEVICE_NOTIFY_WINDOW_HANDLE);
    }
    std::thread render(renderThread);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    g_quit = true;
    render.join();
    followUp(nowSec(), true);
    usage::finish();   // before a new version is started, which would take this run for one that was cut short
    if (!g_demo) saveSettings(viewSettings(), g_placement);
    // A new version was put in place: start it, now that it will find this run's settings.
    if (g_restart && !update::restart() && !g_background)
        MessageBoxW(nullptr, L"The new version of Farsight is installed, but it did not start. Please start Farsight again.",
                    L"Farsight", MB_ICONWARNING);
    update::shutdown();

    std::vector<std::unique_ptr<Host>> hosts;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        hosts = std::move(g_hosts);
        g_hosts.clear();
    }
    telemetry::shutdown();
    for (auto& h : hosts) h->stop();
    return 0;
}
