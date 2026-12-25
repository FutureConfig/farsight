// Host model + connections for the viewer. Each machine has one worker thread:
// "this PC" samples in-process; remote machines run the agent over ssh.exe and
// stream frames back through its stdout. Included once, by app.cpp.
#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cwctype>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "collector.h"
#include "proto.h"
#include "usage.h"

constexpr uint64_t CAP = 8192;   // samples of history kept per series (power of two)
constexpr int AGENT_RESOURCE_ID = 101;

inline double nowSec() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return static_cast<double>(q.QuadPart) / static_cast<double>(f.QuadPart);
}

inline std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

inline std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

// Connection log, enabled by setting FARSIGHT_LOG=<file>. Handy when a machine
// refuses to connect: it records each ssh/scp attempt and how it ended.
inline void logf(const wchar_t* fmt, ...) {
    static std::mutex mu;
    static HANDLE file = [] {
        wchar_t path[MAX_PATH];
        DWORD n = GetEnvironmentVariableW(L"FARSIGHT_LOG", path, MAX_PATH);
        if (!n || n >= MAX_PATH) return INVALID_HANDLE_VALUE;
        return CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
    }();
    if (file == INVALID_HANDLE_VALUE) return;
    wchar_t msg[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(msg, _TRUNCATE, fmt, ap);
    va_end(ap);
    wchar_t line[1100];
    swprintf_s(line, L"%9.3f  %s\r\n", nowSec(), msg);
    std::string out = narrow(line);
    std::lock_guard<std::mutex> lk(mu);
    DWORD wr = 0;
    WriteFile(file, out.data(), static_cast<DWORD>(out.size()), &wr, nullptr);
}

struct Series {
    std::vector<float> v;
    Series() : v(CAP, 0.f) {}
    float& at(uint64_t i) { return v[i & (CAP - 1)]; }
    float at(uint64_t i) const { return v[i & (CAP - 1)]; }
};

enum class HostState { Connecting, Deploying, Online, Offline };

// A GPU exposes a dozen or more engines, several of them doing the same kind
// of work (four "Copy" nodes, two encoders...). For the graph they are folded
// into these kinds; each kind's value is its busiest engine, the same rule
// Task Manager uses for the adapter as a whole.
enum GpuWork : uint8_t { GW_3D, GW_COMPUTE, GW_DECODE, GW_ENCODE, GW_VIDEO, GW_COPY, GW_OTHER, GW_COUNT };

inline GpuWork gpuWorkOf(std::wstring name) {
    CharLowerBuffW(name.data(), static_cast<DWORD>(name.size()));
    auto has = [&](const wchar_t* s) { return name.find(s) != std::wstring::npos; };
    if (has(L"decode") || has(L"jpeg")) return GW_DECODE;
    if (has(L"encode")) return GW_ENCODE;
    if (has(L"video") || has(L"codec")) return GW_VIDEO;
    if (has(L"compute") || has(L"cuda") || has(L"ofa")) return GW_COMPUTE;
    if (has(L"3d")) return GW_3D;
    if (has(L"copy")) return GW_COPY;
    return GW_OTHER;
}

struct GpuDesc {
    std::wstring name;
    uint64_t dedicatedTotal = 0, sharedTotal = 0;
    std::vector<std::wstring> engines;
    std::vector<uint8_t> engineWork;   // GpuWork per engine
};

struct DiskDesc {
    int number = 0;        // as in \\.\PhysicalDriveN
    int controller = -1;   // place in Host::controllers, -1 when it is not known
    std::wstring name;     // "Disk 0 · Samsung 990 PRO (C:)"
    // Averaged over the last second or so, to be read and ranked by.
    float active = 0;             // percent of the time it had work
    float ms = -1;                // how long a transfer takes, <0 = none to measure
};

struct ControllerDesc {
    std::wstring name, where, link;   // see proto::ControllerInfo
    float linkBps = 0;
};

struct ProcRow {
    uint32_t pid = 0, threads = 0, handles = 0;
    float cpu = 0, gpu = 0, io = 0, net = 0, faults = 0;
    uint64_t mem = 0, gpuMem = 0;
    std::wstring name, lower;
    std::wstring hosts;   // for a process that hosts services: the first one's name, "+2" when there are more
};

// Who a process is. The machine says it once, when it first sees the process.
struct ProcInfo {
    uint32_t parent = 0;
    uint64_t started = 0;   // Unix seconds, by that machine's clock
    std::wstring user, command;
    std::vector<std::pair<std::wstring, std::wstring>> services;   // name, display name
};

// A TCP connection, or a port something is listening on.
struct ConnRow {
    proto::Conn c;
    std::wstring proc, local, remote;   // the owner's name, and both ends as text ("address:port")
    std::wstring service;               // what the port is usually for ("https"), when it is a well-known one
};

// What a port number usually means: the remote one for a connection, the
// local one for a listener. Only the ones an administrator meets every day.
inline const wchar_t* portName(uint16_t port, bool udp) {
    switch (port) {
        case 20: case 21: return L"ftp";
        case 22: return L"ssh";
        case 23: return L"telnet";
        case 25: case 465: case 587: return L"smtp";
        case 53: return L"dns";
        case 67: case 68: return L"dhcp";
        case 80: return L"http";
        case 88: return L"kerberos";
        case 110: case 995: return L"pop3";
        case 123: return L"ntp";
        case 135: return L"rpc";
        case 137: case 138: case 139: return L"netbios";
        case 143: case 993: return L"imap";
        case 161: case 162: return L"snmp";
        case 389: case 636: return L"ldap";
        case 443: return udp ? L"quic" : L"https";
        case 445: return L"smb";
        case 500: case 4500: return L"ipsec";
        case 514: return L"syslog";
        case 1433: return L"sql server";
        case 1900: return L"ssdp";
        case 2049: return L"nfs";
        case 3306: return L"mysql";
        case 3389: return L"rdp";
        case 3702: return L"ws-discovery";
        case 5353: return L"mdns";
        case 5355: return L"llmnr";
        case 5357: case 5358: return L"wsd";
        case 5432: return L"postgres";
        case 5985: case 5986: return L"winrm";
        case 6379: return L"redis";
        case 8080: case 8443: return L"http alt";
        case 27017: return L"mongodb";
        default: return nullptr;
    }
}

// An address as people write it. IPv6 gets its longest run of zeros folded to "::".
inline std::wstring addrText(const uint8_t* a, bool v6) {
    wchar_t buf[64];
    if (!v6) {
        swprintf_s(buf, L"%u.%u.%u.%u", a[0], a[1], a[2], a[3]);
        return buf;
    }
    uint16_t w[8];
    for (int i = 0; i < 8; i++) w[i] = static_cast<uint16_t>((a[2 * i] << 8) | a[2 * i + 1]);
    // An IPv4 address carried inside IPv6 reads better as IPv4.
    if (!w[0] && !w[1] && !w[2] && !w[3] && !w[4] && w[5] == 0xFFFF) {
        swprintf_s(buf, L"%u.%u.%u.%u", a[12], a[13], a[14], a[15]);
        return buf;
    }
    int best = -1, bestLen = 1;
    for (int i = 0; i < 8;) {
        int j = i;
        while (j < 8 && !w[j]) j++;
        if (j - i > bestLen) { best = i; bestLen = j - i; }
        i = j > i ? j : i + 1;
    }
    std::wstring s;
    for (int i = 0; i < 8; i++) {
        if (i == best) {
            s += L"::";
            i += bestLen - 1;
            continue;
        }
        if (!s.empty() && s.back() != L':') s += L':';
        swprintf_s(buf, L"%x", w[i]);
        s += buf;
    }
    return s;
}

inline bool addrIsAny(const uint8_t* a, bool v6) {
    for (int i = 0; i < (v6 ? 16 : 4); i++)
        if (a[i]) return false;
    return true;
}

inline std::wstring endText(const uint8_t* a, bool v6, uint16_t port, bool listening) {
    std::wstring s;
    if (addrIsAny(a, v6)) s = listening ? (v6 ? L"any (v6)" : L"any") : (v6 ? L"::" : L"0.0.0.0");
    else s = addrText(a, v6);
    const bool bracket = v6 && s.find(L':') != std::wstring::npos;
    return (bracket ? L"[" + s + L"]" : s) + L":" + std::to_wstring(port);
}

// A file a disk is working on; or, without a path, what a process moved besides
// the files that are listed. Rows linger for a few seconds after the last
// transfer so the list can be read instead of flickering.
struct FileRow {
    // Its part of the work of one disk. A file on a striped or mirrored volume is on several.
    struct On {
        int disk = -1;               // physical drive number, -1 when it is not known
        uint32_t more = 0;           // without a path: how many files
        float read = 0, write = 0;   // bytes/sec in the latest second
        float busy = 0;              // what they took of the disk's time (proto::FileIo::busy)
        float score = 0;             // the same lately, for ordering
        double seen = 0;
    };
    uint32_t pid = 0;
    bool rest = false;                    // without a path: further files, not transfers that belong to none
    std::wstring path, file, dir, proc;   // the path, its last part, the rest, and the process name
    float read = 0, write = 0;            // bytes/sec in the latest second, on all its disks together
    float score = 0;                      // recent activity, for ordering
    double seen = 0;
    std::vector<On> on;   // by disk number
};

struct VolRow {
    std::wstring name;
    uint64_t total = 0, free = 0;
};

inline std::mutex g_mu;                              // guards g_hosts, and all Host data below "guarded"
inline std::atomic<int> g_intervalMs{100};
inline bool g_demo = false;   // --demo: invented machines, nothing saved
inline HANDLE g_job = nullptr;
inline std::mutex g_spawnMu;
inline std::wstring g_agentPath, g_agentName, g_agentDir;

// How a remote machine is reached. Auto tries SSH, then WinRM.
enum class Transport { Auto, Ssh, WinRm };

struct Host {
    int id = 0;
    std::wstring target;   // host or user@host; empty for the local machine
    bool local = false;
    std::atomic<Transport> pref{Transport::Auto};     // what the user asked for
    int port = 0;          // 0 = the usual port. A given port is for SSH, or for WinRM when pinned to WinRM.
    std::atomic<Transport> active{Transport::Auto};   // what the live session uses (Auto = none yet)

    // ---- guarded by g_mu -------------------------------------------------
    HostState state = HostState::Connecting;
    std::wstring status = L"Connecting";
    bool haveHello = false;
    std::wstring name, os, cpuName;
    uint32_t logical = 0, cores = 0;
    uint64_t ramTotal = 0;
    std::vector<GpuDesc> gpus;
    std::vector<DiskDesc> disks;   // in the order of proto::Fast::disks
    std::vector<ControllerDesc> controllers;
    uint64_t helloSeq = 0;         // goes up each time the machine says what it is made of

    uint64_t epoch = 1;   // bumped whenever the series layout is rebuilt
    uint64_t n = 0;       // samples appended so far
    std::vector<double> t = std::vector<double>(CAP, 0.0);   // viewer-clock seconds
    Series cpu, cpuKernel, mem, netRx, netTx, diskR, diskW;
    Series memWithStandby;   // in use plus the standby cache, so the cache can be drawn as a band above "in use"
    std::vector<Series> gpuUtil, gpuMem, gpuTemp;
    std::vector<Series> gpuWork;     // [gpu * GW_COUNT + kind], percent
    std::vector<uint8_t> coreHist;   // CAP columns x logical rows, 0..255
    proto::Fast last;

    std::vector<ProcRow> procs;
    std::unordered_map<uint32_t, ProcInfo> procInfo;   // for the processes in procs that have been described
    float hardFaults = 0;         // per second, the whole machine
    uint64_t agentClock = 0;      // Unix seconds on that machine when procs was read
    std::vector<ConnRow> conns;   // connections and listening ports, in the order the machine lists them
    bool haveConns = false, connRates = false;
    uint32_t connDropped = 0;
    uint64_t connSeq = 0;
    std::vector<VolRow> vols;
    std::vector<FileRow> files;   // busiest first
    uint8_t ioTrace = 2;          // proto::Slow::ioTrace
    // What physical memory is doing (proto::Slow), and the last request to empty the standby list.
    bool memLists = false, canPurge = false;
    uint64_t memStandby = 0, memModified = 0, memFree = 0;
    std::atomic<double> purgeAt{-1e9};   // when it was asked for
    uint64_t purgeFrom = 0;              // standby size at that moment
    uint64_t purgeFreed = 0;             // the most it has been seen to shrink by since
    bool purgeTold = true;               // usage statistics know how it went
    // Processes ended from here, each followed until the machine no longer lists it.
    struct Ending { uint32_t pid; double at; uint64_t seq; usage::View from; int sortedBy; };
    std::vector<Ending> endings;
    // Hardware health (proto::Health): worded by the machine itself, grouped here for display.
    struct HealthRow {
        uint8_t group = 0, index = proto::HEALTH_ALL, level = 0;
        std::wstring label, value, note;
        std::wstring detail;   // shown on hover; see proto::HealthItem
    };
    std::vector<HealthRow> health;       // in group order
    int healthFlags = 0;                 // how many are not fine
    int healthWorst = 0;                 // the highest level among them
    std::wstring netLink;                // the busiest adapter's link, for the network panel's header
    uint64_t healthSeq = 0;
    uint64_t procSeq = 0;
    uint64_t uptimeMs = 0;
    uint32_t nproc = 0, nthreads = 0, nhandles = 0;

    double clockOffset = 0;
    bool haveOffset = false;
    double interval = 0.1;   // smoothed sample spacing, seconds
    double lastArrival = 0;

    // ---- connection ------------------------------------------------------
    std::thread th, slowTh;
    std::atomic<bool> quit{false};
    HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::mutex connMu;
    HANDLE hProcess = nullptr, hStdin = nullptr;   // guarded by connMu
    int sentInterval = 0;

    // How connecting goes, for the usage statistics: reasons from a fixed list,
    // never ssh's own words, which name the machine. The connection thread's, but for asked.
    struct Tried {
        usage::Why ssh = usage::Why::NotTried, winrm = usage::Why::NotTried;
        bool operator==(const Tried&) const = default;
    };
    Tried tried, before, told;       // this round, the last one that failed, and the last one reported
    bool addedNow = false;           // added while Farsight was running, and has not answered yet
    double addedAt = 0;
    int failedRounds = 0;
    std::atomic<bool> asked{false};  // Reconnect was chosen, so the end of a session is no surprise

    ~Host() { CloseHandle(wake); }

    void answered(bool overWinRm) {
        if (addedNow)
            usage::firstConnection(overWinRm, tried.ssh == usage::Why::NotTried ? before.ssh : tried.ssh, before.winrm, failedRounds,
                                   (nowSec() - addedAt) / 60);
        addedNow = asked = false;
    }
    void roundFailed() {
        failedRounds++;
        before = std::exchange(tried, {});
        if (!(before == told) && usage::connectFailed(addedNow, before.ssh, before.winrm)) told = before;
    }
    void sessionLost() {
        if (!asked.exchange(false)) usage::connectionLost();
        tried = {};
    }

    uint64_t first() const { return n > CAP ? n - CAP : 0; }
    double timeAt(uint64_t i) const { return t[i & (CAP - 1)]; }

    void setState(HostState s, const std::wstring& text) {
        std::lock_guard<std::mutex> lk(g_mu);
        state = s;
        status = text;
    }

    void onHello(const proto::Hello& h) {
        std::lock_guard<std::mutex> lk(g_mu);
        bool sameShape = haveHello && logical == h.logical && gpus.size() == h.gpus.size();
        name = widen(h.host);
        os = widen(h.os);
        cpuName = widen(h.cpu);
        logical = h.logical;
        cores = h.cores;
        ramTotal = h.ramTotal;
        gpus.clear();
        for (auto& g : h.gpus) {
            GpuDesc d;
            d.name = widen(g.name);
            d.dedicatedTotal = g.dedicatedTotal;
            d.sharedTotal = g.sharedTotal;
            for (auto& e : g.engines) {
                d.engines.push_back(widen(e));
                d.engineWork.push_back(gpuWorkOf(d.engines.back()));
            }
            gpus.push_back(std::move(d));
        }
        disks.clear();
        for (auto& k : h.disks) {
            DiskDesc d;
            d.number = k.number;
            d.controller = k.controller >= 0 && k.controller < static_cast<int>(h.controllers.size()) ? k.controller : -1;
            d.name = widen(k.name);
            disks.push_back(std::move(d));
        }
        controllers.clear();
        for (auto& c : h.controllers) controllers.push_back({widen(c.name), widen(c.where), widen(c.link), c.linkBps});
        helloSeq++;
        if (!sameShape) {
            epoch++;
            n = 0;
            gpuUtil.assign(gpus.size(), Series());
            gpuMem.assign(gpus.size(), Series());
            gpuTemp.assign(gpus.size(), Series());
            gpuWork.assign(gpus.size() * GW_COUNT, Series());
            coreHist.assign(CAP * std::max<uint32_t>(1, logical), 0);
        }
        haveHello = true;
        haveOffset = false;
        state = HostState::Online;
        status = L"Online";
    }

    void onFast(proto::Fast&& f, double arrival) {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!haveHello) return;
        double agentT = f.tUs * 1e-6;
        double cand = arrival - agentT;
        if (!haveOffset) {
            clockOffset = cand;
            haveOffset = true;
        } else if (cand < clockOffset) {
            clockOffset = cand;                         // a faster delivery: tighter bound
        } else {
            clockOffset += (cand - clockOffset) * 0.002;   // follow slow clock drift
        }
        double ts = agentT + clockOffset;
        if (n > 0) {
            double prev = timeAt(n - 1);
            double dt = ts - prev;
            if (dt > 0 && dt < 5.0) interval += (dt - interval) * 0.1;
            if (ts <= prev) ts = prev + 1e-4;
        }
        uint64_t i = n;
        t[i & (CAP - 1)] = ts;
        cpu.at(i) = f.cpu;
        cpuKernel.at(i) = f.cpuKernel;
        mem.at(i) = f.memTotal ? float(double(f.memTotal - f.memAvail) / double(f.memTotal) * 100.0) : 0.f;
        // The standby figure comes with the slower readings, so it steps about once a second.
        memWithStandby.at(i) = memLists && f.memTotal
                                   ? std::min(100.f, mem.at(i) + float(double(memStandby) / double(f.memTotal) * 100.0))
                                   : mem.at(i);
        netRx.at(i) = f.netRx;
        netTx.at(i) = f.netTx;
        float r = 0, w = 0;
        for (auto& d : f.disks) { r += d.readBps; w += d.writeBps; }
        diskR.at(i) = r;
        diskW.at(i) = w;
        const float ease = 1.f - expf(-static_cast<float>(std::clamp(n > 0 ? ts - timeAt(n - 1) : 5.0, 0.0, 5.0)));
        for (size_t k = 0; k < disks.size() && k < f.disks.size(); k++) {
            disks[k].active += (f.disks[k].active - disks[k].active) * ease;
            disks[k].ms = f.disks[k].responseMs;   // an average already
        }
        for (size_t g = 0; g < gpuUtil.size() && g < f.gpus.size(); g++) {
            gpuUtil[g].at(i) = f.gpus[g].util;
            uint64_t tot = gpus[g].dedicatedTotal;
            gpuMem[g].at(i) = tot ? float(std::min(1.0, double(f.gpus[g].dedicatedUsed) / double(tot)) * 100.0) : 0.f;
            gpuTemp[g].at(i) = f.gpus[g].temp;
            float work[GW_COUNT] = {};
            const auto& kinds = gpus[g].engineWork;
            for (size_t e = 0; e < f.gpus[g].engines.size() && e < kinds.size(); e++)
                work[kinds[e]] = std::max(work[kinds[e]], f.gpus[g].engines[e]);
            if (gpuWork.size() == gpus.size() * GW_COUNT)
                for (int k = 0; k < GW_COUNT; k++) gpuWork[g * GW_COUNT + k].at(i) = work[k];
        }
        if (logical && coreHist.size() == CAP * logical) {
            uint8_t* col = &coreHist[(i & (CAP - 1)) * logical];
            for (uint32_t c = 0; c < logical; c++) {
                float v = c < f.cores.size() ? f.cores[c] : 0.f;
                col[c] = static_cast<uint8_t>(std::clamp(v * 2.55f + 0.5f, 0.f, 255.f));
            }
        }
        last = std::move(f);
        lastArrival = arrival;
        n++;
        if (state != HostState::Online) { state = HostState::Online; status = L"Online"; }
    }

    void onSlow(const proto::Slow& s) {
        std::vector<ProcRow> rows;
        std::vector<std::pair<uint32_t, ProcInfo>> told;
        rows.reserve(s.procs.size());
        for (auto& p : s.procs) {
            ProcRow r;
            r.pid = p.pid; r.threads = p.threads; r.cpu = p.cpu; r.gpu = p.gpu; r.io = p.ioBps; r.net = p.netBps; r.mem = p.mem;
            r.gpuMem = p.gpuMem; r.faults = p.faults; r.handles = p.handles;
            r.name = widen(p.name);
            r.lower = r.name;
            CharLowerBuffW(r.lower.data(), static_cast<DWORD>(r.lower.size()));
            if (p.described) {
                ProcInfo info;
                info.parent = p.parent;
                info.started = p.started;
                info.user = widen(p.user);
                info.command = widen(p.command);
                for (size_t pos = 0; pos < p.services.size();) {
                    size_t e = p.services.find('\n', pos);
                    if (e == std::string::npos) e = p.services.size();
                    const std::string line = p.services.substr(pos, e - pos);
                    const size_t tab = line.find('\t');
                    if (!line.empty())
                        info.services.emplace_back(widen(line.substr(0, tab)),
                                                   tab == std::string::npos ? std::wstring() : widen(line.substr(tab + 1)));
                    pos = e + 1;
                }
                told.emplace_back(p.pid, std::move(info));
            }
            rows.push_back(std::move(r));
        }
        std::vector<VolRow> vr;
        for (auto& v : s.vols) vr.push_back(VolRow{widen(v.name), v.total, v.free});
        const double now = nowSec();
        std::lock_guard<std::mutex> lk(g_mu);
        for (FileRow& f : files) {
            f.read = f.write = 0;
            for (auto& o : f.on) o.read = o.write = o.busy = 0;
        }
        for (auto& f : s.files) {
            std::wstring path = widen(f.path);
            const bool rest = path.empty() && f.more;
            FileRow* row = nullptr;
            for (FileRow& k : files)
                if (k.pid == f.pid && k.rest == rest && k.path == path) { row = &k; break; }
            if (!row) {
                files.emplace_back();
                row = &files.back();
                row->pid = f.pid;
                row->rest = rest;
                size_t cut = path.find_last_of(L'\\');
                row->file = cut == std::wstring::npos ? path : path.substr(cut + 1);
                row->dir = cut == std::wstring::npos ? L"" : path.substr(0, cut);
                if (row->file.empty()) { row->file = path; row->dir.clear(); }   // a volume root
                row->path = std::move(path);
            }
            auto on = std::find_if(row->on.begin(), row->on.end(), [&](const FileRow::On& o) { return o.disk >= f.disk; });
            if (on == row->on.end() || on->disk != f.disk) {
                on = row->on.emplace(on);
                on->disk = f.disk;
            }
            // The same file can be reported through more than one handle.
            row->read += f.readBps;
            row->write += f.writeBps;
            on->read += f.readBps;
            on->write += f.writeBps;
            on->busy += f.busy;
            on->more = f.more;
            row->seen = on->seen = now;
            if (row->pid == proto::PID_SEVERAL) row->proc = L"several programs";
            if (row->proc.empty())
                for (auto& p : rows)
                    if (p.pid == f.pid) { row->proc = p.name; break; }
        }
        for (FileRow& f : files) {
            f.score = std::max(f.score * 0.75f, f.read + f.write);
            for (auto& o : f.on) o.score = std::max(o.score * 0.75f, o.busy + (o.read + o.write) * 1e-15f);   // by size if nothing timed them
            std::erase_if(f.on, [&](const FileRow::On& o) { return now - o.seen > 5.0; });
        }
        std::erase_if(files, [&](const FileRow& f) { return now - f.seen > 5.0; });
        std::stable_sort(files.begin(), files.end(), [](const FileRow& a, const FileRow& b) { return a.score > b.score; });
        ioTrace = s.ioTrace;
        if (s.memLists && !memLists && last.memTotal) {
            // The first breakdown of this session: the samples drawn before it arrived get its standby figure too.
            const float pct = float(double(s.memStandby) / double(last.memTotal) * 100.0);
            for (uint64_t i = first(); i < n; i++) memWithStandby.at(i) = std::min(100.f, mem.at(i) + pct);
        }
        memLists = s.memLists != 0;
        canPurge = s.canPurge != 0;
        memStandby = s.memStandby;
        memModified = s.memModified;
        memFree = s.memFree;
        if (memLists && now - purgeAt.load() < 20.0 && purgeFrom > memStandby)
            purgeFreed = std::max(purgeFreed, purgeFrom - memStandby);
        for (auto& t : told) procInfo[t.first] = std::move(t.second);
        // Forget the ones that have exited, and put each service host's label on its row.
        if (procInfo.size() > rows.size()) {
            std::unordered_map<uint32_t, bool> alive;
            for (auto& r : rows) alive[r.pid] = true;
            std::erase_if(procInfo, [&](const auto& kv) { return !alive.count(kv.first); });
        }
        for (auto& r : rows) {
            auto it = procInfo.find(r.pid);
            if (it == procInfo.end() || it->second.services.empty()) continue;
            r.hosts = it->second.services[0].first;
            if (it->second.services.size() > 1) r.hosts += L"  +" + std::to_wstring(it->second.services.size() - 1);
        }
        hardFaults = s.hardFaults;
        agentClock = s.clock;
        procs = std::move(rows);
        vols = std::move(vr);
        procSeq++;
        uptimeMs = s.uptimeMs;
        nproc = s.nproc;
        nthreads = s.nthreads;
        nhandles = s.nhandles;
    }

    void onNet(const proto::Net& s) {
        std::vector<ConnRow> rows;
        rows.reserve(s.conns.size());
        for (const proto::Conn& c : s.conns) {
            ConnRow r;
            r.c = c;
            const bool listening = c.state == proto::CS_LISTEN;
            r.local = endText(c.local, c.v6 != 0, c.localPort, listening);
            if (!listening) r.remote = endText(c.remote, c.v6 != 0, c.remotePort, false);
            // A connection is known by the port it went to; a listener by the port it serves.
            // (An incoming connection's remote port is a throwaway number: then the local one names it.)
            const wchar_t* what = portName(listening ? c.localPort : c.remotePort, c.udp != 0);
            if (!what && !listening) what = portName(c.localPort, c.udp != 0);
            if (what) r.service = what;
            rows.push_back(std::move(r));
        }
        std::lock_guard<std::mutex> lk(g_mu);
        std::unordered_map<uint32_t, const std::wstring*> names;
        for (auto& p : procs) names[p.pid] = &p.name;
        for (auto& r : rows) {
            auto it = names.find(r.c.pid);
            if (it != names.end()) r.proc = *it->second;
            else if (r.c.pid == 4) r.proc = L"System";
            else if (r.c.pid == 0) r.proc = L"System Idle";
        }
        conns = std::move(rows);
        haveConns = true;
        connRates = s.rates != 0;
        connDropped = s.dropped;
        connSeq++;
    }

    void onHealth(const proto::Health& s) {
        std::vector<HealthRow> rows;
        std::wstring link;
        int flags = 0, worst = 0;
        for (auto& i : s.items) {
            HealthRow r;
            r.group = i.group < proto::HG_COUNT ? i.group : static_cast<uint8_t>(proto::HG_SYSTEM);
            r.index = i.index;
            r.level = std::min<uint8_t>(i.level, proto::HL_BAD);
            r.label = widen(i.label); r.value = widen(i.value); r.note = widen(i.note); r.detail = widen(i.detail);
            if (i.headline && link.empty()) link = r.value;
            if (r.level) { flags++; worst = std::max<int>(worst, r.level); }
            rows.push_back(std::move(r));
        }
        // The order they are read in: what you would check first comes first.
        static const int order[proto::HG_COUNT] = {6, 0, 1, 2, 3, 4, 5};   // by HealthGroup: USB, then system last
        std::stable_sort(rows.begin(), rows.end(), [](const HealthRow& a, const HealthRow& b) {
            return order[a.group] != order[b.group] ? order[a.group] < order[b.group]
                   : (a.group == proto::HG_GPU && a.index != b.index) ? a.index < b.index : false;
        });
        std::lock_guard<std::mutex> lk(g_mu);
        health = std::move(rows);
        healthFlags = flags;
        healthWorst = worst;
        netLink = std::move(link);
        healthSeq++;
    }

    // Send a command line to the remote agent ("kill 123", "rate 50").
    void send(const std::string& line) {
        std::lock_guard<std::mutex> lk(connMu);
        if (!hStdin) return;
        std::string s = line + "\n";
        DWORD wr = 0;
        WriteFile(hStdin, s.data(), static_cast<DWORD>(s.size()), &wr, nullptr);
    }

    // Machine name without any "user@" part (what WinRM connects to).
    std::wstring computer() const {
        size_t at = target.rfind(L'@');
        return at == std::wstring::npos ? target : target.substr(at + 1);
    }

    std::wstring sshPort(const wchar_t* flag) const {   // " -p 2222" for ssh, " -P 2222" for scp
        if (!port || pref.load() == Transport::WinRm) return {};
        return std::wstring(L" ") + flag + L" " + std::to_wstring(port);
    }
    int winrmPort() const { return pref.load() == Transport::WinRm ? port : 0; }

    void kill(uint32_t pid);   // defined after the transports
    void purgeStandby();
    // Has the standby list shrunk by enough since then for that to be the reason?
    bool purgeWorked() const { return purgeFreed >= std::max<uint64_t>(purgeFrom / 4, 16ull << 20); }

    void reconnect() {
        asked = true;
        {
            std::lock_guard<std::mutex> lk(connMu);
            if (hProcess) TerminateProcess(hProcess, 1);
        }
        SetEvent(wake);
    }

    void stop() {
        quit = true;
        reconnect();
        if (th.joinable()) th.join();
        if (slowTh.joinable()) slowTh.join();
    }
};
inline std::vector<std::unique_ptr<Host>> g_hosts;   // guarded by g_mu

