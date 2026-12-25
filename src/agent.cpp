// farsight-agent: samples this machine and streams binary frames to stdout.
// The viewer starts it over SSH and reads the stream; nothing is installed and
// nothing listens on the network. It exits as soon as stdin or stdout closes,
// so it never outlives the SSH session that started it.
//
//   farsight-agent --agent [intervalMs]       binary stream (SSH)
//   farsight-agent --agent-text [intervalMs]  one base64 line per frame (WinRM,
//                                             whose pipeline carries text only)
//   farsight-agent --dump  [intervalMs]       human-readable, for diagnostics
//   farsight-agent --iodump                   ten seconds of the disk/network trace
//   farsight-agent --healthdump               the hardware health checks, as text
//   farsight-agent --whodump                  who each process is, and the connection table
//   farsight-agent --raidparse <file>         what the health view makes of a saved `rcadm -M -qa` report
//
//   farsight-agent --purge-standby            empty the standby list and exit (WinRM,
//                                             which cannot send the running agent a command)
//
// Commands on stdin in binary mode, one per line:  "rate <ms>"   "kill <pid>"   "purge standby"
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>

#include <fcntl.h>
#include <io.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

#include "collector.h"
#include "health.h"
#include "iotrace.h"

// The trace session belongs to the system, not to this process, so it has to
// be stopped by hand on the way out.
[[noreturn]] static void quit() {
    IoTrace::shutdown();
    ExitProcess(0);
}

static BOOL WINAPI onConsoleClose(DWORD) {
    IoTrace::shutdown();
    return FALSE;
}

static std::string addrText(const uint8_t* a, bool v6) {
    char buf[64];
    if (!v6) {
        snprintf(buf, sizeof(buf), "%u.%u.%u.%u", a[0], a[1], a[2], a[3]);
        return buf;
    }
    std::string s;
    for (int i = 0; i < 16; i += 2) {
        snprintf(buf, sizeof(buf), "%s%x", i ? ":" : "", (a[i] << 8) | a[i + 1]);
        s += buf;
    }
    return s;
}

static int ioDump() {
    IoTrace t;
    printf("status=%d (0 running, 1 needs administrator, 2 unavailable)\n", t.status());
    if (t.status() != IoTrace::Running) return 1;
    uint64_t seen = 0;
    for (int i = 0; i < 100; i++) {
        Sleep(100);
        IoWindow w;
        if (!t.latest(w) || w.seq == seen) continue;
        seen = w.seq;
        IoTrace::Counters c = t.counters();
        printf("\n[%llu] events=%llu disk=%llu names=%llu net=%llu thread=%llu unnamedDisk=%llu unknownThread=%llu lost=%llu "
               "nameMap=%zu threadMap=%zu tdh=%d usb=%llu usbUnplaced=%llu usbUnread=%llu usbEnable=%d\n",
               w.seq, c.events, c.disk, c.names, c.net, c.threads, c.unnamedDisk, c.unknownThread, c.lost, c.nameMap,
               c.threadMap, c.tdh ? 1 : 0, c.usb, c.usbUnplaced, c.usbUnread, static_cast<int>(c.usbEnable));
        std::unordered_map<std::string, IoUsb> usb;
        if (t.usbTotals(usb)) {
            std::map<std::string, IoUsb> sorted(usb.begin(), usb.end());
            for (auto& u : sorted)
                if (u.second.in + u.second.out) printf("  usb %-22s in=%llu out=%llu\n", u.first.c_str(), u.second.in, u.second.out);
        }
        for (auto& p : w.procs)
            if (p.second.netSent + p.second.netReceived >= 4096 || p.second.retransmits)
                printf("  pid %6u sent=%8llu received=%8llu retransmits=%u\n", p.first, p.second.netSent, p.second.netReceived,
                       p.second.retransmits);
        for (size_t k = 0, named = 0; k < w.files.size(); k++) {
            const IoFile& f = w.files[k];
            if (!f.path.empty() && named++ >= 12) continue;
            printf("  file disk %d pid %6d r=%8llu w=%8llu busy=%.4f %s", f.disk, static_cast<int>(f.pid), f.read, f.written, f.busy,
                   f.path.c_str());
            if (f.path.empty()) printf(f.more ? "(%u more files)" : "(no file)", f.more);
            printf("\n");
        }
        size_t shown = 0;
        for (auto& k : w.conns) {
            if (k.sent + k.received < 2048 || shown++ >= 12) continue;
            printf("  %s pid %6u local %s:%u remote %s:%u sent=%llu received=%llu\n", k.udp ? "udp" : "tcp", k.pid,
                   addrText(k.local, k.v6 != 0).c_str(), k.localPort, addrText(k.remote, k.v6 != 0).c_str(), k.remotePort, k.sent,
                   k.received);
        }
    }
    return 0;
}

