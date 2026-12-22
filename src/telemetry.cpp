// Anonymous usage statistics: see telemetry.h for what is sent and why.
//
// Events wait in memory and go to Aptabase in batches from a worker thread
// (25 per request, Aptabase's limit), so nothing here ever blocks the UI. A
// daily cap keeps one install from flooding the service, and every event that
// is sent is also appended to telemetry-log.jsonl for the user to read.
#define NOMINMAX
#include "telemetry.h"

#include "params.h"   // the Aptabase key comes from farsight.params, not from here

#include <windows.h>
#include <winhttp.h>
#include <objbase.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdio>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

extern "C" __declspec(dllimport) LONG __stdcall RtlGetVersion(OSVERSIONINFOEXW*);

namespace telemetry {

// How this file, and no other, gets at the inside of an event, and at the few
// values that are not written in the source.
struct Inside {
    static const std::string& json(const Props& p) { return p.json_; }
    static void text(Props& p, Word key, const std::string& value);
};

namespace {

constexpr char kSdk[] = "farsight-telemetry@1.1";
constexpr int kDailyCap = 150;       // events per install per day,
constexpr int kForReports = 40;      // the last of which are kept for summing up,
constexpr int kPerName = 12;         // with no more than this of any one thing as it happens
constexpr int kTerms = 2;            // what detailed usage covers: raised when that grows, so a yes to less is asked again
constexpr size_t kMaxBatch = 25;     // Aptabase accepts at most 25 events a request
constexpr size_t kMaxLogLines = 400;
constexpr uint64_t kMinute = 60'000, kHour = 60 * kMinute, kDay = 24 * kHour;

struct Event {
    uint64_t id, at;   // at: milliseconds since 1970, UTC
    std::string name, session, props;
    bool basicTier;
};

struct State {
    std::wstring ini, log, host;
    INTERNET_PORT port = 0;
    bool https = true, debug = false, started = false;
    std::string version, key, osVersion, locale;
    Word arch = "X64", windows = "11";
    int build = 0;
    uint64_t startedAt = 0;

    // Kept in telemetry.ini.
    std::string installId, lastVersion, lastActiveDay, lastDayUsed, capDay;
    uint64_t installDate = 0;   // seconds since 1970
    int launches = 0, daysUsed = 0, sentToday = 0;
    std::string kept;           // usage.cpp's running totals, on their way there