// ------------------------------------------------------------ processes ----
struct Child {
    HANDLE proc = nullptr, in = nullptr, out = nullptr, err = nullptr;
};

inline bool spawn(std::wstring cmd, Child& c, const wchar_t* cwd) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE inR = nullptr, inW = nullptr, outR = nullptr, outW = nullptr, errR = nullptr, errW = nullptr;
    // One spawn at a time, so a child only ever inherits its own pipe ends.
    std::lock_guard<std::mutex> lk(g_spawnMu);
    if (!CreatePipe(&inR, &inW, &sa, 0)) return false;
    if (!CreatePipe(&outR, &outW, &sa, 1 << 16)) { CloseHandle(inR); CloseHandle(inW); return false; }
    if (!CreatePipe(&errR, &errW, &sa, 1 << 16)) {
        CloseHandle(inR); CloseHandle(inW); CloseHandle(outR); CloseHandle(outW);
        return false;
    }
    SetHandleInformation(inW, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(errR, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = inR;
    si.hStdOutput = outW;
    si.hStdError = errW;
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, cwd, &si, &pi);
    CloseHandle(inR);
    CloseHandle(outW);
    CloseHandle(errW);
    if (!ok) {
        CloseHandle(inW); CloseHandle(outR); CloseHandle(errR);
        return false;
    }
    if (g_job) AssignProcessToJobObject(g_job, pi.hProcess);
    CloseHandle(pi.hThread);
    c.proc = pi.hProcess;
    c.in = inW;
    c.out = outR;
    c.err = errR;
    return true;
}

