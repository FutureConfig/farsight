// Anonymous usage statistics: see telemetry.h for what is sent and why.
//
// Events wait in memory and go to Aptabase in batches from a worker thread
// (25 per request, Aptabase's limit), so nothing here ever blocks the UI. A
// daily cap keeps one install from flooding the service, and every event that
// is sent is also appended to telemetry-log.jsonl for the user to read.
#include "telemetry.h"

#include <windows.h>
#include <winhttp.h>
#include <objbase.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

extern "C" __declspec(dllimport) LONG __stdcall RtlGetVersion(OSVERSIONINFOEXW*);

namespace telemetry {
namespace {

constexpr char kSdk[] = "farsight-telemetry@1.0";
constexpr int kDailyCap = 150;       // events per install per day
constexpr size_t kMaxBatch = 25;     // Aptabase accepts at most 25 events a request
constexpr size_t kMaxLogLines = 400;
constexpr uint64_t kMinute = 60'000, kHour = 60 * kMinute, kDay = 24 * kHour;

const char* const kUseName[] = {"files_view", "health_view", "connections_view", "heat_map", "pane_moved", "pane_resized", "pane_hidden",
                                "layout_reset", "settings", "end_process", "clear_standby", "machine_added",
                                "machine_removed", "setup_ssh", "setup_winrm", "elevate", "ssh_session", "winrm_session"};
static_assert(sizeof(kUseName) / sizeof(kUseName[0]) == static_cast<size_t>(Use::Count));

struct Event {
    uint64_t id, at;   // at: milliseconds since 1970, UTC
    std::string name, session, props;
    bool basicTier;
};

struct State {
    std::wstring ini, log, host;
    INTERNET_PORT port = 0;
    bool https = true, debug = false, started = false;
    std::string version, key, osVersion, locale, arch, windows;
    int build = 0;
    uint64_t startedAt = 0;

    // Kept in telemetry.ini.
    std::string installId, lastVersion, lastActiveDay, lastSummaryDay, capDay;
    uint64_t installDate = 0;   // seconds since 1970
    int launches = 0, sentToday = 0;

    std::mutex mu;
    std::condition_variable wake;
    std::vector<Event> queue;
    uint64_t nextId = 1, sessionStart = 0, lastTouch = 0;
    std::string session;
    bool quit = false, soon = false, capDirty = false;
    std::thread worker;
};
// Never freed: the worker may still be sending when the process leaves.
State& S = *new State;

std::atomic<bool> g_available{false}, g_basic{false};
std::atomic<int> g_detailed{-1};   // -1 not answered yet, 0 no, 1 yes
std::atomic<uint32_t> g_used{0};

// ------------------------------------------------------------ helpers ----
std::wstring widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }   // ASCII only
std::string narrow(const std::wstring& w) {
    std::string s;
    for (wchar_t c : w) s += c < 128 ? static_cast<char>(c) : '?';
    return s;
}

// A value from farsight.params, which the build packs into the exe as resource
// 102. Configuration lives there, not here: the Aptabase key above all. A name
// that is missing, or has nothing after the "=", gives an empty string.
std::string param(const char* name) {
    static const std::string file = [] {
        HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(102), RT_RCDATA);
        HGLOBAL mem = res ? LoadResource(nullptr, res) : nullptr;
        const char* p = mem ? static_cast<const char*>(LockResource(mem)) : nullptr;
        return p ? std::string(p, SizeofResource(nullptr, res)) : std::string();
    }();
    auto trim = [](std::string s) {
        const char* blank = " \t\r";
        const size_t a = s.find_first_not_of(blank);
        if (a == std::string::npos) return std::string();
        return s.substr(a, s.find_last_not_of(blank) - a + 1);
    };
    for (size_t at = 0; at < file.size();) {
        size_t nl = file.find('\n', at);
        if (nl == std::string::npos) nl = file.size();
        const std::string line = trim(file.substr(at, nl - at));
        at = nl + 1;
        const size_t eq = line.find('=');
        if (line.empty() || line[0] == '#' || eq == std::string::npos) continue;
        if (trim(line.substr(0, eq)) == name) return trim(line.substr(eq + 1));
    }
    return {};
}

std::string esc(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += static_cast<char>(c); }
        else if (c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); o += b; }
        else o += static_cast<char>(c);
    }
    return o;
}