    std::mutex mu;
    std::condition_variable wake;
    std::vector<Event> queue;
    uint64_t nextId = 1, sessionStart = 0, lastTouch = 0, earlierAt = 0;
    std::string session, earlier;
    std::string limitDay;              // the day the two below are for
    std::map<std::string, int> told;   // things reported as they happened, by name
    int leftOut = 0;
    bool quit = false, soon = false, capDirty = false, keptDirty = false;
    std::thread worker;
};
// Never freed: the worker may still be sending when the process leaves.
State& S = *new State;

std::atomic<bool> g_available{false}, g_basic{false};
std::atomic<int> g_detailed{-1};   // -1 not answered yet, 0 no, 1 yes
std::atomic<bool> g_askAgain{false};
std::atomic<uint64_t> g_inUse{0};  // when the window could last be seen
std::atomic<bool> g_break{false};  // it is back after an hour out of sight

// ------------------------------------------------------------ helpers ----
std::wstring widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }   // ASCII only
std::string narrow(const std::wstring& w) {
    std::string s;
    for (wchar_t c : w) s += c < 128 ? static_cast<char>(c) : '?';
    return s;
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
    iniPut(L"lastDayUsed", S.lastDayUsed);
    iniPut(L"daysUsed", std::to_string(S.daysUsed));
}

int daysSinceInstall() {   // S.mu held
    const uint64_t now = unixMs() / 1000;
    return S.installDate && now > S.installDate ? static_cast<int>((now - S.installDate) / 86400) : 0;
}

// Aptabase's numeric session id: start time in seconds times 10^8, plus a random suffix.
std::string newSession(uint64_t start) {
    GUID g{};
    CoCreateGuid(&g);
    return std::to_string(start / 1000 * 100'000'000ull + g.Data1 % 100'000'000u);
}
// A session lasts until Farsight has not been used for an hour. Aptabase takes the time
// from its first event to its last for its length, so what is reported about an earlier
// one (a run that was cut short) must not go into this one.
const std::string& sessionFor(uint64_t at) {   // S.mu held
    if (!S.session.empty() && at < S.sessionStart) {
        if (S.earlierAt != at) {
            S.earlierAt = at;
            S.earlier = newSession(at);
        }
        return S.earlier;
    }
    const uint64_t used = std::max(S.lastTouch, g_inUse.load(std::memory_order_relaxed));
    if (S.session.empty() || g_break.exchange(false) || (at > used && at - used >= kHour) || at - S.sessionStart >= 6 * kDay) {
        S.sessionStart = at;
        S.session = newSession(at);
    }
    S.lastTouch = std::max(S.lastTouch, at);
    return S.session;
}

// at: when it happened, if not now. room: how much of the day's allowance has to stay free.
void enqueue(Word name, const Props& props, bool basicTier, uint64_t at = 0, int room = 0) {
    const uint64_t now = unixMs();
    if (at == 0 || at > now || now - at > 22 * kHour) at = now;   // Aptabase turns away events more than a day old
    std::lock_guard<std::mutex> lk(S.mu);
    const std::string day = today();
    if (S.capDay != day) { S.capDay = day; S.sentToday = 0; }
    if (S.sentToday >= kDailyCap - room) { S.leftOut++; return; }
    S.sentToday++;
    S.capDirty = true;   // written by the worker: this may be the render thread
    S.queue.push_back({S.nextId++, at, name.str(), sessionFor(at), Inside::json(props), basicTier});
}

// ------------------------------------------------------------- sending ----
std::string bodyOf(const std::vector<Event>& batch) {
    std::string sys = "{\"isDebug\":" + std::string(S.debug ? "true" : "false") + ",\"osName\":\"Windows\",\"osVersion\":\"" +
                      esc(S.osVersion) + "\",\"locale\":\"" + esc(S.locale) + "\",\"appVersion\":\"" + esc(S.version) +
                      "\",\"appBuildNumber\":null,\"deviceModel\":\"" + S.arch.str() + "\",\"sdkVersion\":\"" + kSdk + "\"}";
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
        if (S.keptDirty) {
            S.keptDirty = false;
            iniPut(L"running", S.kept);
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
        .n("monitors", GetSystemMetrics(SM_CMONITORS))
        .n("dpi_scale", GetDpiForSystem() * 100 / 96);
    Inside::text(p, "screen", screen);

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
    Word where = "other";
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
void sendStarted(Word kind, bool firstRun, const Props& extras) {
    if (!basic() && !detailed()) return;
    Props p;
    {
        std::lock_guard<std::mutex> lk(S.mu);
        Inside::text(p, "install_id", S.installId);
        p.s("launch", kind).b("first_run", firstRun).n("launches_total", S.launches);
        Inside::text(p, "install_week", isoWeek(S.installDate * 1000));
        p.n("days_since_install", daysSinceInstall())
            .s("windows", S.windows)
            .n("os_build", S.build)
            .s("arch", S.arch)
            .b("detailed_stats", detailed());
    }
    if (detailed()) {
        environment(p);
        p.add(extras);
    }
    enqueue("app_started", p, basic());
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
        Inside::text(p, "install_id", S.installId);
        p.n("days_since_install", daysSinceInstall());
    }
    enqueue("app_active", p, true);
}

// On how many days Farsight has been run. Counted on this PC; only detailed usage reports it.
void countDay() {
    std::lock_guard<std::mutex> lk(S.mu);
    const std::string day = today();
    if (S.lastDayUsed == day) return;
    S.lastDayUsed = day;
    S.daysUsed++;
    saveState();
}

}   // namespace

// --------------------------------------------------------------- Props ----
void Inside::text(Props& p, Word key, const std::string& value) {
    std::string& j = p.json_;
    if (!j.empty()) j += ',';
    j += '"';
    j += key.str();
    j += "\":\"" + esc(value.substr(0, 180)) + "\"";   // Aptabase cuts a value there itself
}
Props& Props::s(Word key, Word value) {
    Inside::text(*this, key, value.str());
    return *this;
}
Props& Props::version(Word key, const std::string& value) {
    const bool ok = !value.empty() && value.size() <= 24 && value.find_first_not_of("0123456789.") == std::string::npos;
    Inside::text(*this, key, ok ? value : "unknown");
    return *this;
}
Props& Props::n(Word key, double value) {
    if (!std::isfinite(value)) value = 0;   // JSON has no word for it, and one bad event loses the whole request
    char b[40];
    if (value == static_cast<double>(static_cast<long long>(value)) && value > -1e15 && value < 1e15)
        snprintf(b, sizeof(b), "%lld", static_cast<long long>(value));
    else
        snprintf(b, sizeof(b), "%.3f", value);
    if (!json_.empty()) json_ += ',';
    json_ += '"';
    json_ += key.str();
    json_ += "\":";
    json_ += b;
    return *this;
}
Props& Props::b(Word key, bool value) {
    if (!json_.empty()) json_ += ',';
    json_ += '"';
    json_ += key.str();
    json_ += value ? "\":true" : "\":false";
    return *this;
}
Props& Props::add(const Props& more) {
    if (!json_.empty() && !more.json_.empty()) json_ += ',';
    json_ += more.json_;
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
    S.windows = os.wProductType != VER_NT_WORKSTATION ? Word("server") : os.dwBuildNumber >= 22000 ? Word("11") : Word("10");
    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    S.arch = si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64 ? Word("Arm64")
             : si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 ? Word("X64") : Word("X86");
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
    S.lastDayUsed = iniGet(L"lastDayUsed");
    S.daysUsed = atoi(iniGet(L"daysUsed", "0").c_str());
    S.capDay = iniGet(L"capDay");
    S.sentToday = atoi(iniGet(L"sentToday", "0").c_str());
    g_basic = iniGet(L"basic", "1") != "0";
    g_detailed = std::clamp(atoi(iniGet(L"detailed", "-1").c_str()), -1, 1);
    if (g_detailed == 1 && atoi(iniGet(L"detailedTerms", "1").c_str()) < kTerms) {
        g_detailed = -1;   // agreed to, but to less than it covers now: nothing more is sent until asked again
        g_askAgain = true;
    }

    S.startedAt = unixMs();
    S.started = true;
    g_available = true;
    S.worker = std::thread(worker);
}

void shutdown() {
    if (!S.started) return;
    S.started = false;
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
bool askAgain() { return undecided() && g_askAgain.load(std::memory_order_relaxed); }

void setBasic(bool on) {
    if (!available() || g_basic == on) return;
    g_basic = on;
    std::lock_guard<std::mutex> lk(S.mu);
    iniPut(L"basic", on ? "1" : "0");
    if (!on) std::erase_if(S.queue, [](const Event& e) { return e.basicTier; });   // nothing more goes out
}

void setDetailed(bool on, Word source, const Props& launchExtras) {
    if (!available()) return;
    const bool changed = g_detailed != (on ? 1 : 0);
    g_detailed = on ? 1 : 0;
    {
        std::lock_guard<std::mutex> lk(S.mu);
        iniPut(L"detailed", on ? "1" : "0");
        iniPut(L"detailedTerms", std::to_string(kTerms));
        if (!on) {
            std::erase_if(S.queue, [](const Event& e) { return !e.basicTier; });
            S.kept.clear();
            S.keptDirty = false;
            iniPut(L"running", "");
        }
    }
    if (!on || !changed) return;
    track("telemetry_enabled", Props().s("source", source));
    sendStarted("consent", false, launchExtras);
    {
        std::lock_guard<std::mutex> lk(S.mu);
        S.soon = true;
    }
    S.wake.notify_all();
}

void launched(Word kind, const Props& detailedExtras, bool updatedInApp) {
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
    countDay();
    sendStarted(kind, firstRun, detailedExtras);
    activePing();
    if (!previous.empty() && previous != S.version)
        track("app_upgraded", Props().version("from", previous).version("to", S.version)
                                  .s("method", updatedInApp ? Word("in_the_app") : Word("by_hand")));
}

void tick() {
    if (!available()) return;
    countDay();
    activePing();
}

void track(Word name, const Props& props) {
    if (!detailed()) return;
    {
        std::lock_guard<std::mutex> lk(S.mu);
        const std::string day = today();
        if (S.limitDay != day) { S.limitDay = day; S.told.clear(); }
        if (S.told[name.str()] >= kPerName) { S.leftOut++; return; }
        S.told[name.str()]++;
    }
    enqueue(name, props, false, 0, kForReports);
}

void report(Word name, const Props& props, uint64_t at) {
    if (detailed()) enqueue(name, props, false, at);
}

int leftOut() {
    std::lock_guard<std::mutex> lk(S.mu);
    return std::exchange(S.leftOut, 0);
}

void aboutInstall(Props& p) {
    std::lock_guard<std::mutex> lk(S.mu);
    const int days = daysSinceInstall();
    Inside::text(p, "install_id", S.installId);
    p.s("install_age", days < 1 ? Word("first_day") : days < 7 ? Word("first_week") : days < 30 ? Word("first_month") : Word("older"))
        .n("days_since_install", days)
        .n("days_used", S.daysUsed)
        .n("launches_total", S.launches);
}

void keep(const std::string& totals, bool now) {
    if (!available() || (!detailed() && !totals.empty())) return;
    std::lock_guard<std::mutex> lk(S.mu);
    S.kept = totals;
    S.keptDirty = !now;   // the worker writes it, unless there is no time to wait for that
    if (now) iniPut(L"running", totals);
}

std::string kept() {
    if (!available()) return {};
    std::wstring running(8192, L'\0');
    running.resize(GetPrivateProfileStringW(L"telemetry", L"running", L"", running.data(), 8192, S.ini.c_str()));
    return narrow(running);
}

void stillInUse() {
    const uint64_t now = unixMs(), last = g_inUse.exchange(now);
    if (last && now > last && now - last >= kHour) g_break = true;
}

std::wstring logFile() { return S.log; }

std::wstring privacyUrl() {
    const std::string url = param("privacy_url");
    return url.rfind("https://", 0) == 0 ? widen(url) : std::wstring();   // only ever a web page
}

}   // namespace telemetry