inline bool readExact(HANDLE h, void* buf, size_t n) {
    uint8_t* p = static_cast<uint8_t*>(buf);
    while (n) {
        DWORD got = 0;
        if (!ReadFile(h, p, static_cast<DWORD>(std::min<size_t>(n, 1 << 20)), &got, nullptr) || got == 0) return false;
        p += got;
        n -= got;
    }
    return true;
}

// Last meaningful line the child wrote to stderr (ssh's own explanation).
inline std::wstring drainErr(HANDLE h) {
    std::string all;
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr) || avail == 0) break;
        char buf[2048];
        DWORD got = 0;
        if (!ReadFile(h, buf, std::min<DWORD>(avail, sizeof(buf)), &got, nullptr) || got == 0) break;
        all.append(buf, got);
        if (all.size() > 16384) break;
    }
    std::string best;
    size_t pos = 0;
    while (pos < all.size()) {
        size_t e = all.find('\n', pos);
        if (e == std::string::npos) e = all.size();
        std::string line = all.substr(pos, e - pos);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty() && line.rfind("**", 0) != 0) best = line;
        pos = e + 1;
    }
    if (best.size() > 120) best.resize(120);
    return widen(best);
}

inline const wchar_t* kSshOpts =
    L"-o BatchMode=yes -o ConnectTimeout=6 -o ServerAliveInterval=3 -o ServerAliveCountMax=2 "
    L"-o StrictHostKeyChecking=accept-new -o LogLevel=ERROR";