uint64_t unixMs() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return ((static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) / 10000 - 11644473600000ull;
}
SYSTEMTIME utcOf(uint64_t ms) {
    const uint64_t t = (ms + 11644473600000ull) * 10000;
    FILETIME ft{static_cast<DWORD>(t), static_cast<DWORD>(t >> 32)};
    SYSTEMTIME st{};
    FileTimeToSystemTime(&ft, &st);
    return st;
}
std::string iso(uint64_t ms) {
    const SYSTEMTIME st = utcOf(ms);
    char b[40];
    snprintf(b, sizeof(b), "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
             st.wSecond, st.wMilliseconds);
    return b;
}
std::string today() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char b[16];
    snprintf(b, sizeof(b), "%04u-%02u-%02u", st.wYear, st.wMonth, st.wDay);
    return b;
}
// The ISO week a moment falls in, local time: "2026-W50".
std::string isoWeek(uint64_t ms) {
    SYSTEMTIME utc = utcOf(ms), st{};
    if (!SystemTimeToTzSpecificLocalTime(nullptr, &utc, &st)) st = utc;
    static const int before[] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    auto leap = [](int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; };
    auto weeksIn = [](int y) {
        auto p = [](int v) { return (v + v / 4 - v / 100 + v / 400) % 7; };
        return (p(y) == 4 || p(y - 1) == 3) ? 53 : 52;
    };
    int y = st.wYear;
    const int doy = before[st.wMonth - 1] + st.wDay + (st.wMonth > 2 && leap(y) ? 1 : 0);
    const int wd = st.wDayOfWeek == 0 ? 7 : st.wDayOfWeek;
    int w = (doy - wd + 10) / 7;
    if (w < 1) { y--; w = weeksIn(y); }
    else if (w > weeksIn(y)) { y++; w = 1; }
    char b[16];
    snprintf(b, sizeof(b), "%04d-W%02d", y, w);
    return b;
}

std::string randomHex() {   // 32 hex digits
    GUID g{};
    CoCreateGuid(&g);
    const auto* p = reinterpret_cast<const unsigned char*>(&g);
    char b[33];
    for (int i = 0; i < 16; i++) snprintf(b + i * 2, 3, "%02x", p[i]);
    return b;
}

std::string iniGet(const wchar_t* key, const char* def = "") {
    wchar_t buf[128];
    GetPrivateProfileStringW(L"telemetry", key, widen(def).c_str(), buf, 128, S.ini.c_str());
    return narrow(buf);
}
void iniPut(const wchar_t* key, const std::string& v) {
    WritePrivateProfileStringW(L"telemetry", key, widen(v).c_str(), S.ini.c_str());
}
void saveState() {   // S.mu held
    iniPut(L"installId", S.installId);
    iniPut(L"installDate", std::to_string(S.installDate));
    iniPut(L"launches", std::to_string(S.launches));
    iniPut(L"lastVersion", S.lastVersion);
    iniPut(L"lastActiveDay", S.lastActiveDay);
    iniPut(L"lastSummaryDay", S.lastSummaryDay);
}

int daysSinceInstall() {   // S.mu held
    const uint64_t now = unixMs() / 1000;
    return S.installDate && now > S.installDate ? static_cast<int>((now - S.installDate) / 86400) : 0;
}

// Aptabase's numeric session id: start time in seconds times 10^8, plus a random suffix.
const std::string& sessionFor(uint64_t now) {   // S.mu held
    if (S.session.empty() || now - S.lastTouch >= kHour || now - S.sessionStart >= 6 * kDay) {
        GUID g{};
        CoCreateGuid(&g);
        S.sessionStart = now;
        S.session = std::to_string(now / 1000 * 100'000'000ull + g.Data1 % 100'000'000u);
    }
    S.lastTouch = now;
    return S.session;
}

void enqueue(const char* name, const std::string& props, bool basicTier) {
    const uint64_t now = unixMs();
    std::lock_guard<std::mutex> lk(S.mu);
    const std::string day = today();
    if (S.capDay != day) { S.capDay = day; S.sentToday = 0; }
    if (S.sentToday >= kDailyCap) return;
    S.sentToday++;
    S.capDirty = true;   // written by the worker: this may be the render thread
    S.queue.push_back({S.nextId++, now, name, sessionFor(now), props, basicTier});
}

