// Demo mode (farsight.exe --demo): four invented machines with synthetic load,
// fed through the same code paths as real ones. Used for screenshots and for
// trying the app without a second PC. Nothing is sampled or contacted.
#pragma once
#include "model.h"

namespace demo {

inline double hash01(int64_t i, uint32_t seed) {
    uint64_t z = static_cast<uint64_t>(i) * 0x9E3779B97F4A7C15ull + (static_cast<uint64_t>(seed) + 1) * 0xBF58476D1CE4E5B9ull;
    z ^= z >> 31;
    z *= 0x94D049BB133111EBull;
    z ^= z >> 29;
    return static_cast<double>(z & 0xFFFFFF) / 0xFFFFFF;
}
// Smooth value noise in 0..1, a few octaves.
inline double noise(double x, uint32_t seed) {
    auto one = [&](double v, uint32_t s) {
        double f = floor(v), u = v - f;
        u = u * u * (3 - 2 * u);
        return hash01(static_cast<int64_t>(f), s) * (1 - u) + hash01(static_cast<int64_t>(f) + 1, s) * u;
    };
    return 0.55 * one(x, seed) + 0.30 * one(x * 2.7, seed + 101) + 0.15 * one(x * 7.3, seed + 211);
}
// 0 most of the time, rising to 1 in occasional bursts.
inline double burst(double x, uint32_t seed, double threshold) {
    double v = (noise(x, seed) - threshold) / 0.12;
    v = std::clamp(v, 0.0, 1.0);
    return v * v * (3 - 2 * v);
}

struct Gpu {
    const char* name;
    double vramGb;
};
struct Proc {
    const char* name;
    double cpuShare;   // share of the machine's busy CPU
    double memMb;
    double gpu;        // percent, before noise
    double ioMb;       // MB/s, before noise
};
struct Profile {
    const char* host;
    const char* os;
    const char* cpu;
    int cores, threads;
    double ramGb;
    std::vector<Gpu> gpus;
    std::vector<const char*> disks;
    std::vector<std::pair<const char*, double>> vols;   // name, size in GB
    std::vector<Proc> procs;
    int background;   // how many small system processes pad the list
};

inline const std::vector<const char*>& engineNames() {
    static const std::vector<const char*> e = {"3D", "Video Decode", "Video Encode", "Copy", "Compute_0", "Overlay"};
    return e;
}
enum { E_3D, E_DEC, E_ENC, E_COPY, E_COMP, E_OVL, E_COUNT };

inline const std::vector<Profile>& profiles() {
    static const std::vector<Profile> p = {
        {"ATLAS", "Windows 11 Pro 25H2 (26200)", "AMD Ryzen 9 9950X 16-Core Processor", 16, 32, 64,
         {{"NVIDIA GeForce RTX 5080", 16}},
         {"Disk 0 \xC2\xB7 Samsung SSD 990 PRO 2TB (C:)", "Disk 1 \xC2\xB7 WD_BLACK SN850X 4TB (D:)"},
         {{"C:", 1862}, {"D:", 3726}},
         {{"cl.exe", 0.34, 1840, 0, 38}, {"link.exe", 0.12, 2210, 0, 61}, {"msbuild.exe", 0.10, 640, 0, 4},
          {"devenv.exe", 0.07, 3120, 2.5, 1.2}, {"chrome.exe", 0.05, 1460, 6, 0.4}, {"Code.exe", 0.04, 890, 1.5, 0.2},
          {"dwm.exe", 0.02, 180, 9, 0}, {"Spotify.exe", 0.01, 410, 0.5, 0}, {"Docker Desktop.exe", 0.02, 730, 0, 0.3},
          {"vmmemWSL", 0.05, 6140, 0, 2.2}, {"WindowsTerminal.exe", 0.01, 96, 1, 0}, {"explorer.exe", 0.01, 210, 0.4, 0}},
         168},
        {"FORGE", "Windows 11 Pro for Workstations 25H2 (26200)", "AMD Ryzen Threadripper 7970X 32-Cores", 32, 64, 128,
         {{"NVIDIA GeForce RTX 5090", 32}, {"NVIDIA GeForce RTX 5090", 32}},
         {"Disk 0 \xC2\xB7 Crucial T705 4TB (C:)", "Disk 1 \xC2\xB7 Micron 7450 PRO 8TB (E:)"},
         {{"C:", 3726}, {"E:", 7452}},
         {{"python.exe", 0.46, 41800, 97, 310}, {"python.exe", 0.28, 22400, 74, 96}, {"blender.exe", 0.12, 9800, 11, 2},
          {"tensorboard.exe", 0.02, 620, 0, 0.6}, {"nvcontainer.exe", 0.01, 88, 0.4, 0}, {"dwm.exe", 0.01, 140, 1.2, 0},
          {"sshd.exe", 0.01, 12, 0, 0.1}, {"conhost.exe", 0.005, 9, 0, 0}},
         121},
        {"STUDIO", "Windows 11 Home 25H2 (26200)", "Intel Core i7-14700K", 20, 28, 32,
         {{"NVIDIA GeForce RTX 4070 SUPER", 12}, {"Intel UHD Graphics 770", 0.5}},
         {"Disk 0 \xC2\xB7 Samsung SSD 980 PRO 1TB (C:)", "Disk 1 \xC2\xB7 Seagate FireCuda 530 2TB (R:)"},
         {{"C:", 931}, {"R:", 1863}},
         {{"obs64.exe", 0.38, 1240, 46, 9.4}, {"NDI Screen Capture.exe", 0.11, 310, 14, 0}, {"vMix64.exe", 0.14, 2100, 23, 1.1},
          {"Discord.exe", 0.06, 540, 4, 0.1}, {"StreamDeck.exe", 0.02, 220, 0.3, 0}, {"chrome.exe", 0.07, 1180, 7, 0.3},
          {"voicemeeter8x64.exe", 0.03, 74, 0, 0}, {"dwm.exe", 0.03, 150, 5, 0}, {"audiodg.exe", 0.02, 38, 0, 0},
          {"Spotify.exe", 0.01, 380, 0.4, 0}},
         142},
        {"VAULT", "Windows Server 2025 Standard 24H2 (26100)", "Intel Xeon E-2388G", 8, 16, 64,
         {{"Intel UHD Graphics P750", 0.5}},
         {"Disk 0 \xC2\xB7 Samsung PM9A3 960GB (C:)", "Disk 1 \xC2\xB7 WDC WUH722020ALE6L4", "Disk 2 \xC2\xB7 WDC WUH722020ALE6L4",
          "Disk 3 \xC2\xB7 WDC WUH722020ALE6L4", "Disk 4 \xC2\xB7 WDC WUH722020ALE6L4"},
         {{"C:", 893}, {"T:", 54900}},
         {{"System", 0.30, 0.2, 0, 180}, {"vssvc.exe", 0.12, 46, 0, 22}, {"robocopy.exe", 0.22, 31, 0, 240},
          {"MsMpEng.exe", 0.14, 410, 0, 12}, {"sqlservr.exe", 0.10, 8200, 0, 4}, {"w3wp.exe", 0.04, 620, 0, 0.3},
          {"sshd.exe", 0.01, 11, 0, 0.1}, {"dfsrs.exe", 0.03, 190, 0, 3}},
         96},
    };
    return p;
}

inline proto::Hello hello(int pi) {
    const Profile& p = profiles()[pi];
    proto::Hello h;
    h.host = p.host;
    h.os = p.os;
    h.cpu = p.cpu;
    h.cores = p.cores;
    h.logical = p.threads;
    h.ramTotal = static_cast<uint64_t>(p.ramGb * 1073741824.0);
    for (auto& g : p.gpus) {
        proto::GpuInfo gi;
        gi.name = g.name;
        gi.dedicatedTotal = static_cast<uint64_t>(g.vramGb * 1073741824.0);
        gi.sharedTotal = h.ramTotal / 2;
        for (auto e : engineNames()) gi.engines.push_back(e);
        h.gpus.push_back(std::move(gi));
    }
    for (auto d : p.disks) h.disks.push_back(d);
    return h;
}

// Everything is a pure function of time, so history can be generated for any
// moment, including the minutes before the app started.
inline void fast(int pi, double t, proto::Fast& f) {
    const Profile& p = profiles()[pi];
    const uint32_t s = 1000u * (pi + 1);
    auto N = [&](double speed, uint32_t k) { return noise(t * speed, s + k); };
    auto B = [&](double speed, uint32_t k, double th) { return burst(t * speed, s + k, th); };

    double load = 0, memFrac = 0.4, rd = 0, wr = 0, rx = 0, tx = 0;
    double eng[2][E_COUNT] = {};
    double vram[2] = {0.2, 0.1};
    switch (pi) {
        case 0: {   // developer workstation: builds come and go
            double build = B(0.085, 1, 0.47);
            load = 9 + 80 * build + 9 * N(1.4, 2);
            memFrac = 0.44 + 0.04 * N(0.03, 3) + 0.07 * build;
            eng[0][E_3D] = 13 + 11 * N(0.8, 4);
            eng[0][E_DEC] = 9 * B(0.16, 5, 0.50);
            eng[0][E_COPY] = 3 + 4 * N(1.6, 6);
            vram[0] = 0.33 + 0.03 * N(0.05, 7);
            wr = 190e6 * build * N(2.2, 8);
            rd = 70e6 * B(0.3, 9, 0.56) + 22e6 * build;
            rx = 0.3e6 + 9e6 * B(0.06, 10, 0.55);
            tx = 0.08e6 + 0.4e6 * N(0.9, 11);
            break;
        }
        case 1: {   // training / render box: both GPUs working
            load = 37 + 15 * N(0.22, 1) + 6 * N(2.1, 2);
            memFrac = 0.70 + 0.03 * N(0.04, 3);
            eng[0][E_COMP] = 96 + 4 * N(1.1, 4);
            eng[0][E_COPY] = 11 + 7 * N(0.9, 5);
            eng[0][E_3D] = 2 * N(0.5, 6);
            eng[1][E_COMP] = 58 + 34 * N(0.14, 7);
            eng[1][E_COPY] = 7 + 5 * N(1.0, 8);
            eng[1][E_3D] = 10 * B(0.1, 9, 0.6);
            vram[0] = 0.87 + 0.02 * N(0.03, 10);
            vram[1] = 0.61 + 0.06 * N(0.03, 11);
            rd = 430e6 * B(0.12, 12, 0.5) * (0.5 + 0.5 * N(1.7, 13));
            wr = 24e6 * B(0.05, 14, 0.6);
            rx = 0.05e6 + 0.1e6 * N(0.7, 15);
            tx = 0.04e6 + 0.1e6 * N(0.6, 16);
            break;
        }
        case 2: {   // streaming PC: encoder busy, scene changes hit 3D
            double scene = B(0.11, 1, 0.52);
            load = 21 + 9 * N(0.5, 2) + 20 * scene;
            memFrac = 0.52 + 0.03 * N(0.04, 3);
            eng[0][E_ENC] = 43 + 10 * N(0.8, 4) + 6 * scene;
            eng[0][E_DEC] = 13 + 7 * N(0.6, 5);
            eng[0][E_3D] = 22 + 11 * N(0.35, 6) + 30 * scene;
            eng[0][E_COPY] = 7 + 4 * N(1.3, 7);
            eng[1][E_3D] = 3 + 3 * N(0.7, 8);
            eng[1][E_DEC] = 5 * B(0.2, 9, 0.55);
            vram[0] = 0.57 + 0.03 * N(0.05, 10);
            vram[1] = 0.22;
            wr = 9.2e6 + 1.5e6 * N(1.9, 11) + 40e6 * B(0.07, 12, 0.62);
            rd = 3e6 * B(0.2, 13, 0.6);
            tx = 0.78e6 + 0.06e6 * N(2.4, 14);
            rx = 0.05e6 + 0.3e6 * B(0.1, 15, 0.6);
            break;
        }
        default: {   // file server: quiet CPU, busy disks and network
            double backup = B(0.045, 1, 0.42);
            load = 5 + 6 * N(0.7, 2) + 28 * backup;
            memFrac = 0.37 + 0.02 * N(0.03, 3);
            eng[0][E_3D] = 1.2 * N(0.4, 4);
            vram[0] = 0.12;
            wr = 240e6 * backup * (0.6 + 0.4 * N(1.5, 5));
            rd = 120e6 * B(0.09, 6, 0.55) * N(1.8, 7);
            rx = 112e6 * backup * (0.7 + 0.3 * N(1.2, 8));
            tx = 28e6 * B(0.09, 6, 0.55);
            break;
        }
    }

    f = proto::Fast{};
    f.tUs = static_cast<uint64_t>(t * 1e6);
    f.cores.resize(p.threads);
    double sum = 0;
    for (int c = 0; c < p.threads; c++) {
        // Each core has its own appetite (the scheduler favours some), drifts
        // slowly, and occasionally takes a short spike of its own.
        double appetite = 0.25 + 1.6 * pow(hash01(c, s + 900), 1.6);
        double v = load * appetite * (0.55 + 0.9 * noise(t * 0.22, s + 300 + c)) +
                   70 * std::max(0.0, noise(t * 1.3, s + 700 + c) - 0.74) / 0.26;
        v = std::clamp(v, 0.0, 100.0);
        f.cores[c] = static_cast<float>(v);
        sum += v;
    }
    f.cpu = static_cast<float>(sum / p.threads);
    f.cpuKernel = static_cast<float>(f.cpu * (0.07 + 0.09 * N(0.4, 40)));
    f.memTotal = static_cast<uint64_t>(p.ramGb * 1073741824.0);
    f.memAvail = static_cast<uint64_t>(f.memTotal * (1.0 - memFrac));
    f.commitLimit = static_cast<uint64_t>(f.memTotal * 1.25);
    f.commitUsed = static_cast<uint64_t>(f.memTotal * (memFrac + 0.14));
    f.cached = static_cast<uint64_t>(f.memTotal * (0.18 + 0.03 * N(0.02, 41)));

    for (size_t g = 0; g < p.gpus.size() && g < 2; g++) {
        proto::GpuSample gs;
        gs.engines.resize(E_COUNT);
        for (int e = 0; e < E_COUNT; e++) {
            gs.engines[e] = static_cast<float>(std::clamp(eng[g][e], 0.0, 100.0));
            gs.util = std::max(gs.util, gs.engines[e]);
        }
        gs.dedicatedUsed = static_cast<uint64_t>(p.gpus[g].vramGb * 1073741824.0 * vram[g]);
        gs.sharedUsed = 180u << 20;
        // temperature lags the load a little
        double warm = noise((t - 6) * 0.08, s + 50 + static_cast<uint32_t>(g));
        gs.temp = static_cast<float>(38 + 0.36 * gs.util + 4 * warm);
        gs.power = static_cast<float>(8 + 0.85 * gs.util);
        gs.fanRpm = static_cast<uint32_t>(600 + 14 * gs.util);
        f.gpus.push_back(std::move(gs));
    }
    for (size_t d = 0; d < p.disks.size(); d++) {
        proto::DiskSample ds;
        double share = p.disks.size() == 1 ? 1.0 : (d == 0 ? 0.25 : 0.75 / (p.disks.size() - 1));
        ds.readBps = static_cast<float>(rd * share);
        ds.writeBps = static_cast<float>(wr * share);
        ds.active = static_cast<float>(std::clamp((rd + wr) * share / 4e6, 0.0, 99.0));
        f.disks.push_back(ds);
    }
    f.netRx = static_cast<float>(rx);
    f.netTx = static_cast<float>(tx);
}

inline void slow(int pi, double t, const proto::Fast& f, proto::Slow& out) {
    const Profile& p = profiles()[pi];
    const uint32_t s = 5000u * (pi + 1);
    out = proto::Slow{};
    out.uptimeMs = static_cast<uint64_t>((3.0 + pi * 5.4) * 86400e3 + t * 1e3);
    for (auto& v : p.vols) {
        proto::Volume vol;
        vol.name = v.first;
        vol.total = static_cast<uint64_t>(v.second * 1073741824.0);
        vol.free = static_cast<uint64_t>(vol.total * (0.31 + 0.4 * hash01(pi * 7 + static_cast<int64_t>(v.second), 9)));
        out.vols.push_back(std::move(vol));
    }
    float gpuPeak = 0;
    for (auto& g : f.gpus) gpuPeak = std::max(gpuPeak, g.util);
    uint32_t pid = 4200;
    for (size_t i = 0; i < p.procs.size(); i++) {
        const Proc& d = p.procs[i];
        double wob = 0.6 + 0.8 * noise(t * 0.5, s + static_cast<uint32_t>(i));
        proto::Proc pr;
        pid += 388 + static_cast<uint32_t>(hash01(i, s) * 3000);
        pr.pid = pid & ~3u;
        pr.name = d.name;
        pr.cpu = static_cast<float>(std::clamp(f.cpu * d.cpuShare * wob, 0.0, 100.0));
        pr.gpu = static_cast<float>(std::clamp(d.gpu * (0.85 + 0.3 * noise(t * 0.4, s + 90 + static_cast<uint32_t>(i))), 0.0,
                                               static_cast<double>(gpuPeak)));
        pr.mem = static_cast<uint64_t>(d.memMb * 1048576.0 * (0.97 + 0.06 * noise(t * 0.05, s + 40 + static_cast<uint32_t>(i))));
        pr.ioBps = static_cast<float>(d.ioMb * 1048576.0 * wob * (d.ioMb > 20 ? std::min(1.0, f.cpu / 40.0) : 1.0));
        pr.threads = 4 + static_cast<uint32_t>(hash01(i, s + 3) * 90);
        out.procs.push_back(std::move(pr));
    }
    static const char* background[] = {"svchost.exe", "RuntimeBroker.exe", "csrss.exe", "services.exe", "lsass.exe",
                                       "winlogon.exe", "fontdrvhost.exe", "SearchIndexer.exe", "ctfmon.exe",
                                       "sihost.exe", "taskhostw.exe", "spoolsv.exe", "conhost.exe", "smss.exe",
                                       "wininit.exe", "Registry", "Secure System", "Memory Compression",
                                       "SecurityHealthService.exe", "WmiPrvSE.exe"};
    for (int i = 0; i < p.background; i++) {
        proto::Proc pr;
        const char* name = i < 60 ? "svchost.exe" : background[static_cast<size_t>(hash01(i, s + 5) * 19.99)];
        if (i >= 40 && i < 60) name = background[i - 40];
        pr.name = name;
        pid += 96 + static_cast<uint32_t>(hash01(i, s + 6) * 900);
        pr.pid = pid & ~3u;
        double a = hash01(i, s + 7);
        pr.cpu = static_cast<float>(a > 0.9 ? 0.3 * noise(t * 0.6, s + 200 + i) : 0.0);
        pr.mem = static_cast<uint64_t>((2 + 60 * a * a) * 1048576.0);
        pr.threads = 2 + static_cast<uint32_t>(a * 30);
        out.procs.push_back(std::move(pr));
    }
    out.nproc = static_cast<uint32_t>(out.procs.size());
    out.nthreads = out.nproc * 17 + 300;
    out.nhandles = out.nproc * 410;
}

// Worker for one invented machine: back-fill a few minutes of history, then
// keep producing samples at the chosen rate.
inline void loop(Host* h, int pi) {
    h->onHello(hello(pi));
    if (!h->local) h->active = Transport::Ssh;
    proto::Fast f;
    proto::Slow sl;
    const double step = 0.1;
    double start = nowSec();
    for (int k = 3000; k > 0 && !h->quit; k--) {
        double t = start - k * step;
        fast(pi, t, f);
        proto::Fast copy = f;
        h->onFast(std::move(copy), t);
    }
    slow(pi, start, f, sl);
    h->onSlow(sl);
    double next = nowSec(), nextSlow = next + 1.0;
    while (!h->quit) {
        next += g_intervalMs.load() / 1000.0;
        double wait = next - nowSec();
        if (wait < -1.0) { next = nowSec(); wait = 0; }
        if (wait > 0) WaitForSingleObject(h->wake, static_cast<DWORD>(wait * 1000));
        double t = nowSec();
        fast(pi, t, f);
        proto::Fast copy = f;
        h->onFast(std::move(copy), t);
        if (t >= nextSlow) {
            nextSlow = t + 1.0;
            slow(pi, t, f, sl);
            h->onSlow(sl);
        }
    }
}

inline void start() {
    for (int i = 0; i < static_cast<int>(profiles().size()); i++) {
        auto h = std::make_unique<Host>();
        Host* raw = h.get();
        h->local = i == 0;
        h->target = h->local ? L"" : widen(profiles()[i].host);
        h->name = widen(profiles()[i].host);
        {
            std::lock_guard<std::mutex> lk(g_mu);
            h->id = g_nextHostId++;
            g_hosts.push_back(std::move(h));
        }
        raw->th = std::thread(loop, raw, i);
    }
}

}   // namespace demo