enum class SessionEnd { WasOnline, SshFailed, AgentMissing, WinRmFailed, Restart, Quit };

// Which of the usual reasons a line from ssh comes down to.
inline usage::Why sshWhy(const std::wstring& err) {
    using usage::Why;
    auto has = [&](const wchar_t* s) { return err.find(s) != std::wstring::npos; };
    if (has(L"Could not start ssh.exe")) return Why::NoSshHere;
    if (has(L"Could not resolve hostname")) return Why::NameNotFound;
    if (has(L"timed out")) return Why::TimedOut;
    if (has(L"Connection refused")) return Why::Refused;
    if (has(L"unreachable") || has(L"No route to host")) return Why::Unreachable;
    if (has(L"Permission denied") || has(L"authentication failures")) return Why::KeyNotAccepted;
    if (has(L"Host key verification failed") || has(L"IDENTIFICATION HAS CHANGED")) return Why::HostKeyChanged;
    if (has(L"Connection closed") || has(L"Connection reset") || has(L"closed by remote host")) return Why::Dropped;
    return Why::Other;
}

inline SessionEnd runSession(Host* h, std::wstring& err) {
    int interval = g_intervalMs.load();
    std::wstring cmd = std::wstring(L"ssh.exe -T ") + kSshOpts + h->sshPort(L"-p") + L" -- " + h->target +
                       L" \".\\AppData\\Local\\Temp\\" + g_agentName + L" --agent " + std::to_wstring(interval) + L"\"";
    Child c;
    logf(L"[%s] %s", h->target.c_str(), cmd.c_str());
    if (!spawn(cmd, c, nullptr)) {
        err = L"Could not start ssh.exe (is the OpenSSH client installed?)";
        return SessionEnd::SshFailed;
    }
    {
        std::lock_guard<std::mutex> lk(h->connMu);
        h->hProcess = c.proc;
        h->hStdin = c.in;
        h->sentInterval = interval;
    }

    bool gotHello = false, versionBad = false;
    std::vector<uint8_t> payload;
    for (;;) {
        proto::FrameHdr hdr{};
        if (!gotHello) {
            // Tolerate anything a login shell prints before the agent starts:
            // slide forward until the frame magic lines up.
            uint32_t win = 0;
            size_t scanned = 0;
            bool found = false;
            for (;;) {
                uint8_t b;
                if (!readExact(c.out, &b, 1)) break;
                win = (win >> 8) | (uint32_t(b) << 24);
                if (++scanned >= 4 && win == proto::MAGIC) { found = true; break; }
                if (scanned > (1 << 16)) break;
            }
            if (!found) break;
            hdr.magic = proto::MAGIC;
            if (!readExact(c.out, reinterpret_cast<uint8_t*>(&hdr) + 4, sizeof(hdr) - 4)) break;
        } else if (!readExact(c.out, &hdr, sizeof(hdr))) {
            break;
        }
        if (hdr.magic != proto::MAGIC || hdr.len > proto::MAX_PAYLOAD) break;
        if (hdr.version != proto::VERSION) { versionBad = true; break; }
        payload.resize(hdr.len);
        if (hdr.len && !readExact(c.out, payload.data(), hdr.len)) break;
        double arrival = nowSec();
        proto::Reader r(payload.data(), payload.size());
        if (hdr.type == proto::F_HELLO) {
            proto::Hello hello;
            if (!proto::decode(r, hello)) break;
            logf(L"[%s] hello from %s", h->target.c_str(), widen(hello.host).c_str());
            h->active = Transport::Ssh;
            h->onHello(hello);
            h->answered(false);
            gotHello = true;
        } else if (hdr.type == proto::F_FAST) {
            proto::Fast f;
            if (!proto::decode(r, f)) break;
            h->onFast(std::move(f), arrival);
            int want = g_intervalMs.load();
            if (want != h->sentInterval) {
                h->send("rate " + std::to_string(want));
                h->sentInterval = want;
            }
        } else if (hdr.type == proto::F_SLOW) {
            proto::Slow s;
            if (!proto::decode(r, s)) break;
            h->onSlow(s);
        } else if (hdr.type == proto::F_HEALTH) {
            proto::Health s;
            if (!proto::decode(r, s)) break;
            h->onHealth(s);
        } else if (hdr.type == proto::F_NET) {
            proto::Net s;
            if (!proto::decode(r, s)) break;
            h->onNet(s);
        }
    }

    {
        std::lock_guard<std::mutex> lk(h->connMu);
        h->hProcess = nullptr;
        h->hStdin = nullptr;
    }
    CloseHandle(c.in);   // EOF on the agent's stdin makes it exit
    if (WaitForSingleObject(c.proc, 1500) != WAIT_OBJECT_0) {
        TerminateProcess(c.proc, 1);
        WaitForSingleObject(c.proc, 2000);
    }
    DWORD code = 0;
    GetExitCodeProcess(c.proc, &code);
    err = drainErr(c.err);
    CloseHandle(c.out);
    CloseHandle(c.err);
    CloseHandle(c.proc);

    logf(L"[%s] session ended: hello=%d versionBad=%d exit=%lu stderr=%s", h->target.c_str(), gotHello ? 1 : 0,
         versionBad ? 1 : 0, code, err.c_str());
    if (h->quit) return SessionEnd::Quit;
    if (gotHello && !versionBad) return SessionEnd::WasOnline;
    if (versionBad) return SessionEnd::AgentMissing;
    return code == 255 ? SessionEnd::SshFailed : SessionEnd::AgentMissing;
}

