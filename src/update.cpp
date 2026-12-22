// Updates for the viewer: see update.h for the whole story.
//
// One worker thread does the asking and the installing, so nothing here ever
// blocks the UI; the UI reads a snapshot of where things stand.
#define NOMINMAX
#include "update.h"

#include "params.h"
#include "telemetry.h"
#include "version.h"

#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace update {
namespace {

constexpr wchar_t kAsset[] = L"farsight.exe";
constexpr wchar_t kChecksum[] = L"farsight.exe.sha256";
constexpr int64_t kDay = 24 * 3600;
constexpr uint64_t kMaxJson = 4ull << 20;   // a release's record is a few KB
constexpr uint64_t kMaxExe = 64ull << 20;   // farsight.exe is about 2 MB

// ------------------------------------------------------------ versions ----
struct Ver {
    int a = -1, b = 0, c = 0;
    bool ok() const { return a >= 0; }
    bool operator>(const Ver& o) const { return std::tie(a, b, c) > std::tie(o.a, o.b, o.c); }
    bool operator==(const Ver& o) const { return std::tie(a, b, c) == std::tie(o.a, o.b, o.c); }
    std::wstring str() const { return ok() ? std::to_wstring(a) + L"." + std::to_wstring(b) + L"." + std::to_wstring(c) : L"?"; }
};

bool digit(wchar_t c) { return c >= L'0' && c <= L'9'; }

// "v1.2.3", "1.2", "v1.2.3-beta" give 1.2.3, 1.2.0, 1.2.3. Anything else is not a version.
Ver parseVer(const std::wstring& s) {
    size_t i = 0;
    if (i < s.size() && (s[i] == L'v' || s[i] == L'V')) i++;
    int part[3] = {0, 0, 0}, n = 0;
    while (n < 3 && i < s.size() && digit(s[i])) {
        int x = 0;
        for (int len = 0; i < s.size() && digit(s[i]); i++)
            if (++len <= 6) x = x * 10 + (s[i] - L'0');
        part[n++] = x;
        if (n < 3 && i + 1 < s.size() && s[i] == L'.' && digit(s[i + 1])) i++;
        else break;
    }
    Ver v;
    if (n >= 2) { v.a = part[0]; v.b = part[1]; v.c = part[2]; }
    return v;
}

// ------------------------------------------------------------- helpers ----
std::wstring wide(const std::string& s) {   // from UTF-8
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n > 0 ? n : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
std::string ascii(const std::wstring& w) {
    std::string s;
    for (wchar_t c : w) s += c < 128 ? static_cast<char>(c) : '?';
    return s;
}
int64_t unixNow() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return static_cast<int64_t>(((static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) / 10000000ull) - 11644473600ll;
}
bool exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }
std::wstring folderOf(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
}

bool elevated() {
    HANDLE t = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return false;
    TOKEN_ELEVATION e{};
    DWORD n = 0;
    const bool yes = GetTokenInformation(t, TokenElevation, &e, sizeof(e), &n) && e.TokenIsElevated;
    CloseHandle(t);
    return yes;
}

// Windows' own words for an error, lower-case first so they read on after a colon.
std::wstring sysError(DWORD e, HMODULE from = nullptr) {
    wchar_t buf[300] = L"";
    FormatMessageW((from ? FORMAT_MESSAGE_FROM_HMODULE : 0) | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, from, e, 0,
                   buf, 300, nullptr);
    std::wstring s = buf;
    while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r' || s.back() == L' ' || s.back() == L'.')) s.pop_back();
    if (s.empty()) return L"error " + std::to_wstring(e);
    if (s.size() > 1 && iswupper(s[0]) && iswlower(s[1])) s[0] = towlower(s[0]);
    return s;
}
std::wstring netError(DWORD e) {
    switch (e) {
        case ERROR_WINHTTP_NAME_NOT_RESOLVED:
        case ERROR_WINHTTP_CANNOT_CONNECT:
        case ERROR_WINHTTP_CONNECTION_ERROR: return L"no connection to the server";
        case ERROR_WINHTTP_TIMEOUT: return L"the server did not answer in time";
        case ERROR_WINHTTP_SECURE_FAILURE: return L"the secure connection could not be set up";
        case ERROR_WINHTTP_REDIRECT_FAILED: return L"the server sent the download somewhere it may not go";
    }
    return sysError(e, GetModuleHandleW(L"winhttp.dll"));
}

// "2026-12-10T21:47:41Z" as this PC writes a date, in its own time zone.
std::wstring dateOf(const std::string& iso) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    if (sscanf_s(iso.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &s) != 6 || y < 2000 || y > 9999 || mo < 1 ||
        mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 || mi > 59 || s < 0 || s > 60)
        return {};
    SYSTEMTIME utc{static_cast<WORD>(y), static_cast<WORD>(mo), 0, static_cast<WORD>(d), static_cast<WORD>(h),
                   static_cast<WORD>(mi), static_cast<WORD>(std::min(s, 59)), 0};
    SYSTEMTIME local{};
    if (!SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) local = utc;
    wchar_t out[64] = L"";
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &local, L"d MMM yyyy", out, 64, nullptr);
    return out;
}