static std::mutex g_writeMu;
static HANDLE g_out = INVALID_HANDLE_VALUE;
static std::atomic<int> g_intervalMs{100};

static bool g_textMode = false;   // --agent-text: one base64 line per frame

static std::vector<uint8_t> base64Line(const std::vector<uint8_t>& in) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::vector<uint8_t> out;
    out.reserve((in.size() + 2) / 3 * 4 + 2);
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        uint32_t v = (in[i] << 16) | (in[i + 1] << 8) | in[i + 2];
        out.push_back(tbl[v >> 18]);
        out.push_back(tbl[(v >> 12) & 63]);
        out.push_back(tbl[(v >> 6) & 63]);
        out.push_back(tbl[v & 63]);
    }
    if (i + 1 == in.size()) {
        uint32_t v = in[i] << 16;
        out.push_back(tbl[v >> 18]);
        out.push_back(tbl[(v >> 12) & 63]);
        out.push_back('=');
        out.push_back('=');
    } else if (i + 2 == in.size()) {
        uint32_t v = (in[i] << 16) | (in[i + 1] << 8);
        out.push_back(tbl[v >> 18]);
        out.push_back(tbl[(v >> 12) & 63]);
        out.push_back(tbl[(v >> 6) & 63]);
        out.push_back('=');
    }
    out.push_back('\r');
    out.push_back('\n');
    return out;
}

static void writeAll(const std::vector<uint8_t>& frame) {
    const std::vector<uint8_t> encoded = g_textMode ? base64Line(frame) : std::vector<uint8_t>();
    const std::vector<uint8_t>& b = g_textMode ? encoded : frame;
    std::lock_guard<std::mutex> lk(g_writeMu);
    size_t off = 0;
    while (off < b.size()) {
        DWORD n = 0;
        if (!WriteFile(g_out, b.data() + off, static_cast<DWORD>(b.size() - off), &n, nullptr) || n == 0)
            quit();   // viewer went away
        off += n;
    }
}

static void stdinThread() {
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    std::string line;
    char buf[256];
    for (;;) {
        DWORD n = 0;
        if (!ReadFile(in, buf, sizeof(buf), &n, nullptr) || n == 0) quit();
        for (DWORD i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\r') continue;
            if (c != '\n') {
                if (line.size() < 200) line += c;
                continue;
            }
            // Some senders put a byte-order mark in front of the first line.
            size_t skip = 0;
            while (skip < line.size() && (line[skip] < 'a' || line[skip] > 'z')) skip++;
            line.erase(0, skip);
            if (line.rfind("rate ", 0) == 0) {
                int ms = atoi(line.c_str() + 5);
                if (ms >= 20 && ms <= 5000) g_intervalMs = ms;
            } else if (line.rfind("kill ", 0) == 0) {
                Collector::killProcess(static_cast<uint32_t>(strtoul(line.c_str() + 5, nullptr, 10)));
            } else if (line == "purge standby") {
                std::thread([] { Collector::purgeStandby(); }).detach();   // can take seconds on a large machine
            } else if (line == "quit") {
                quit();
            }
            line.clear();
        }
    }
}