// Run one short command over ssh/scp and wait for it.
inline DWORD runTool(Host* h, const std::wstring& cmd, const wchar_t* cwd, DWORD timeoutMs, std::wstring& err) {
    Child c;
    logf(L"[%s] %s", h->target.c_str(), cmd.c_str());
    if (!spawn(cmd, c, cwd)) {
        err = L"Could not start " + cmd.substr(0, cmd.find(L' '));
        return ~0u;
    }
    {
        std::lock_guard<std::mutex> lk(h->connMu);
        h->hProcess = c.proc;
    }
    CloseHandle(c.in);
    if (WaitForSingleObject(c.proc, timeoutMs) != WAIT_OBJECT_0) TerminateProcess(c.proc, 1);
    WaitForSingleObject(c.proc, 2000);
    {
        std::lock_guard<std::mutex> lk(h->connMu);
        h->hProcess = nullptr;
    }
    DWORD code = 1;
    GetExitCodeProcess(c.proc, &code);
    err = drainErr(c.err);
    CloseHandle(c.out);
    CloseHandle(c.err);
    CloseHandle(c.proc);
    logf(L"[%s] exit=%lu stderr=%s", h->target.c_str(), code, err.c_str());
    return code;
}

inline bool deployAgent(Host* h, std::wstring& err) {
    // Agents from older builds would otherwise pile up in the remote %TEMP%.
    // (cmd syntax; if the remote default shell is something else this simply fails.)
    std::wstring ignored;
    runTool(h, std::wstring(L"ssh.exe -T ") + kSshOpts + h->sshPort(L"-p") + L" -- " + h->target +
                   L" \"del /q AppData\\Local\\Temp\\farsight-agent-*.exe\"",
            nullptr, 15000, ignored);
    if (h->quit) return false;
    std::wstring cmd = std::wstring(L"scp.exe -q ") + kSshOpts + h->sshPort(L"-P") + L" -- " + g_agentName + L" " + h->target +
                       L":AppData/Local/Temp/" + g_agentName;
    return runTool(h, cmd, g_agentDir.c_str(), 60000, err) == 0;
}

// ------------------------------------------------------------------ WinRM ----
// Fallback for machines without an SSH server. PowerShell remoting does the
// work: a hidden powershell.exe opens a session, copies the agent if needed and
// runs it with --agent-text. A remoting pipeline carries text, not bytes, so
// the agent writes one base64 line per frame and this side decodes them.
// Lines beginning "!FS " are status/errors from the script itself.

inline std::wstring appDir() {
    // FARSIGHT_DATA=<folder> keeps the machine list, settings and sign-ins
    // somewhere else (portable use, or a test run beside a live copy).
    wchar_t over[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"FARSIGHT_DATA", over, MAX_PATH);
    if (n && n < MAX_PATH) {
        CreateDirectoryW(over, nullptr);
        return std::wstring(over) + L"\\";
    }
    PWSTR p = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &p))) {
        dir = p;
        CoTaskMemFree(p);
    }
    dir += L"\\Farsight";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\";
}

// Saved WinRM sign-in for a machine: line 1 the user name, line 2 the password
// protected with DPAPI for this Windows account (the same format PowerShell's
// ConvertFrom-SecureString produces, so the script can load it directly).
inline std::wstring credFile(const std::wstring& computer) {
    std::wstring safe;
    for (wchar_t ch : computer) safe += (iswalnum(ch) || ch == L'.' || ch == L'-' || ch == L'_') ? ch : L'_';
    return appDir() + L"signin-" + safe + L".txt";
}

inline std::wstring psQuote(const std::wstring& s) {
    std::wstring o = L"'";
    for (wchar_t ch : s) {
        if (ch == L'\'') o += L"''"; else o += ch;
    }
    return o + L"'";
}