// ---------------------------------------------------------------- JSON ----
// Just enough JSON for GitHub's release record: every kind of value, strings
// with all their escapes, a depth limit, and nothing trusted about the input.
struct Json {
    enum Kind { Null, Bool, Number, String, Array, Object } kind = Null;
    bool flag = false;
    double num = 0;
    std::string text;                                   // UTF-8
    std::vector<Json> items;                            // an array's values
    std::vector<std::pair<std::string, Json>> fields;   // an object's members
    const Json* operator[](const char* key) const {
        if (kind == Object)
            for (const auto& f : fields)
                if (f.first == key) return &f.second;
        return nullptr;
    }
};

class JsonReader {
public:
    explicit JsonReader(const std::string& s) : p_(s.data()), end_(s.data() + s.size()) {}
    bool read(Json& out) {
        if (!value(out, 0)) return false;
        blank();
        return p_ == end_;
    }

private:
    const char* p_;
    const char* end_;

    void blank() {
        while (p_ < end_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\n' || *p_ == '\r')) p_++;
    }
    bool take(char c) {
        blank();
        if (p_ >= end_ || *p_ != c) return false;
        p_++;
        return true;
    }
    bool word(const char* w) {
        const size_t n = strlen(w);
        if (static_cast<size_t>(end_ - p_) < n || memcmp(p_, w, n) != 0) return false;
        p_ += n;
        return true;
    }
    bool hex4(uint32_t& v) {
        if (end_ - p_ < 4) return false;
        v = 0;
        for (int i = 0; i < 4; i++) {
            const char c = *p_++;
            v <<= 4;
            if (c >= '0' && c <= '9') v |= c - '0';
            else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
            else return false;
        }
        return true;
    }
    static void utf8(std::string& o, uint32_t c) {
        if (c < 0x80) {
            o += static_cast<char>(c);
        } else if (c < 0x800) {
            o += static_cast<char>(0xC0 | (c >> 6));
            o += static_cast<char>(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            o += static_cast<char>(0xE0 | (c >> 12));
            o += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            o += static_cast<char>(0x80 | (c & 0x3F));
        } else {
            o += static_cast<char>(0xF0 | (c >> 18));
            o += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
            o += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            o += static_cast<char>(0x80 | (c & 0x3F));
        }
    }
    bool string(std::string& o) {
        if (!take('"')) return false;
        while (p_ < end_) {
            const char c = *p_++;
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return false;
            if (c != '\\') {
                o += c;
                continue;
            }
            if (p_ >= end_) return false;
            switch (*p_++) {
                case '"': o += '"'; break;
                case '\\': o += '\\'; break;
                case '/': o += '/'; break;
                case 'b': o += '\b'; break;
                case 'f': o += '\f'; break;
                case 'n': o += '\n'; break;
                case 'r': o += '\r'; break;
                case 't': o += '\t'; break;
                case 'u': {
                    uint32_t hi = 0, lo = 0;
                    if (!hex4(hi)) return false;
                    if (hi >= 0xD800 && hi <= 0xDBFF) {   // half of a pair: the other half must follow
                        if (!word("\\u") || !hex4(lo) || lo < 0xDC00 || lo > 0xDFFF) return false;
                        hi = 0x10000 + ((hi - 0xD800) << 10) + (lo - 0xDC00);
                    } else if (hi >= 0xDC00 && hi <= 0xDFFF) {
                        return false;
                    }
                    utf8(o, hi);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }
    bool value(Json& v, int depth) {
        if (depth > 32) return false;
        blank();
        if (p_ >= end_) return false;
        switch (*p_) {
            case '{':
                p_++;
                v.kind = Json::Object;
                if (take('}')) return true;
                do {
                    std::string key;
                    Json item;
                    if (!string(key) || !take(':') || !value(item, depth + 1)) return false;
                    v.fields.emplace_back(std::move(key), std::move(item));
                } while (take(','));
                return take('}');
            case '[':
                p_++;
                v.kind = Json::Array;
                if (take(']')) return true;
                do {
                    Json item;
                    if (!value(item, depth + 1)) return false;
                    v.items.push_back(std::move(item));
                } while (take(','));
                return take(']');
            case '"':
                v.kind = Json::String;
                return string(v.text);
            case 't':
                v.kind = Json::Bool;
                v.flag = true;
                return word("true");
            case 'f':
                v.kind = Json::Bool;
                return word("false");
            case 'n':
                return word("null");
            default: {
                const char* start = p_;
                while (p_ < end_ && ((*p_ >= '0' && *p_ <= '9') || *p_ == '-' || *p_ == '+' || *p_ == '.' || *p_ == 'e' || *p_ == 'E'))
                    p_++;
                if (p_ == start || p_ - start > 40) return false;
                v.kind = Json::Number;
                v.num = strtod(std::string(start, p_).c_str(), nullptr);
                return true;
            }
        }
    }
};

// ---------------------------------------------------------------- state ----
struct Release {
    Ver ver;
    std::wstring tag, page, published, exeUrl, sumUrl;
    uint64_t exeSize = 0;
    bool insecure = false;   // farsight.exe or its checksum was offered at an address that is not HTTPS (and was ignored)
};

struct State {
    std::wstring ini, api, releases, exe, agent;
    Ver current;
    bool persist = true;    // the switch is saved (not in the demo)
    bool onItsOwn = true;   // checks without being asked (not in the demo)
    void (*ready)() = nullptr;

    std::mutex mu;
    std::condition_variable wake;
    bool started = false, wantCheck = false, wantInstall = false, checkedThisRun = false;
    std::atomic<bool> quit{false}, automatic{true};
    Status st;
    std::thread worker;
    std::mutex swapping;   // held while the exe is being replaced: leaving halfway would leave no exe at all
};
// Never freed: the worker may still be busy when the process leaves.
State& S = *new State;
std::atomic<uint32_t> g_seq{0};

void bump() {   // S.mu held
    S.st.seq = ++g_seq;
}

std::wstring iniGet(const wchar_t* key) {
    wchar_t buf[64] = L"";
    GetPrivateProfileStringW(L"update", key, L"", buf, 64, S.ini.c_str());
    return buf;
}
void iniPut(const wchar_t* key, const std::wstring& v) {
    if (S.persist) WritePrivateProfileStringW(L"update", key, v.c_str(), S.ini.c_str());
}

// --------------------------------------------------------------- HTTP ----
bool isLocal(const std::wstring& host) { return !_wcsicmp(host.c_str(), L"127.0.0.1") || !_wcsicmp(host.c_str(), L"localhost"); }

// An address Farsight may fetch or open: HTTPS, or plain HTTP to a stand-in on
// this PC during a test.
bool crack(const std::wstring& url, std::wstring& host, std::wstring& path, INTERNET_PORT& port, bool& https) {
    wchar_t h[256] = L"", p[2048] = L"", x[2048] = L"";
    URL_COMPONENTS uc{sizeof(uc)};
    uc.lpszHostName = h;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = p;
    uc.dwUrlPathLength = 2048;
    uc.lpszExtraInfo = x;
    uc.dwExtraInfoLength = 2048;
    if (url.empty() || !WinHttpCrackUrl(url.c_str(), 0, 0, &uc) || !*h) return false;
    host = h;
    path = std::wstring(p) + x;
    port = uc.nPort;
    https = uc.nScheme == INTERNET_SCHEME_HTTPS;
    return https || (uc.nScheme == INTERNET_SCHEME_HTTP && isLocal(host));
}
bool allowed(const std::wstring& url) {
    std::wstring host, path;
    INTERNET_PORT port = 0;
    bool https = false;
    return crack(url, host, path, port, https);
}

// One GET. The body goes to sink in pieces (sink returns false to stop), with
// the length the server announced, or 0. Returns the HTTP status, or 0 with err
// set when there was no answer or the transfer was cut short.
int httpGet(const std::wstring& url, bool api, uint64_t cap, const std::function<bool(const char*, DWORD, uint64_t)>& sink,
            std::wstring& err) {
    std::wstring host, path;
    INTERNET_PORT port = 0;
    bool https = false;
    if (!crack(url, host, path, port, https)) {
        err = L"the address is not an HTTPS one";
        return 0;
    }
    HINTERNET ses = WinHttpOpen(S.agent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) {
        err = netError(GetLastError());
        return 0;
    }
    WinHttpSetTimeouts(ses, 10000, 10000, 15000, 30000);
    int status = 0;
    HINTERNET con = WinHttpConnect(ses, host.c_str(), port, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             https ? WINHTTP_FLAG_SECURE : 0)
                        : nullptr;
    // GitHub's API asks for a User-Agent (WinHttpOpen gives one) and a version.
    const wchar_t* headers = api ? L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n"
                                 : L"Accept: application/octet-stream\r\n";
    if (!req) {
        err = netError(GetLastError());
    } else if (!WinHttpSendRequest(req, headers, static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
               !WinHttpReceiveResponse(req, nullptr)) {
        err = netError(GetLastError());
    } else {
        DWORD code = 0, size = sizeof(code);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &size,
                            WINHTTP_NO_HEADER_INDEX);
        status = static_cast<int>(code);
        if (code == 200) {
            wchar_t len[32] = L"";
            DWORD lsz = sizeof(len);
            uint64_t total = 0;
            if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, len, &lsz, WINHTTP_NO_HEADER_INDEX))
                total = _wcstoui64(len, nullptr, 10);
            if (total > cap) {
                err = L"the server sent far more than expected";
                status = 0;
            }
            std::vector<char> buf(64 * 1024);
            for (uint64_t got = 0; status;) {
                DWORD n = 0;
                if (!WinHttpReadData(req, buf.data(), static_cast<DWORD>(buf.size()), &n)) {
                    err = netError(GetLastError());
                    status = 0;
                } else if (n == 0) {
                    break;
                } else if ((got += n) > cap) {
                    err = L"the server sent far more than expected";
                    status = 0;
                } else if (!sink(buf.data(), n, total)) {
                    if (err.empty()) err = L"stopped";
                    status = 0;
                }
            }
        }
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return status;
}

std::wstring httpProblem(int status, const std::wstring& err) {
    if (!status) return err;
    std::wstring s = L"the server answered HTTP " + std::to_wstring(status);
    if (status == 403 || status == 429) s += L" (too many checks from this network; that clears within the hour)";
    return s;
}

// ----------------------------------------------------- what was published ----
// GitHub's record of the latest release: its version, page and date, and the
// two files an update needs. A draft or pre-release (which this address never
// returns anyway) or a tag that is not a version offers nothing.
bool parseRelease(const std::string& body, Release& r) {
    Json j;
    if (!JsonReader(body).read(j) || j.kind != Json::Object) return false;
    auto str = [](const Json* v) { return v && v->kind == Json::String ? v->text : std::string(); };
    auto yes = [](const Json* v) { return v && v->kind == Json::Bool && v->flag; };
    if (yes(j["draft"]) || yes(j["prerelease"])) return true;
    r.tag = wide(str(j["tag_name"]));
    r.ver = parseVer(r.tag);
    if (!r.ver.ok()) return true;
    const std::wstring page = wide(str(j["html_url"]));
    r.page = allowed(page) ? page : notesUrl(r.ver.str());
    r.published = dateOf(str(j["published_at"]));
    if (const Json* assets = j["assets"]; assets && assets->kind == Json::Array) {
        for (const Json& a : assets->items) {
            const std::wstring name = wide(str(a["name"])), url = wide(str(a["browser_download_url"]));
            const bool exe = !_wcsicmp(name.c_str(), kAsset), sum = !_wcsicmp(name.c_str(), kChecksum);
            if (!exe && !sum) continue;
            if (!allowed(url)) {
                r.insecure = true;
                continue;
            }
            if (sum) {
                r.sumUrl = url;
                continue;
            }
            r.exeUrl = url;
            const Json* size = a["size"];
            r.exeSize = size && size->kind == Json::Number && size->num > 0 && size->num < 1e12 ? static_cast<uint64_t>(size->num) : 0;
        }
    }
    return true;
}

// The first run of exactly 64 hex digits: "<hash>  farsight.exe", or the bare hash.
std::string parseChecksum(const std::string& s) {
    for (size_t i = 0; i < s.size();) {
        size_t j = i;
        while (j < s.size() && isxdigit(static_cast<unsigned char>(s[j]))) j++;
        if (j - i == 64) {
            std::string h = s.substr(i, 64);
            for (char& c : h) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
            return h;
        }
        i = j > i ? j : i + 1;
    }
    return {};
}

// ------------------------------------------------------- the download ----
std::string sha256Of(const std::wstring& path) {
    std::string hex;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return hex;
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    if (BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)) &&
        BCRYPT_SUCCESS(BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0))) {
        std::vector<UCHAR> buf(64 * 1024);
        DWORD n = 0;
        bool ok = true;
        while ((ok = ReadFile(f, buf.data(), static_cast<DWORD>(buf.size()), &n, nullptr) != FALSE) && n)
            if (!BCRYPT_SUCCESS(BCryptHashData(h, buf.data(), n, 0))) ok = false;
        UCHAR out[32];
        if (ok && BCRYPT_SUCCESS(BCryptFinishHash(h, out, sizeof(out), 0))) {
            char b[3];
            for (UCHAR c : out) {
                snprintf(b, sizeof(b), "%02x", c);
                hex += b;
            }
        }
    }
    if (h) BCryptDestroyHash(h);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(f);
    return hex;
}

bool startsLikeAProgram(const std::wstring& path) {
    char mz[2] = {};
    DWORD n = 0;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    const bool ok = ReadFile(f, mz, 2, &n, nullptr) && n == 2 && mz[0] == 'M' && mz[1] == 'Z';
    CloseHandle(f);
    return ok;
}

// The version a file says it is, from its version resource.
Ver fileVersion(const std::wstring& path) {
    Ver v;
    DWORD ignored = 0;
    const DWORD n = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (!n) return v;
    std::vector<char> buf(n);
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT len = 0;
    if (GetFileVersionInfoW(path.c_str(), 0, n, buf.data()) && VerQueryValueW(buf.data(), L"\\", reinterpret_cast<void**>(&fi), &len) &&
        fi && len >= sizeof(*fi)) {
        v.a = HIWORD(fi->dwFileVersionMS);
        v.b = LOWORD(fi->dwFileVersionMS);
        v.c = HIWORD(fi->dwFileVersionLS);
    }
    return v;
}

// Whether this copy can put a new version in its own place, and if not, why not.
bool canReplace(std::wstring& why) {
    const std::wstring dir = folderOf(S.exe);
    if (dir.empty() || S.exe.size() < 5 || _wcsicmp(S.exe.c_str() + S.exe.size() - 4, L".exe") != 0) {
        why = L"Farsight is not running from its own exe, so it cannot replace it.";
        return false;
    }
    // A copy built from source runs from the checkout's build folder; that one is rebuilt, not replaced.
    const std::wstring checkout = folderOf(dir);
    if (!_wcsicmp(dir.c_str() + checkout.size() + 1, L"build") && exists(checkout + L"\\build.cmd") && exists(checkout + L"\\src\\app.cpp")) {
        why = L"This copy was built from source, so it is left for you to rebuild.";
        return false;
    }
    // A running exe can be renamed but not overwritten, and either needs a folder Farsight can write to.
    const std::wstring probe = dir + L"\\.farsight-update-" + std::to_wstring(GetCurrentProcessId());
    HANDLE f = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        why = L"Farsight cannot write to " + dir + L"." +
              (elevated() ? std::wstring() : L" Run it as administrator, or move farsight.exe to a folder of your own, to update it there.");
        return false;
    }
    CloseHandle(f);
    return true;
}