// ------------------------------------------------------------- sending ----
std::string bodyOf(const std::vector<Event>& batch) {
    std::string sys = "{\"isDebug\":" + std::string(S.debug ? "true" : "false") + ",\"osName\":\"Windows\",\"osVersion\":\"" +
                      esc(S.osVersion) + "\",\"locale\":\"" + esc(S.locale) + "\",\"appVersion\":\"" + esc(S.version) +
                      "\",\"appBuildNumber\":null,\"deviceModel\":\"" + esc(S.arch) + "\",\"sdkVersion\":\"" + kSdk + "\"}";
    std::string out = "[";
    for (const Event& e : batch) {
        if (out.size() > 1) out += ',';
        out += "{\"timestamp\":\"" + iso(e.at) + "\",\"sessionId\":\"" + e.session + "\",\"eventName\":\"" + esc(e.name) +
               "\",\"systemProps\":" + sys + ",\"props\":" + (e.props.empty() ? "null" : "{" + e.props + "}") + "}";
    }
    return out + "]";
}

// The HTTP status, or 0 when the request never got an answer.
int post(const std::string& body) {
    int status = 0;
    const std::wstring agent = L"Farsight/" + widen(S.version);
    HINTERNET ses = WinHttpOpen(agent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return 0;
    WinHttpSetTimeouts(ses, 5000, 5000, 10000, 10000);
    if (HINTERNET con = WinHttpConnect(ses, S.host.c_str(), S.port, 0)) {
        if (HINTERNET req = WinHttpOpenRequest(con, L"POST", L"/api/v0/events", nullptr, WINHTTP_NO_REFERER,
                                               WINHTTP_DEFAULT_ACCEPT_TYPES, S.https ? WINHTTP_FLAG_SECURE : 0)) {
            const std::wstring headers = L"Content-Type: application/json\r\nApp-Key: " + widen(S.key) + L"\r\n";
            const DWORD len = static_cast<DWORD>(body.size());
            if (WinHttpSendRequest(req, headers.c_str(), static_cast<DWORD>(-1), const_cast<char*>(body.data()), len, len, 0) &&
                WinHttpReceiveResponse(req, nullptr)) {
                DWORD code = 0, size = sizeof(code);
                if (WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                        WINHTTP_HEADER_NAME_BY_INDEX, &code, &size, WINHTTP_NO_HEADER_INDEX))
                    status = static_cast<int>(code);
            }
            WinHttpCloseHandle(req);
        }
        WinHttpCloseHandle(con);
    }
    WinHttpCloseHandle(ses);
    return status;
}

// What was sent, for the user to read: one JSON line per event, the last few hundred.
void appendLog(const std::vector<Event>& sent, int status) {
    std::vector<std::string> lines;
    if (FILE* f = _wfopen(S.log.c_str(), L"rb")) {
        std::string all;
        char buf[4096];
        for (size_t n; (n = fread(buf, 1, sizeof(buf), f)) > 0;) all.append(buf, n);
        fclose(f);
        for (size_t at = 0; at < all.size();) {
            size_t nl = all.find('\n', at);
            if (nl == std::string::npos) nl = all.size();
            std::string line = all.substr(at, nl - at);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty()) lines.push_back(std::move(line));
            at = nl + 1;
        }
    }
    const std::string now = iso(unixMs());
    for (const Event& e : sent)
        lines.push_back("{\"sent\":\"" + now + "\",\"status\":" + std::to_string(status) + ",\"tier\":\"" +
                        (e.basicTier ? "basic" : "detailed") + "\",\"event\":\"" + esc(e.name) + "\",\"at\":\"" + iso(e.at) +
                        "\",\"props\":" + (e.props.empty() ? "null" : "{" + e.props + "}") + "}");
    if (lines.size() > kMaxLogLines) lines.erase(lines.begin(), lines.end() - kMaxLogLines);
    if (FILE* f = _wfopen(S.log.c_str(), L"wb")) {
        for (const std::string& l : lines) { fwrite(l.data(), 1, l.size(), f); fwrite("\r\n", 1, 2, f); }
        fclose(f);
    }
}

// Sends what is queued. An outage or a server error keeps the events for the
// next attempt; a batch the server refuses is dropped rather than retried forever.
void flush() {
    for (;;) {
        std::vector<Event> batch;
        {
            std::lock_guard<std::mutex> lk(S.mu);
            const uint64_t now = unixMs();   // Aptabase turns away events more than a day old
            std::erase_if(S.queue, [&](const Event& e) { return now - e.at > 23 * kHour; });
            for (size_t i = 0; i < S.queue.size() && i < kMaxBatch; i++) batch.push_back(S.queue[i]);
        }
        if (batch.empty()) return;
        const int status = post(bodyOf(batch));
        if (status == 0 || status >= 500 || status == 408 || status == 429) return;
        {
            std::lock_guard<std::mutex> lk(S.mu);
            std::erase_if(S.queue, [&](const Event& e) {
                return std::any_of(batch.begin(), batch.end(), [&](const Event& b) { return b.id == e.id; });
            });
        }
        appendLog(batch, status);
    }
}