inline std::wstring base64Wide(const std::wstring& s) {
    static const wchar_t tbl[] = L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const uint8_t* in = reinterpret_cast<const uint8_t*>(s.data());
    size_t n = s.size() * sizeof(wchar_t), i = 0;
    std::wstring out;
    out.reserve((n + 2) / 3 * 4);
    for (; i + 2 < n; i += 3) {
        uint32_t v = (in[i] << 16) | (in[i + 1] << 8) | in[i + 2];
        out += tbl[v >> 18]; out += tbl[(v >> 12) & 63]; out += tbl[(v >> 6) & 63]; out += tbl[v & 63];
    }
    if (i + 1 == n) {
        uint32_t v = in[i] << 16;
        out += tbl[v >> 18]; out += tbl[(v >> 12) & 63]; out += L"==";
    } else if (i + 2 == n) {
        uint32_t v = (in[i] << 16) | (in[i + 1] << 8);
        out += tbl[v >> 18]; out += tbl[(v >> 12) & 63]; out += tbl[(v >> 6) & 63]; out += L'=';
    }
    return out;
}

inline bool base64Decode(const char* s, size_t n, std::vector<uint8_t>& out) {
    out.clear();
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        else if (c == '=') break;
        else return false;
        acc = (acc << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>(acc >> bits));
        }
    }
    return true;
}

inline std::wstring psCommandLine(const std::wstring& script) {
    return L"powershell.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -OutputFormat Text "
           L"-EncodedCommand " + base64Wide(script);
}

// Script prelude shared by every WinRM action: open a session to the machine,
// with the saved sign-in if there is one, else as the current Windows user.
inline std::wstring winrmPrelude(const std::wstring& computer, int port = 0) {
    return std::wstring(
               L"$ErrorActionPreference='Stop';$ProgressPreference='SilentlyContinue';"
               L"function Fail($k,$m){[Console]::Out.WriteLine('!FS '+$k+' '+(([string]$m -replace '\\s+',' ').Trim()));exit 1};"
               L"$cn=") + psQuote(computer) + L";$cf=" + psQuote(credFile(computer)) +
           L";$cred=$null;"
           L"if(Test-Path -LiteralPath $cf){try{$l=@(Get-Content -LiteralPath $cf);"
           L"$cred=New-Object Management.Automation.PSCredential($l[0],(ConvertTo-SecureString $l[1]))}"
           L"catch{Fail 'cred' $_.Exception.Message}};"
           L"$pa=@{ComputerName=$cn;SessionOption=(New-PSSessionOption -OpenTimeout 8000)};"
           L"if($cred){$pa.Credential=$cred};" +
           (port ? L"$pa.Port=" + std::to_wstring(port) + L";" : std::wstring()) +
           L"try{$s=New-PSSession @pa}"
           L"catch{$m=$_.Exception.Message;$k='connect';"
           L"if($m -match 'Access is denied|Logon failure|user name or password|credentials'){$k='auth'}"
           L"if($m -match 'TrustedHosts'){$k='trust'};Fail $k $m};";
}

// The same reasons as words for the usage statistics.
inline usage::Why winrmWhy(const std::wstring& kind) {
    using usage::Why;
    return kind == L"trust" ? Why::NotTrusted : kind == L"auth" ? Why::AccessDenied : kind == L"cred" ? Why::SignInUnreadable
         : kind == L"connect" ? Why::CannotConnect : kind == L"copy" ? Why::CopyFailed
         : kind == L"run" || kind == L"ended" ? Why::AgentDidNotStart : Why::Other;
}

inline std::wstring winrmFriendly(const std::wstring& kind, const std::wstring& msg, const std::wstring& computer) {
    if (kind == L"trust")
        return L"WinRM: this PC does not trust " + computer + L" yet \x2013 right-click the machine, Trust for WinRM";
    if (kind == L"auth") return L"WinRM: access denied \x2013 right-click the machine and choose Sign in";
    if (kind == L"cred") return L"WinRM: the saved sign-in could not be read \x2013 sign in again";
    std::wstring m = msg;
    // PowerShell's connection errors lead with boilerplate; keep the part that says why.
    const std::wstring lead = L"failed with the following error message : ";
    size_t p = m.find(lead);
    if (p != std::wstring::npos) m = m.substr(p + lead.size());
    size_t dot = m.find(L". ");
    if (dot != std::wstring::npos && dot > 20) m.resize(dot + 1);
    if (m.size() > 150) m.resize(150);
    return L"WinRM: " + (m.empty() ? std::wstring(L"could not connect") : m);
}

// The whole remote session: open it, make sure the agent is there, run it and
// pass its output lines straight through.
inline std::wstring winrmSessionScript(const std::wstring& computer, int interval, int port = 0) {
    return winrmPrelude(computer, port) +
           L"$rp=Invoke-Command -Session $s -ScriptBlock{Join-Path $env:TEMP " + psQuote(g_agentName) + L"};"
           L"$have=Invoke-Command -Session $s -ScriptBlock{param($p)Test-Path -LiteralPath $p} -ArgumentList $rp;"
           L"if(-not $have){[Console]::Out.WriteLine('!FS state copying');"
           L"try{Invoke-Command -Session $s -ScriptBlock{Get-ChildItem (Join-Path $env:TEMP 'farsight-agent-*.exe') "
           L"-ErrorAction SilentlyContinue|Remove-Item -Force -ErrorAction SilentlyContinue};"
           L"Copy-Item -LiteralPath " + psQuote(g_agentPath) + L" -Destination $rp -ToSession $s -Force}"
           L"catch{Fail 'copy' $_.Exception.Message}};"
           L"try{Invoke-Command -Session $s -ScriptBlock{param($p,$ms)& $p --agent-text $ms} -ArgumentList $rp," +
           std::to_wstring(interval) + L"|ForEach-Object{[Console]::Out.WriteLine($_)}}"
           L"catch{Fail 'run' $_.Exception.Message};"
           L"Fail 'ended' 'The remote session ended'";
}

inline SessionEnd runSessionWinRm(Host* h, std::wstring& err) {
    int interval = g_intervalMs.load();
    std::wstring computer = h->computer();
    std::wstring script;
    wchar_t fake[64];
    if (GetEnvironmentVariableW(L"FARSIGHT_WINRM_FAKE", fake, 64) && _wcsicmp(fake, computer.c_str()) == 0) {
        // Test hook (FARSIGHT_WINRM_FAKE=<machine name>): same PowerShell
        // hosting and text pipeline for that entry, but the agent runs on this
        // PC instead of inside a remoting session.
        script = L"$ProgressPreference='SilentlyContinue';& " + psQuote(g_agentPath) + L" --agent-text " +
                 std::to_wstring(interval) + L"|ForEach-Object{[Console]::Out.WriteLine($_)}";
    } else {
        script = winrmSessionScript(computer, interval, h->winrmPort());
    }
    Child c;
    logf(L"[%s] winrm session (%d ms) to %s", h->target.c_str(), interval, computer.c_str());
    if (!spawn(psCommandLine(script), c, nullptr)) {
        err = L"WinRM: could not start powershell.exe";
        h->tried.winrm = usage::Why::NoPowerShell;
        return SessionEnd::WinRmFailed;
    }
    {
        std::lock_guard<std::mutex> lk(h->connMu);
        h->hProcess = c.proc;
        h->hStdin = nullptr;   // no command channel on this transport
        h->sentInterval = interval;
    }
    CloseHandle(c.in);

    bool gotHello = false, restart = false;
    std::wstring kind, message;
    std::string pending;
    std::vector<uint8_t> frame;
    char buf[16384];
    for (bool open = true; open && !restart;) {
        DWORD got = 0;
        if (!ReadFile(c.out, buf, sizeof(buf), &got, nullptr) || got == 0) break;
        pending.append(buf, got);
        size_t start = 0;
        for (size_t nl; (nl = pending.find('\n', start)) != std::string::npos; start = nl + 1) {
            size_t len = nl - start;
            while (len && (pending[start + len - 1] == '\r' || pending[start + len - 1] == ' ')) len--;
            const char* line = pending.data() + start;
            if (len >= 4 && memcmp(line, "!FS ", 4) == 0) {
                std::wstring rest = widen(std::string(line + 4, len - 4));
                size_t sp = rest.find(L' ');
                std::wstring k = rest.substr(0, sp);
                if (k == L"state") {
                    h->setState(HostState::Deploying, L"Copying agent over WinRM");
                } else {
                    kind = k;
                    message = sp == std::wstring::npos ? L"" : rest.substr(sp + 1);
                }
                continue;
            }
            if (len < 16 || !base64Decode(line, len, frame) || frame.size() < sizeof(proto::FrameHdr)) continue;
            proto::FrameHdr hdr;
            memcpy(&hdr, frame.data(), sizeof(hdr));
            if (hdr.magic != proto::MAGIC || hdr.version != proto::VERSION ||
                hdr.len != frame.size() - sizeof(hdr))
                continue;
            double arrival = nowSec();
            proto::Reader r(frame.data() + sizeof(hdr), hdr.len);
            if (hdr.type == proto::F_HELLO) {
                proto::Hello hello;
                if (!proto::decode(r, hello)) continue;
                logf(L"[%s] hello from %s over WinRM", h->target.c_str(), widen(hello.host).c_str());
                h->active = Transport::WinRm;
                h->onHello(hello);
                h->answered(true);
                gotHello = true;
            } else if (hdr.type == proto::F_FAST) {
                proto::Fast f;
                if (proto::decode(r, f)) h->onFast(std::move(f), arrival);
                // No stdin here, so a new sample rate means a new session.
                if (g_intervalMs.load() != interval) { restart = true; break; }
            } else if (hdr.type == proto::F_SLOW) {
                proto::Slow s;
                if (proto::decode(r, s)) h->onSlow(s);
            } else if (hdr.type == proto::F_HEALTH) {
                proto::Health s;
                if (proto::decode(r, s)) h->onHealth(s);
            } else if (hdr.type == proto::F_NET) {
                proto::Net s;
                if (proto::decode(r, s)) h->onNet(s);
            }
        }
        pending.erase(0, start);
        if (pending.size() > (4u << 20)) pending.clear();   // not line-shaped output; drop it
    }

    {
        std::lock_guard<std::mutex> lk(h->connMu);
        h->hProcess = nullptr;
    }
    if (restart || WaitForSingleObject(c.proc, 1500) != WAIT_OBJECT_0) {
        TerminateProcess(c.proc, 1);
        WaitForSingleObject(c.proc, 2000);
    }
    DWORD code = 0;
    GetExitCodeProcess(c.proc, &code);
    std::wstring stderrText = drainErr(c.err);
    CloseHandle(c.out);
    CloseHandle(c.err);
    CloseHandle(c.proc);
    logf(L"[%s] winrm session ended: hello=%d exit=%lu kind=%s msg=%s stderr=%s", h->target.c_str(),
         gotHello ? 1 : 0, code, kind.c_str(), message.c_str(), stderrText.c_str());

    if (h->quit) return SessionEnd::Quit;
    if (restart) return SessionEnd::Restart;
    if (gotHello) return SessionEnd::WasOnline;
    err = winrmFriendly(kind, message.empty() ? stderrText : message, computer);
    h->tried.winrm = winrmWhy(kind);
    return SessionEnd::WinRmFailed;
}