// What an update leaves behind: the version it replaced (<exe>.old, which can
// only go once that copy has exited) and any download that never finished.
void cleanup(std::wstring exe) {
    DeleteFileW((exe + L".download").c_str());
    const std::wstring dir = folderOf(exe) + L"\\";
    for (int attempt = 0; attempt < 30; attempt++) {
        WIN32_FIND_DATAW fd{};
        HANDLE find = FindFirstFileW((exe + L".old*").c_str(), &fd);
        if (find == INVALID_HANDLE_VALUE) return;
        bool left = false;
        do {
            if (!DeleteFileW((dir + fd.cFileName).c_str())) left = true;
        } while (FindNextFileW(find, &fd));
        FindClose(find);
        if (!left) return;
        Sleep(500);
    }
}

// ------------------------------------------------------------- the work ----
// Asks for the latest release. False, with the reason in problem, when there is
// no usable answer. A 404 (nothing published yet) is an answer with nothing in it.
bool latestRelease(Release& r, std::wstring& problem) {
    std::string body;
    std::wstring err;
    const int status = httpGet(S.api, true, kMaxJson,
                               [&](const char* d, DWORD n, uint64_t) {
                                   body.append(d, n);
                                   return !S.quit;
                               },
                               err);
    r = Release{};
    if (status == 404) return true;
    if (status != 200) problem = httpProblem(status, err);
    else if (!parseRelease(body, r)) problem = L"GitHub's answer could not be read";
    return problem.empty();
}