void worker() {
    SetThreadDescription(GetCurrentThread(), L"telemetry");
    std::unique_lock<std::mutex> lk(S.mu);
    auto delay = std::chrono::seconds(15);
    for (;;) {
        S.wake.wait_for(lk, delay, [] { return S.quit || S.soon; });
        const bool quit = S.quit;
        S.soon = false;
        if (S.capDirty) {
            S.capDirty = false;
            iniPut(L"capDay", S.capDay);
            iniPut(L"sentToday", std::to_string(S.sentToday));
        }
        lk.unlock();
        if (g_basic || g_detailed == 1) flush();
        if (quit) return;
        lk.lock();
        delay = std::chrono::seconds(120);
    }
}

// Facts about this PC that say what kind of machine runs Farsight, not which one.
void environment(Props& p) {
    // Installed memory, as the PC's maker would state it; failing that, what Windows can use.
    ULONGLONG kb = 0;
    MEMORYSTATUSEX ms{sizeof(ms)};
    if (GetPhysicallyInstalledSystemMemory(&kb)) ms.ullTotalPhys = kb * 1024;
    else GlobalMemoryStatusEx(&ms);
    char screen[32];
    snprintf(screen, sizeof(screen), "%dx%d", GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
    p.n("cpu_threads", GetActiveProcessorCount(ALL_PROCESSOR_GROUPS))
        .n("ram_gb", static_cast<double>((ms.ullTotalPhys + (1ull << 29)) >> 30))
        .s("screen", screen)
        .n("monitors", GetSystemMetrics(SM_CMONITORS))
        .n("dpi_scale", GetDpiForSystem() * 100 / 96);

    // Where the exe lives, as a category rather than a path.
    wchar_t exe[MAX_PATH] = L"", buf[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    CharLowerW(exe);
    const std::wstring path = exe;
    auto under = [&](const wchar_t* var, const wchar_t* sub) {
        const DWORD n = GetEnvironmentVariableW(var, buf, MAX_PATH);
        if (!n || n >= MAX_PATH) return false;
        CharLowerW(buf);
        const std::wstring root = std::wstring(buf) + sub;
        return path.compare(0, root.size(), root) == 0;
    };
    const char* where = "other";
    if (path.find(L"\\build\\") != std::wstring::npos) where = "dev_build";
    else if (path.find(L"\\downloads\\") != std::wstring::npos) where = "downloads";
    else if (under(L"USERPROFILE", L"\\desktop\\")) where = "desktop";
    else if (under(L"USERPROFILE", L"\\documents\\")) where = "documents";
    else if (under(L"ProgramFiles", L"\\") || under(L"ProgramFiles(x86)", L"\\")) where = "program_files";
    else if (under(L"LOCALAPPDATA", L"\\") || under(L"APPDATA", L"\\")) where = "appdata";
    else if (under(L"USERPROFILE", L"\\")) where = "user_folder";
    p.s("install_location", where);
}

// The start-up event. The install count carries only the first group; with
// detailed usage on, the same event also describes the PC and the settings.
void sendStarted(const char* kind, bool firstRun, const Props& extras) {
    if (!basic() && !detailed()) return;
    Props p;
    {
        std::lock_guard<std::mutex> lk(S.mu);
        p.s("install_id", S.installId)
            .s("launch", kind)
            .b("first_run", firstRun)
            .n("launches_total", S.launches)
            .s("install_week", isoWeek(S.installDate * 1000))
            .n("days_since_install", daysSinceInstall())
            .s("windows", S.windows)
            .n("os_build", S.build)
            .s("arch", S.arch)
            .b("detailed_stats", detailed());
    }
    if (detailed()) {
        environment(p);
        if (!extras.json.empty()) p.json += "," + extras.json;
    }
    enqueue("app_started", p.json, basic());
}

// Once a day while running, so an install that is never restarted still counts as in use.
void activePing() {
    if (!basic()) return;
    Props p;
    {
        std::lock_guard<std::mutex> lk(S.mu);
        const std::string day = today();
        if (S.lastActiveDay == day) return;
        S.lastActiveDay = day;
        saveState();
        p.s("install_id", S.installId).n("days_since_install", daysSinceInstall());
    }
    enqueue("app_active", p.json, true);
}

}   // namespace

// --------------------------------------------------------------- Props ----
Props& Props::s(const char* key, const std::string& value) {
    if (!json.empty()) json += ',';
    json += '"';
    json += key;
    json += "\":\"" + esc(value.substr(0, 180)) + "\"";
    return *this;
}
Props& Props::n(const char* key, double value) {
    char b[40];
    if (value == static_cast<double>(static_cast<long long>(value)) && value > -1e15 && value < 1e15)
        snprintf(b, sizeof(b), "%lld", static_cast<long long>(value));
    else
        snprintf(b, sizeof(b), "%.3f", value);
    if (!json.empty()) json += ',';
    json += '"';
    json += key;
    json += "\":";
    json += b;
    return *this;
}
Props& Props::b(const char* key, bool value) {
    if (!json.empty()) json += ',';
    json += '"';
    json += key;
    json += value ? "\":true" : "\":false";
    return *this;
}

// ----------------------------------------------------------------- API ----
void init(const std::wstring& dataDir, const char* appVersion, bool automatedRun) {
    S.ini = dataDir + L"telemetry.ini";
    S.log = dataDir + L"telemetry-log.jsonl";
    S.version = appVersion;

    // Which Aptabase app this build reports to. With no key, usage statistics
    // are not available in the build and nothing is ever sent.
    const std::string appKey = param("aptabase_key");

    // Where events go. A test can point a build at a stand-in on this PC, and nowhere else.
    wchar_t over[512] = L"";
    if (GetEnvironmentVariableW(L"FARSIGHT_TELEMETRY_URL", over, 512)) {
        wchar_t host[128] = L"";
        URL_COMPONENTS uc{sizeof(uc)};
        uc.lpszHostName = host;
        uc.dwHostNameLength = 128;
        if (WinHttpCrackUrl(over, 0, 0, &uc) && (!_wcsicmp(host, L"127.0.0.1") || !_wcsicmp(host, L"localhost"))) {
            S.host = host;
            S.port = uc.nPort;
            S.https = uc.nScheme == INTERNET_SCHEME_HTTPS;
            S.key = appKey.empty() ? "A-DEV-0000000000" : appKey;
        }
    }
    // An automated run reports nothing, unless it is explicitly marked as a test of this very thing.
    const bool markedDebug = GetEnvironmentVariableW(L"FARSIGHT_TELEMETRY_DEBUG", nullptr, 0) != 0;
    if (S.host.empty() && (!automatedRun || markedDebug)) {
        if (appKey.rfind("A-US-", 0) == 0) S.host = L"us.aptabase.com";
        else if (appKey.rfind("A-EU-", 0) == 0) S.host = L"eu.aptabase.com";
        S.port = INTERNET_DEFAULT_HTTPS_PORT;
        S.https = true;
        S.key = appKey;
    }
    if (S.host.empty()) return;   // not available: nothing is read, written or sent

    OSVERSIONINFOEXW os{sizeof(os)};
    RtlGetVersion(&os);
    S.build = static_cast<int>(os.dwBuildNumber);
    S.osVersion = std::to_string(os.dwMajorVersion) + "." + std::to_string(os.dwMinorVersion) + "." + std::to_string(os.dwBuildNumber);
    S.windows = os.wProductType != VER_NT_WORKSTATION ? "server" : os.dwBuildNumber >= 22000 ? "11" : "10";
    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    S.arch = si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64 ? "Arm64"
             : si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 ? "X64" : "X86";
    wchar_t loc[LOCALE_NAME_MAX_LENGTH] = L"";
    GetUserDefaultLocaleName(loc, LOCALE_NAME_MAX_LENGTH);
    S.locale = narrow(loc).substr(0, 10);

    // A build run from a build folder reports as a debug build, which Aptabase keeps apart from real use.
    wchar_t exe[MAX_PATH] = L"";
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    CharLowerW(exe);
    S.debug = wcsstr(exe, L"\\build\\") != nullptr || markedDebug;

    S.installId = iniGet(L"installId");
    S.installDate = strtoull(iniGet(L"installDate", "0").c_str(), nullptr, 10);
    S.launches = atoi(iniGet(L"launches", "0").c_str());
    S.lastVersion = iniGet(L"lastVersion");
    S.lastActiveDay = iniGet(L"lastActiveDay");
    S.lastSummaryDay = iniGet(L"lastSummaryDay");
    S.capDay = iniGet(L"capDay");
    S.sentToday = atoi(iniGet(L"sentToday", "0").c_str());
    g_basic = iniGet(L"basic", "1") != "0";
    g_detailed = std::clamp(atoi(iniGet(L"detailed", "-1").c_str()), -1, 1);

    S.startedAt = unixMs();
    S.started = true;
    g_available = true;
    S.worker = std::thread(worker);
}

void shutdown(const Props& sessionEnd) {
    if (!S.started) return;
    S.started = false;
    if (detailed()) {
        Props p;
        p.n("minutes", static_cast<double>((unixMs() - S.startedAt) / kMinute));
        if (!sessionEnd.json.empty()) p.json += "," + sessionEnd.json;
        enqueue("session_ended", p.json, false);
    }
    {
        std::lock_guard<std::mutex> lk(S.mu);
        S.quit = true;
    }
    S.wake.notify_all();
    // Give the last batch a moment; closing the window must not hang on a dead network.
    if (WaitForSingleObject(S.worker.native_handle(), 3000) == WAIT_OBJECT_0) S.worker.join();
    else S.worker.detach();
}

bool available() { return g_available.load(std::memory_order_relaxed); }
bool basic() { return available() && g_basic.load(std::memory_order_relaxed); }
bool detailed() { return available() && g_detailed.load(std::memory_order_relaxed) == 1; }
bool undecided() { return available() && g_detailed.load(std::memory_order_relaxed) < 0; }

void setBasic(bool on) {
    if (!available() || g_basic == on) return;
    g_basic = on;
    std::lock_guard<std::mutex> lk(S.mu);
    iniPut(L"basic", on ? "1" : "0");
    if (!on) std::erase_if(S.queue, [](const Event& e) { return e.basicTier; });   // nothing more goes out
}

void setDetailed(bool on, const char* source, const Props& launchExtras) {
    if (!available()) return;
    const bool changed = g_detailed != (on ? 1 : 0);
    g_detailed = on ? 1 : 0;
    {
        std::lock_guard<std::mutex> lk(S.mu);
        iniPut(L"detailed", on ? "1" : "0");
        if (!on) std::erase_if(S.queue, [](const Event& e) { return !e.basicTier; });
    }
    if (!on) { g_used = 0; return; }
    if (!changed) return;
    track("telemetry_enabled", Props().s("source", source));
    sendStarted("consent", false, launchExtras);
    {
        std::lock_guard<std::mutex> lk(S.mu);
        S.soon = true;
    }
    S.wake.notify_all();
}

void launched(const char* kind, const Props& detailedExtras) {
    if (!available()) return;
    bool firstRun;
    std::string previous;
    {
        std::lock_guard<std::mutex> lk(S.mu);
        firstRun = S.installDate == 0;
        if (firstRun) S.installDate = unixMs() / 1000;
        if (S.installId.empty()) S.installId = randomHex();
        S.launches++;
        previous = S.lastVersion;
        S.lastVersion = S.version;
        saveState();
    }
    sendStarted(kind, firstRun, detailedExtras);
    activePing();
    if (!previous.empty() && previous != S.version) track("app_upgraded", Props().s("from", previous).s("to", S.version));
}

void tick(const Props& summary) {
    if (!available()) return;
    activePing();
    if (!detailed()) return;
    Props p;
    {
        std::lock_guard<std::mutex> lk(S.mu);
        const std::string day = today();
        const uint64_t up = unixMs() - S.startedAt;
        if (S.lastSummaryDay == day || up < 10 * kMinute) return;
        S.lastSummaryDay = day;
        saveState();
        p.n("days_since_install", daysSinceInstall())
            .s("install_week", isoWeek(S.installDate * 1000))
            .n("uptime_hours", static_cast<double>(up / (kHour / 10)) / 10.0);
    }
    if (!summary.json.empty()) p.json += "," + summary.json;
    enqueue("daily_summary", p.json, false);
}

void used(Use what) {
    if (g_detailed.load(std::memory_order_relaxed) != 1 || !available()) return;
    const uint32_t bit = 1u << static_cast<int>(what);
    if (g_used.load(std::memory_order_relaxed) & bit) return;
    if (g_used.fetch_or(bit) & bit) return;
    track("feature_used", Props().s("feature", kUseName[static_cast<int>(what)]));
}

void track(const char* name, const Props& props) {
    if (detailed()) enqueue(name, props.json, false);
}

std::wstring logFile() { return S.log; }

std::wstring privacyUrl() {
    const std::string url = param("privacy_url");
    return url.rfind("https://", 0) == 0 ? widen(url) : std::wstring();   // only ever a web page
}

}   // namespace telemetry