// One-off WinRM action that must not block the UI or outlive-check the host.
inline void winrmDetached(const std::wstring& computer, int port, const std::wstring& body) {
    std::wstring cmd = psCommandLine(winrmPrelude(computer, port) + body + L";Remove-PSSession $s");
    std::thread([cmd] {
        Child c;
        if (!spawn(cmd, c, nullptr)) return;
        CloseHandle(c.in);
        if (WaitForSingleObject(c.proc, 30000) != WAIT_OBJECT_0) TerminateProcess(c.proc, 1);
        CloseHandle(c.out);
        CloseHandle(c.err);
        CloseHandle(c.proc);
    }).detach();
}

inline void Host::kill(uint32_t pid) {
    if (local) {
        Collector::killProcess(pid);
    } else if (active.load() == Transport::WinRm) {
        winrmDetached(computer(), winrmPort(), L"Invoke-Command -Session $s -ScriptBlock{param($i)Stop-Process -Id $i -Force} "
                                  L"-ArgumentList " + std::to_wstring(pid));
    } else {
        send("kill " + std::to_string(pid));
    }
}

// Ask the machine to drop its standby list (cached file data). The effect is
// read back from the next samples rather than reported by the command.
inline void Host::purgeStandby() {
    purgeFrom = memStandby;
    purgeFreed = 0;
    purgeAt = nowSec();
    purgeTold = false;
    if (g_demo) return;   // the invented machines act it out (demo.h)
    if (local) {
        std::thread([] { Collector::purgeStandby(); }).detach();   // can take seconds on a large machine
    } else if (active.load() == Transport::WinRm) {
        // No way to reach the running agent over WinRM, so a second copy does it and exits.
        winrmDetached(computer(), winrmPort(),
                      L"Invoke-Command -Session $s -ScriptBlock{param($n)& (Join-Path $env:TEMP $n) --purge-standby} "
                      L"-ArgumentList " + psQuote(g_agentName));
    } else {
        send("purge standby");
    }
}

inline void remoteLoop(Host* h) {
    int fails = 0;
    bool deployed = false;
    Transport cur = h->pref.load() == Transport::WinRm ? Transport::WinRm : Transport::Ssh;
    std::wstring sshErr;
    auto backoff = [&] { WaitForSingleObject(h->wake, std::min(15000, 2000 << std::min(fails - 1, 3))); };

    while (!h->quit) {
        Transport pref = h->pref.load();
        if (pref != Transport::Auto) cur = pref;
        if (fails == 0)
            h->setState(HostState::Connecting, cur == Transport::WinRm ? L"Connecting over WinRM" : L"Connecting");
        std::wstring err;

        if (cur == Transport::WinRm) {
            SessionEnd e = runSessionWinRm(h, err);
            if (e == SessionEnd::Quit) break;
            if (e == SessionEnd::Restart) continue;
            if (e == SessionEnd::WasOnline) {
                fails = 0;
                h->sessionLost();
                h->setState(HostState::Offline, L"Connection lost \x2013 reconnecting");
                WaitForSingleObject(h->wake, 1000);
                continue;
            }
            fails++;
            h->roundFailed();
            if (pref == Transport::Auto) {
                // Both ways failed this round; say why for each and start over with SSH.
                h->setState(HostState::Offline,
                            L"SSH: " + (sshErr.empty() ? std::wstring(L"unreachable") : sshErr) + L"   \x00B7   " + err);
                cur = Transport::Ssh;
            } else {
                h->setState(HostState::Offline, err);
            }
            backoff();
            continue;
        }

        SessionEnd e = runSession(h, err);
        if (e == SessionEnd::Quit) break;
        if (e == SessionEnd::WasOnline) {
            fails = 0;
            deployed = false;
            h->sessionLost();
            h->setState(HostState::Offline, L"Connection lost \x2013 reconnecting");
            WaitForSingleObject(h->wake, 1000);
            continue;
        }
        if (e == SessionEnd::AgentMissing && !deployed) {
            h->setState(HostState::Deploying, L"Copying agent");
            std::wstring derr;
            if (deployAgent(h, derr)) {
                deployed = true;
                continue;
            }
            if (h->quit) break;
            err = derr.empty() ? L"Could not copy the agent over scp" : derr;
        } else if (e == SessionEnd::AgentMissing && err.empty()) {
            err = L"Agent did not start";
        }
        h->tried.ssh = e == SessionEnd::SshFailed ? sshWhy(err) : deployed ? usage::Why::AgentDidNotStart : usage::Why::CopyFailed;
        deployed = false;
        // A name that does not resolve will not resolve for WinRM either.
        bool noSuchHost = err.find(L"Could not resolve hostname") != std::wstring::npos;
        if (e == SessionEnd::SshFailed && pref == Transport::Auto && !noSuchHost) {
            // No SSH on that machine (or no key for it): try WinRM before giving up this round.
            sshErr = err;
            cur = Transport::WinRm;
            if (fails == 0) h->setState(HostState::Connecting, L"No SSH \x2013 trying WinRM");
            continue;
        }
        fails++;
        h->roundFailed();
        h->setState(HostState::Offline, err.empty() ? L"Unreachable" : err);
        backoff();
    }
}

inline void localLoop(Host* h) {
    Collector c;
    proto::Hello hello = c.hello();
    h->onHello(hello);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    h->slowTh = std::thread([h, &c] {
        proto::Slow s;
        proto::Health hl;
        proto::Net net;
        for (unsigned tick = 0; !h->quit; tick++) {
            c.sampleSlow(s);
            h->onSlow(s);
            if (tick % 2 == 0) {
                c.sampleNet(net);
                h->onNet(net);
            }
            if (tick % 5 == 0) {
                c.sampleHealth(hl);
                h->onHealth(hl);
            }
            for (int i = 0; i < 10 && !h->quit; i++) Sleep(100);
        }
    });

    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /*HIGH_RESOLUTION*/, TIMER_ALL_ACCESS);
    proto::Fast f;
    c.sampleFast(f);
    double next = nowSec();
    while (!h->quit) {
        next += g_intervalMs.load() / 1000.0;
        double wait = next - nowSec();
        if (wait < -1.0) { next = nowSec(); wait = 0; }
        if (wait > 0) {
            LARGE_INTEGER due;
            due.QuadPart = -static_cast<LONGLONG>(wait * 1e7);
            if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
                WaitForSingleObject(timer, 1000);
            else
                Sleep(static_cast<DWORD>(wait * 1000));
        }
        c.sampleFast(f);
        proto::Fast copy = f;
        h->onFast(std::move(copy), nowSec());
    }
    if (timer) CloseHandle(timer);
    h->slowTh.join();
}