void checkNow() {
    {
        std::lock_guard<std::mutex> lk(S.mu);
        S.st.phase = Phase::Checking;
        S.st.note.clear();
        bump();
    }
    Release r;
    std::wstring problem;
    const bool answered = latestRelease(r, problem);
    const bool newer = answered && r.ver.ok() && r.ver > S.current;
    std::wstring why;
    const bool can = newer && canReplace(why);

    std::lock_guard<std::mutex> lk(S.mu);
    S.checkedThisRun = true;
    if (!answered) {
        S.st.phase = Phase::CheckFailed;
        S.st.note = problem;
    } else {
        S.st.checkedAt = unixNow();
        iniPut(L"lastCheck", std::to_wstring(S.st.checkedAt));
        S.st.phase = newer ? Phase::Available : Phase::Latest;
        S.st.latest = newer ? r.ver.str() : L"";
        S.st.published = newer ? r.published : L"";
        S.st.notesUrl = newer ? r.page : L"";
        S.st.canInstall = can;
        S.st.note = newer ? why : L"";
    }
    bump();
}

void fail(telemetry::Word stage, telemetry::Word reason, const std::wstring& why) {
    std::wstring latest;
    {
        std::lock_guard<std::mutex> lk(S.mu);
        S.st.phase = Phase::Failed;
        S.st.note = why;
        S.st.progress = 0;
        latest = S.st.latest;
        bump();
    }
    telemetry::track("update_failed", telemetry::Props()
                                          .version("from", ascii(S.current.str()))
                                          .version("to", ascii(latest))
                                          .s("stage", stage)
                                          .s("reason", reason));
}