// Text mode has no stdin to watch (PowerShell remoting does not give a native
// program one), so the agent ties its life to the process that started it: the
// remoting host on the watched machine, which goes away with the session.
static void parentWatchThread() {
    DWORD self = GetCurrentProcessId(), parent = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{sizeof(pe)};
        if (Process32FirstW(snap, &pe)) {
            do {
                if (pe.th32ProcessID == self) { parent = pe.th32ParentProcessID; break; }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }
    HANDLE h = parent ? OpenProcess(SYNCHRONIZE, FALSE, parent) : nullptr;
    if (!h) return;   // cannot watch it; the stdout write failing is the other way out
    WaitForSingleObject(h, INFINITE);
    quit();
}

static void slowThread(Collector* c) {
    proto::Slow s;
    proto::Net net;
    for (unsigned tick = 0;; tick++) {
        c->sampleSlow(s);
        writeAll(proto::frame(proto::F_SLOW, s));
        if (tick % 2 == 0) {   // connections come and go more slowly than they are worth sending
            c->sampleNet(net);
            writeAll(proto::frame(proto::F_NET, net));
        }
        Sleep(1000);
    }
}

static void healthThread(Collector* c) {
    proto::Health h;
    for (;;) {
        c->sampleHealth(h);
        writeAll(proto::frame(proto::F_HEALTH, h));
        Sleep(5000);
    }
}

static int healthDump() {
    static const char* groups[proto::HG_COUNT] = {"system", "cpu", "memory", "gpu", "storage", "network", "usb"};
    static const char* levels[4] = {"fine", "NOTE", "WARN", "BAD "};
    Collector c;
    proto::Health h;
    proto::Slow sl;
    c.sampleHealth(h);
    // Rates need two looks a few seconds apart; USB traffic, a third, as the trace
    // starts listing devices only once it is running.
    for (int look = 0; look < 2; look++) {
        for (int i = 0; i < 6; i++) {
            Sleep(1000);
            c.sampleSlow(sl);
        }
        if (look == 0) c.sampleHealth(h);
    }
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    c.sampleHealth(h);
    QueryPerformanceCounter(&b);
    printf("health sample (network only) %.1f ms, %zu items\n", (b.QuadPart - a.QuadPart) * 1e3 / f.QuadPart, h.items.size());
    for (auto& i : h.items) {
        printf("  %-7s %-4s %s %-18s %s%s\n", i.group < proto::HG_COUNT ? groups[i.group] : "?",
               i.index == proto::HEALTH_ALL ? "" : std::to_string(i.index).c_str(), levels[i.level & 3], i.label.c_str(),
               i.value.c_str(), i.headline ? "   [headline]" : "");
        if (!i.note.empty()) printf("                 > %s\n", i.note.c_str());
        for (size_t a = 0; a < i.detail.size();) {   // what the line shows on hover
            size_t b = i.detail.find('\n', a);
            if (b == std::string::npos) b = i.detail.size();
            printf("                 | %s\n", i.detail.substr(a, b - a).c_str());
            a = b + 1;
        }
    }
    return 0;
}

// What the health view would make of a saved `rcadm -M -qa` report.
static int raidParse(const char* path) {
    static const char* levels[4] = {"fine", "NOTE", "WARN", "BAD "};
    FILE* f = nullptr;
    if (fopen_s(&f, path, "rb") || !f) { fprintf(stderr, "cannot open %s\n", path); return 1; }
    std::string text;
    char buf[4096];
    for (size_t n; (n = fread(buf, 1, sizeof(buf), f)) > 0;) text.append(buf, n);
    fclose(f);
    // PowerShell's > writes UTF-16: fold it down to plain bytes.
    if (text.size() >= 2 && static_cast<unsigned char>(text[0]) == 0xFF && static_cast<unsigned char>(text[1]) == 0xFE) {
        std::string narrow;
        for (size_t i = 2; i + 1 < text.size(); i += 2) narrow += text[i + 1] ? '?' : text[i];
        text = narrow;
    }
    const auto rows = health::raidReport(text);
    printf("%zu rows from %zu bytes\n", rows.size(), text.size());
    for (auto& i : rows) {
        printf("  %s %-18s %s\n", levels[i.level & 3], i.label.c_str(), i.value.c_str());
        if (!i.note.empty()) printf("       > %s\n", i.note.c_str());
    }
    return 0;
}

static int dump(int intervalMs) {
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    Collector c;
    proto::Hello h = c.hello();
    printf("host=%s\nos=%s\ncpu=%s (%u cores / %u threads)\nram=%.1f GB\n", h.host.c_str(), h.os.c_str(),
           h.cpu.c_str(), h.cores, h.logical, h.ramTotal / 1073741824.0);
    for (auto& g : h.gpus) {
        printf("gpu=%s dedicated=%.1f GB shared=%.1f GB engines:", g.name.c_str(), g.dedicatedTotal / 1073741824.0,
               g.sharedTotal / 1073741824.0);
        for (auto& e : g.engines) printf(" [%s]", e.c_str());
        printf("\n");
    }
    for (auto& k : h.disks) {
        printf("disk=%s number=%u", k.name.c_str(), k.number);
        if (k.controller >= 0) printf(" on [%d]", k.controller);
        printf("\n");
    }
    for (size_t i = 0; i < h.controllers.size(); i++)
        printf("controller=[%zu] %s, %s, link %s, carries %.0f MB/s\n", i, h.controllers[i].name.c_str(), h.controllers[i].where.c_str(),
               h.controllers[i].link.empty() ? "not known" : h.controllers[i].link.c_str(), h.controllers[i].linkBps / 1e6);

    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    proto::Fast fs;
    proto::Slow sl;
    c.sampleFast(fs);
    c.sampleSlow(sl);
    const int rounds = 48;
    for (int i = 0; i < rounds; i++) {
        Sleep(intervalMs);
        QueryPerformanceCounter(&a);
        c.sampleFast(fs);
        QueryPerformanceCounter(&b);
        if (i < rounds - 4) continue;
        printf("\n[%d] fast %.0f us  cpu=%.1f%% kernel=%.1f%% cycles=%d  mem=%.1f/%.1f GB  net rx=%.0f tx=%.0f B/s\n", i,
               (b.QuadPart - a.QuadPart) * 1e6 / f.QuadPart, fs.cpu, fs.cpuKernel, c.usingCycles() ? 1 : 0,
               (fs.memTotal - fs.memAvail) / 1073741824.0, fs.memTotal / 1073741824.0, fs.netRx, fs.netTx);
        const double* tm = c.timings();
        printf("  us: cpu=%.0f mem=%.0f gpu=%.0f disk=%.0f net=%.0f\n", tm[0] * 1e6, (tm[1] - tm[0]) * 1e6,
               (tm[2] - tm[1]) * 1e6, (tm[3] - tm[2]) * 1e6, (tm[4] - tm[3]) * 1e6);
        printf("  cyc :");
        for (float v : fs.cores) printf(" %3.0f", v);
        printf("\n  tick:");
        for (float v : c.tickCores()) printf(" %3.0f", v);
        printf("\n");
        for (size_t gi = 0; gi < fs.gpus.size(); gi++) {
            auto& g = fs.gpus[gi];
            printf("  gpu%zu util=%.1f%% vram=%.2f GB shared=%.2f GB temp=%.1fC power=%.1f%% fan=%u |", gi, g.util,
                   g.dedicatedUsed / 1073741824.0, g.sharedUsed / 1073741824.0, g.temp, g.power, g.fanRpm);
            for (size_t e = 0; e < g.engines.size(); e++)
                if (g.engines[e] >= 0.5f) printf(" %s=%.0f", h.gpus[gi].engines[e].c_str(), g.engines[e]);
            printf("\n");
        }
        for (size_t k = 0; k < fs.disks.size(); k++)
            printf("  disk%zu r=%.0f w=%.0f B/s active=%.1f%% response=%.2f ms\n", k, fs.disks[k].readBps, fs.disks[k].writeBps,
                   fs.disks[k].active, fs.disks[k].responseMs);
    }
    Sleep(1000);
    QueryPerformanceCounter(&a);
    c.sampleSlow(sl);
    QueryPerformanceCounter(&b);
    printf("\nslow %.1f ms  procs=%zu threads=%u handles=%u uptime=%.1f h\n",
           (b.QuadPart - a.QuadPart) * 1e3 / f.QuadPart, sl.procs.size(), sl.nthreads, sl.nhandles,
           sl.uptimeMs / 3600000.0);
    if (sl.memLists)
        printf("  memory: standby=%.2f GB modified=%.2f GB free=%.2f GB  (available=%.2f GB)  can clear standby=%d\n",
               sl.memStandby / 1073741824.0, sl.memModified / 1073741824.0, sl.memFree / 1073741824.0,
               fs.memAvail / 1073741824.0, sl.canPurge);
    else
        printf("  memory: no breakdown available  can clear standby=%d\n", sl.canPurge);
    for (auto& v : sl.vols) printf("  vol %s %.0f/%.0f GB free\n", v.name.c_str(), v.free / 1073741824.0, v.total / 1073741824.0);
    printf("  hard faults=%.0f/s\n", sl.hardFaults);
    for (auto& p : sl.procs)
        if (p.cpu >= 0.5f || p.gpu >= 0.5f || p.gpuMem >= (16u << 20) || p.faults >= 1)
            printf("  %6u %-32s cpu=%5.1f gpu=%5.1f vram=%7.1f MB mem=%7.1f MB io=%.0f B/s faults=%.0f/s handles=%u\n", p.pid,
                   p.name.c_str(), p.cpu, p.gpu, p.gpuMem / 1048576.0, p.mem / 1048576.0, p.ioBps, p.faults, p.handles);
    return 0;
}

// Who each process is, and the connection table: what --dump has no room for.
static int whoDump() {
    Collector c;
    proto::Slow sl;
    c.sampleSlow(sl);   // the first look describes every process
    size_t described = 0, withUser = 0, withCommand = 0, withServices = 0;
    for (auto& p : sl.procs) {
        described += p.described;
        withUser += !p.user.empty();
        withCommand += !p.command.empty();
        withServices += !p.services.empty();
    }
    printf("%zu processes: %zu described, %zu with a user, %zu with a command line, %zu hosting services\n", sl.procs.size(),
           described, withUser, withCommand, withServices);
    for (auto& p : sl.procs) {
        std::string services = p.services;
        for (char& ch : services) ch = ch == '\n' ? ';' : ch == '\t' ? '=' : ch;
        printf("  %6u %-28s parent=%-6u age=%llus user=%s\n         cmd=%.150s\n", p.pid, p.name.c_str(), p.parent,
               sl.clock > p.started ? sl.clock - p.started : 0, p.user.c_str(), p.command.c_str());
        if (!services.empty()) printf("         services=%.200s\n", services.c_str());
    }
    // As an administrator the trace needs a few seconds before its first window closes: wait for
    // traffic to show, and take the per-process totals of the same moment to set beside it.
    proto::Net net;
    for (int round = 0; round < 8; round++) {
        Sleep(1000);
        c.sampleSlow(sl);
        c.sampleNet(net);
        bool any = false;
        for (auto& k : net.conns) any = any || k.rxBps + k.txBps > 0;
        if (!net.rates || (any && round >= 2)) break;
    }
    static const char* states[4] = {"listen", "open", "opening", "closing"};
    size_t listen = 0, open = 0, udp = 0;
    for (auto& k : net.conns) {
        if (k.udp) udp++;
        else if (k.state == proto::CS_LISTEN) listen++;
        else open++;
    }
    printf("\nnet: rates=%d  %zu tcp connections, %zu tcp listening, %zu udp ports, %u left out\n", net.rates, open, listen, udp,
           net.dropped);
    for (auto& k : net.conns)
        printf("  %s%s %-7s pid %6u  %s:%u  ->  %s:%u  rx=%.0f tx=%.0f\n", k.udp ? "udp" : "tcp", k.v6 ? "6" : "4",
               states[k.state & 3], k.pid, addrText(k.local, k.v6 != 0).c_str(), k.localPort, addrText(k.remote, k.v6 != 0).c_str(),
               k.remotePort, k.rxBps, k.txBps);
    if (net.rates) {
        // Each busy process: what the trace credits it with, and what its rows above add up to.
        std::unordered_map<uint32_t, double> byPid;
        for (auto& k : net.conns) byPid[k.pid] += k.rxBps + k.txBps;
        printf("\nper process: traffic in all, and over the rows above\n");
        for (auto& p : sl.procs)
            if (p.netBps >= 1024 || byPid[p.pid] >= 1024)
                printf("  %6u %-28s net=%.0f rows=%.0f\n", p.pid, p.name.c_str(), p.netBps, byPid[p.pid]);
    }
    return 0;
}

int main(int argc, char** argv) {
    bool agent = false, dumpMode = false, ioDumpMode = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--agent") agent = true;
        else if (a == "--agent-text") agent = g_textMode = true;
        else if (a == "--dump") dumpMode = true;
        else if (a == "--iodump") ioDumpMode = true;
        else if (a == "--purge-standby") return Collector::purgeStandby() ? 0 : 1;
        else if (a == "--healthdump") { SetConsoleOutputCP(CP_UTF8); return healthDump(); }
        else if (a == "--whodump") { SetConsoleOutputCP(CP_UTF8); return whoDump(); }
        else if (a == "--raidparse" && i + 1 < argc) { SetConsoleOutputCP(CP_UTF8); return raidParse(argv[i + 1]); }
        else if (atoi(a.c_str()) >= 20) g_intervalMs = atoi(a.c_str());
    }
    SetConsoleCtrlHandler(onConsoleClose, TRUE);
    if (ioDumpMode) return ioDump();
    if (dumpMode) return dump(g_intervalMs);
    if (!agent) {
        fprintf(stderr, "farsight-agent: started by the Farsight viewer over SSH. Use --dump to inspect locally.\n");
        return 2;
    }

    g_out = GetStdHandle(STD_OUTPUT_HANDLE);
    _setmode(_fileno(stdout), _O_BINARY);
    // Stay punctual when the machine being watched is pegged.
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);

    Collector c;
    proto::Hello h = c.hello();
    h.intervalMs = g_intervalMs;
    writeAll(proto::frame(proto::F_HELLO, h));

    if (g_textMode) std::thread(parentWatchThread).detach();
    else std::thread(stdinThread).detach();
    std::thread(slowThread, &c).detach();
    std::thread(healthThread, &c).detach();

    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /*HIGH_RESOLUTION*/, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);

    LARGE_INTEGER f, q;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&q);
    double next = q.QuadPart / double(f.QuadPart);
    proto::Fast fs;
    c.sampleFast(fs);   // prime the deltas
    for (;;) {
        next += g_intervalMs / 1000.0;
        QueryPerformanceCounter(&q);
        double wait = next - q.QuadPart / double(f.QuadPart);
        if (wait < -1.0) {   // fell far behind (suspend/resume): resync
            next = q.QuadPart / double(f.QuadPart);
            wait = 0;
        }
        if (wait > 0) {
            LARGE_INTEGER due;
            due.QuadPart = -static_cast<LONGLONG>(wait * 1e7);
            if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
                WaitForSingleObject(timer, INFINITE);
            else
                Sleep(static_cast<DWORD>(wait * 1000));
        }
        c.sampleFast(fs);
        writeAll(proto::frame(proto::F_FAST, fs));
    }
}