// ---------------------------------------------------------------- hosts ----
inline int g_nextHostId = 1;

inline bool validTarget(const std::wstring& s) {
    if (s.empty() || s.size() > 200 || s[0] == L'-') return false;
    for (wchar_t ch : s) {
        bool ok = (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') || (ch >= L'0' && ch <= L'9') ||
                  ch == L'.' || ch == L'-' || ch == L'_' || ch == L'@';
        if (!ok) return false;
    }
    return true;
}

// A machine is written as "host", "user@host", or with the transport pinned:
// "ssh:host" / "winrm:host". Returns false if the name part is not acceptable.
inline bool parseSpec(const std::wstring& spec, Transport& pref, std::wstring& target, int& port) {
    pref = Transport::Auto;
    port = 0;
    target = spec;
    if (spec.size() > 6 && _wcsnicmp(spec.c_str(), L"winrm:", 6) == 0) {
        pref = Transport::WinRm;
        target = spec.substr(6);
    } else if (spec.size() > 4 && _wcsnicmp(spec.c_str(), L"ssh:", 4) == 0) {
        pref = Transport::Ssh;
        target = spec.substr(4);
    }
    size_t colon = target.rfind(L':');
    if (colon != std::wstring::npos) {
        std::wstring digits = target.substr(colon + 1);
        if (digits.empty() || digits.size() > 5) return false;
        for (wchar_t ch : digits)
            if (ch < L'0' || ch > L'9') return false;
        port = _wtoi(digits.c_str());
        if (port < 1 || port > 65535) return false;
        target.resize(colon);
    }
    return validTarget(target);
}

inline std::wstring specOf(const Host& h) {
    Transport p = h.pref.load();
    return (p == Transport::WinRm ? L"winrm:" : p == Transport::Ssh ? L"ssh:" : L"") + h.target +
           (h.port ? L":" + std::to_wstring(h.port) : std::wstring());
}

inline Host* addHost(const std::wstring& spec, bool local, bool addedNow = false) {
    auto h = std::make_unique<Host>();
    Host* raw = h.get();
    Transport pref = Transport::Auto;
    std::wstring target = spec;
    int port = 0;
    if (!local) parseSpec(spec, pref, target, port);
    h->target = target;
    h->port = port;
    h->pref = pref;
    h->local = local;
    h->addedNow = addedNow;
    h->addedAt = nowSec();
    h->name = local ? L"This PC" : h->computer();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        h->id = g_nextHostId++;
        g_hosts.push_back(std::move(h));
    }
    raw->th = std::thread(local ? localLoop : remoteLoop, raw);
    return raw;
}

inline void removeHost(int id) {
    std::unique_ptr<Host> victim;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (auto it = g_hosts.begin(); it != g_hosts.end(); ++it) {
            if ((*it)->id == id && !(*it)->local) {
                victim = std::move(*it);
                g_hosts.erase(it);
                break;
            }
        }
    }
    if (victim) victim->stop();
}

inline std::wstring hostsFile() { return appDir() + L"hosts.txt"; }

inline bool readText(const std::wstring& path, std::string& out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(f, buf, sizeof(buf), &got, nullptr) && got) {
        out.append(buf, got);
        if (out.size() > (1 << 20)) break;
    }
    CloseHandle(f);
    return true;
}

inline void saveHosts() {
    if (g_demo) return;   // demo machines are not the user's list
    std::string text =
        "# Farsight machines, one per line: host, user@host or host:port.\r\n"
        "# SSH is tried first, then WinRM. Prefix with ssh: or winrm: to pin one.\r\n";
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (auto& h : g_hosts)
            if (!h->local) text += narrow(specOf(*h)) + "\r\n";
    }
    HANDLE f = CreateFileW(hostsFile().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD wr = 0;
    WriteFile(f, text.data(), static_cast<DWORD>(text.size()), &wr, nullptr);
    CloseHandle(f);
}

// hosts.txt if it exists; otherwise seed the list from the Host entries in ~/.ssh/config.
inline std::vector<std::wstring> loadHostList() {
    std::vector<std::wstring> out;
    auto add = [&](const std::string& s) {
        std::wstring w = widen(s), bare;
        Transport t;
        int port;
        if (!parseSpec(w, t, bare, port)) return;
        for (auto& o : out)
            if (_wcsicmp(o.c_str(), w.c_str()) == 0) return;
        out.push_back(w);
    };
    auto lines = [](const std::string& text) {
        std::vector<std::string> v;
        size_t pos = 0;
        while (pos <= text.size()) {
            size_t e = text.find('\n', pos);
            if (e == std::string::npos) e = text.size();
            std::string line = text.substr(pos, e - pos);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
            size_t i = line.find_first_not_of(" \t");
            v.push_back(i == std::string::npos ? std::string() : line.substr(i));
            pos = e + 1;
        }
        return v;
    };

    std::string text;
    if (readText(hostsFile(), text)) {
        for (auto& l : lines(text))
            if (!l.empty() && l[0] != '#') add(l);
        return out;
    }
    wchar_t home[MAX_PATH];
    if (GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH) && readText(std::wstring(home) + L"\\.ssh\\config", text)) {
        for (auto& l : lines(text)) {
            if (l.size() < 6 || _strnicmp(l.c_str(), "host", 4) != 0 || (l[4] != ' ' && l[4] != '\t')) continue;
            size_t pos = 4;
            while (pos < l.size()) {
                size_t s = l.find_first_not_of(" \t", pos);
                if (s == std::string::npos) break;
                size_t e = l.find_first_of(" \t", s);
                if (e == std::string::npos) e = l.size();
                std::string tok = l.substr(s, e - s);
                if (tok.find_first_of("*?!") == std::string::npos) add(tok);
                pos = e;
            }
        }
    }
    return out;
}

// Unpack the embedded agent next to %TEMP% so scp can ship it. The file name
// carries a content hash, so a rebuilt viewer deploys a fresh agent on its own.
inline bool prepareAgent() {
    HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(AGENT_RESOURCE_ID), RT_RCDATA);
    if (!res) return false;
    HGLOBAL g = LoadResource(nullptr, res);
    const uint8_t* data = static_cast<const uint8_t*>(LockResource(g));
    DWORD size = SizeofResource(nullptr, res);
    if (!data || !size) return false;
    uint64_t hash = 1469598103934665603ull;
    for (DWORD i = 0; i < size; i++) hash = (hash ^ data[i]) * 1099511628211ull;
    wchar_t name[64];
    swprintf_s(name, L"farsight-agent-%08x.exe", static_cast<uint32_t>(hash ^ (hash >> 32)));
    wchar_t tmp[MAX_PATH];
    DWORD n = GetTempPathW(MAX_PATH, tmp);
    if (!n || n >= MAX_PATH) return false;
    g_agentDir = tmp;
    g_agentName = name;
    g_agentPath = g_agentDir + name;

    // Drop copies unpacked by earlier builds, once they are old enough that no
    // other running copy of the viewer can still need them.
    FILETIME nowFt;
    GetSystemTimeAsFileTime(&nowFt);
    ULONGLONG nowT = (ULONGLONG(nowFt.dwHighDateTime) << 32) | nowFt.dwLowDateTime;
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW((g_agentDir + L"farsight-agent-*.exe").c_str(), &fd);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            ULONGLONG t = (ULONGLONG(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
            bool old = nowT > t && nowT - t > 7ull * 24 * 3600 * 10000000ull;
            if (old && _wcsicmp(fd.cFileName, name) != 0) DeleteFileW((g_agentDir + fd.cFileName).c_str());
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(g_agentPath.c_str(), GetFileExInfoStandard, &fad) && fad.nFileSizeLow == size) return true;
    HANDLE f = CreateFileW(g_agentPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    BOOL ok = WriteFile(f, data, size, &wr, nullptr);
    CloseHandle(f);
    return ok && wr == size;
}

inline void initJob() {
    g_job = CreateJobObjectW(nullptr, nullptr);
    if (!g_job) return;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(g_job, JobObjectExtendedLimitInformation, &info, sizeof(info));
}