void installNow() {
    {
        std::lock_guard<std::mutex> lk(S.mu);
        if (S.st.phase != Phase::Available && S.st.phase != Phase::Failed) return;
        S.st.phase = Phase::Downloading;
        S.st.progress = 0;
        S.st.note.clear();
        bump();
    }
    std::wstring why;
    if (!canReplace(why)) return fail("install", "folder", why);

    // Ask again rather than trust the last check: since then the release may have
    // gained its checksum, been withdrawn, or been followed by a newer one.
    Release r;
    if (!latestRelease(r, why)) {
        if (S.quit) return;
        return fail("download", "network", why);
    }
    if (!r.ver.ok() || !(r.ver > S.current)) return fail("download", "withdrawn", L"GitHub no longer offers it as the latest release");
    {
        std::lock_guard<std::mutex> lk(S.mu);
        S.st.latest = r.ver.str();
        S.st.published = r.published;
        S.st.notesUrl = r.page;
        bump();
    }
    if (r.insecure) return fail("download", "not_https", L"the release offers its files at an address that is not HTTPS");
    if (r.exeUrl.empty()) return fail("download", "no_exe", L"the release has no farsight.exe");
    if (r.sumUrl.empty())
        return fail("download", "no_checksum", L"the release has no farsight.exe.sha256 to check the download against");

    // The checksum comes first: without it the download would never be used.
    std::string sumText;
    std::wstring err;
    int status = httpGet(r.sumUrl, false, 4096,
                         [&](const char* d, DWORD n, uint64_t) {
                             sumText.append(d, n);
                             return !S.quit;
                         },
                         err);
    if (S.quit) return;
    if (status != 200) return fail("download", "network", httpProblem(status, err));
    const std::string want = parseChecksum(sumText);
    if (want.empty()) return fail("verify", "no_checksum", L"farsight.exe.sha256 holds no SHA-256 checksum");

    // The download goes beside this exe, so it ends up with the folder's permissions and can be renamed into place.
    const std::wstring tmp = S.exe + L".download";
    DeleteFileW(tmp.c_str());
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return fail("download", "folder", L"Farsight could not write " + tmp);
    uint64_t got = 0;
    bool wrote = true;
    status = httpGet(r.exeUrl, false, r.exeSize ? r.exeSize : kMaxExe,
                     [&](const char* d, DWORD n, uint64_t total) {
                         DWORD w = 0;
                         if (!WriteFile(f, d, n, &w, nullptr) || w != n) {
                             wrote = false;
                             return false;
                         }
                         got += n;
                         const uint64_t of = r.exeSize ? r.exeSize : total;
                         const double p = of ? std::min(1.0, static_cast<double>(got) / static_cast<double>(of)) : 0.0;
                         std::lock_guard<std::mutex> lk(S.mu);
                         if (p - S.st.progress >= 0.01 || p >= 1.0) {
                             S.st.progress = p;
                             bump();
                         }
                         return !S.quit;
                     },
                     err);
    CloseHandle(f);
    if (S.quit || status != 200 || !wrote) {
        DeleteFileW(tmp.c_str());
        if (S.quit) return;
        return fail("download", wrote ? telemetry::Word("network") : telemetry::Word("folder"),
                    wrote ? httpProblem(status, err) : L"Farsight could not write " + tmp);
    }
    {
        std::lock_guard<std::mutex> lk(S.mu);
        S.st.phase = Phase::Installing;
        S.st.progress = 1;
        bump();
    }

    // Nothing is replaced until the download is shown to be what was published.
    std::optional<telemetry::Word> bad;
    std::wstring badWhy;
    if (r.exeSize && got != r.exeSize) {
        bad = telemetry::Word("size");
        badWhy = L"the download is " + std::to_wstring(got) + L" bytes, not the " + std::to_wstring(r.exeSize) + L" the release lists";
    } else if (!startsLikeAProgram(tmp)) {
        bad = telemetry::Word("not_exe");
        badWhy = L"the download is not a Windows program";
    } else if (sha256Of(tmp) != want) {
        bad = telemetry::Word("checksum");
        badWhy = L"the download does not match the SHA-256 checksum published with it";
    } else if (const Ver says = fileVersion(tmp); !(says == r.ver)) {
        bad = telemetry::Word("version");
        badWhy = L"the download says it is version " + says.str() + L", not " + r.ver.str();
    }
    if (bad) {
        DeleteFileW(tmp.c_str());
        return fail("verify", *bad, badWhy);
    }

    // This copy steps aside as <exe>.old (or .old-<pid>, if an older copy still runs from .old), the download takes its name.
    {
        std::lock_guard<std::mutex> g(S.swapping);
        if (S.quit) {
            DeleteFileW(tmp.c_str());
            return;
        }
        std::wstring old = S.exe + L".old";
        if (!DeleteFileW(old.c_str()) && exists(old)) old = S.exe + L".old-" + std::to_wstring(GetCurrentProcessId());
        if (!MoveFileExW(S.exe.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            const DWORD e = GetLastError();
            DeleteFileW(tmp.c_str());
            return fail("install", "rename", L"this copy could not be moved aside (" + sysError(e) + L")");
        }
        if (!MoveFileExW(tmp.c_str(), S.exe.c_str(), 0)) {
            const DWORD e = GetLastError();
            MoveFileExW(old.c_str(), S.exe.c_str(), 0);   // put this copy back
            DeleteFileW(tmp.c_str());
            return fail("install", "rename", L"the new version could not be put in place (" + sysError(e) + L")");
        }
    }
    {
        std::lock_guard<std::mutex> lk(S.mu);
        S.st.phase = Phase::Restarting;
        bump();
    }
    if (S.ready) S.ready();
}

void worker() {
    using clock = std::chrono::steady_clock;
    SetThreadDescription(GetCurrentThread(), L"update");
    std::unique_lock<std::mutex> lk(S.mu);
    auto next = clock::now() + std::chrono::seconds(5);   // the first look comes a little after start-up
    for (;;) {
        S.wake.wait_until(lk, next, [] { return S.quit || S.wantCheck || S.wantInstall; });
        if (S.quit) return;
        const bool install = std::exchange(S.wantInstall, false);
        bool check = std::exchange(S.wantCheck, false);
        if (clock::now() >= next) {
            // Then every half hour: is a check due (once a run, and once a day since the last answer)?
            next = clock::now() + std::chrono::minutes(30);
            check = check || (S.onItsOwn && S.automatic && (!S.checkedThisRun || unixNow() - S.st.checkedAt >= kDay));
        }
        const Phase p = S.st.phase;
        if (p == Phase::Downloading || p == Phase::Installing || p == Phase::Restarting) continue;
        if (!install && !check) continue;
        lk.unlock();
        if (install) installNow();
        else checkNow();
        lk.lock();
    }
}

// Who this copy is, where it lives, and where it asks: farsight.params, or for a
// test, a stand-in on this PC named by FARSIGHT_UPDATE_URL. A test run without
// one asks nobody.
bool setUp(bool automatedRun) {
    S.current = parseVer(L"" FARSIGHT_VERSION);
    S.agent = L"Farsight/" + S.current.str();
    S.exe.resize(32768);
    S.exe.resize(GetModuleFileNameW(nullptr, S.exe.data(), static_cast<DWORD>(S.exe.size())));
    S.releases = wide(param("releases_url"));
    if (!allowed(S.releases)) S.releases.clear();
    S.st.current = S.current.str();
    wchar_t over[1024] = L"";
    bool standIn = false;
    if (GetEnvironmentVariableW(L"FARSIGHT_UPDATE_URL", over, 1024) && over[0]) {
        std::wstring host, path;
        INTERNET_PORT port = 0;
        bool https = false;
        if (crack(over, host, path, port, https) && isLocal(host)) {
            S.api = over;
            standIn = true;
        }
    }
    if (!standIn && !automatedRun) S.api = wide(param("update_url"));
    if (!allowed(S.api)) S.api.clear();
    return standIn;
}

}   // namespace

// ------------------------------------------------------------------ API ----
void init(const std::wstring& settingsIni, bool automatedRun, bool demo, void (*ready)()) {
    S.ini = settingsIni;
    S.persist = !demo;
    S.ready = ready;
    const bool standIn = setUp(automatedRun);
    std::thread(cleanup, S.exe).detach();
    if (S.api.empty()) {
        S.st.note = automatedRun ? L"A test run does not check for updates." : L"This build does not check for updates.";
        bump();   // the UI's first look at status() comes from a change
        return;
    }
    S.onItsOwn = !demo || standIn;
    S.automatic = iniGet(L"check") != L"0";
    S.st.checkedAt = _wtoi64(iniGet(L"lastCheck").c_str());
    S.st.phase = Phase::Idle;
    bump();
    S.started = true;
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
    // A download in progress is dropped; closing the window must not wait on a slow network.
    if (WaitForSingleObject(S.worker.native_handle(), 2000) == WAIT_OBJECT_0) S.worker.join();
    else S.worker.detach();
    std::lock_guard<std::mutex> g(S.swapping);   // but never leave halfway through replacing the exe
}

bool automatic() { return S.automatic; }

void setAutomatic(bool on) {
    std::lock_guard<std::mutex> lk(S.mu);
    if (!S.started) return;
    S.automatic = on;
    iniPut(L"check", on ? L"1" : L"0");
    if (on && S.onItsOwn && !S.checkedThisRun) S.wantCheck = true;
    bump();
    S.wake.notify_all();
}

void check() {
    std::lock_guard<std::mutex> lk(S.mu);
    if (!S.started) return;
    const Phase p = S.st.phase;
    if (p == Phase::Checking || p == Phase::Downloading || p == Phase::Installing || p == Phase::Restarting) return;
    S.wantCheck = true;
    S.wake.notify_all();
}

void install() {
    std::lock_guard<std::mutex> lk(S.mu);
    if (!S.started || (S.st.phase != Phase::Available && S.st.phase != Phase::Failed)) return;
    S.wantInstall = true;
    S.wake.notify_all();
}

bool restart() {
    {
        std::lock_guard<std::mutex> lk(S.mu);
        if (S.st.phase != Phase::Restarting) return false;
    }
    // This run's arguments as they were typed, without an earlier --updated=<version>.
    const wchar_t* p = GetCommandLineW();
    if (*p == L'"') {
        for (p++; *p && *p != L'"'; p++) {}
        if (*p) p++;
    } else {
        while (*p && *p != L' ' && *p != L'\t') p++;
    }
    std::wstring args = p;
    for (size_t at; (at = args.find(L"--updated=")) != std::wstring::npos;) {
        size_t e = at;
        while (e < args.size() && args[e] != L' ' && args[e] != L'\t') e++;
        args.erase(at, e - at);
    }
    while (!args.empty() && (args.back() == L' ' || args.back() == L'\t')) args.pop_back();
    while (!args.empty() && (args.front() == L' ' || args.front() == L'\t')) args.erase(0, 1);
    std::wstring cmd = L"\"" + S.exe + L"\" " + (args.empty() ? L"" : args + L" ") + L"--updated=" + S.current.str();
    const std::wstring dir = folderOf(S.exe);
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(S.exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi)) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

Status status() {
    std::lock_guard<std::mutex> lk(S.mu);
    return S.st;
}

uint32_t seq() { return g_seq.load(std::memory_order_relaxed); }

std::wstring releasesUrl() { return S.releases; }

std::wstring notesUrl(const std::wstring& ver) { return S.releases.empty() ? std::wstring() : S.releases + L"/tag/v" + ver; }

std::wstring updatedFrom() {
    const wchar_t* at = wcsstr(GetCommandLineW(), L"--updated=");
    if (!at) return {};
    std::wstring v;
    for (at += 10; *at && *at != L' ' && *at != L'\t' && *at != L'"' && v.size() < 24; at++) v += *at;
    const Ver from = parseVer(v);
    return from.ok() && S.current > from ? from.str() : std::wstring();
}

std::wstring selftest() {
    S.persist = false;
    setUp(false);
    std::wstring out = L"this copy  " + S.current.str() + L"  " + S.exe + L"\r\nasks       " + (S.api.empty() ? L"nobody" : S.api) + L"\r\n";
    if (S.api.empty()) return out;
    std::string body;
    std::wstring err;
    const int status = httpGet(S.api, true, kMaxJson,
                               [&](const char* d, DWORD n, uint64_t) {
                                   body.append(d, n);
                                   return true;
                               },
                               err);
    out += L"answer     HTTP " + std::to_wstring(status) + L", " + std::to_wstring(body.size()) + L" bytes" +
           (err.empty() ? L"" : L" (" + err + L")") + L"\r\n";
    if (status != 200) return out;
    Release r;
    if (!parseRelease(body, r)) return out + L"record     could not be read\r\n";
    out += L"latest     " + (r.tag.empty() ? std::wstring(L"(none to offer)") : r.tag + L" = " + r.ver.str()) +
           (r.ver.ok() && r.ver > S.current ? L", newer than this copy" : L", not newer than this copy") + L"\r\n";
    out += L"published  " + r.published + L"\r\npage       " + r.page + L"\r\nexe        " +
           (r.exeUrl.empty() ? std::wstring(L"none") : r.exeUrl + L" (" + std::to_wstring(r.exeSize) + L" bytes)") +
           L"\r\nchecksum   " + (r.sumUrl.empty() ? std::wstring(L"none: a copy would refuse to install this release") : r.sumUrl) +
           (r.insecure ? L"\r\nwarning    a file was offered at an address that is not HTTPS" : L"") + L"\r\n";
    std::wstring why;
    out += canReplace(why) ? L"this copy  could replace itself\r\n" : L"this copy  could not replace itself: " + why + L"\r\n";
    return out;
}

}   // namespace update
