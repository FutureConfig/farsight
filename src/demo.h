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
    double netMb = 0;  // MB/s, before noise
    // Files it is reading ('<') or writing ('>'), written with forward slashes.
    std::vector<const char*> files = {};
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
         {{"cl.exe", 0.34, 1840, 0, 38, 0,
           {"<D:/src/atlas/engine/render/renderer.cpp", ">D:/src/atlas/build/obj/renderer.obj",
            ">D:/src/atlas/build/obj/scene_graph.obj", "<D:/src/atlas/build/pch/engine.pch",
            ">D:/src/atlas/build/obj/physics_world.obj"}},
          {"link.exe", 0.12, 2210, 0, 61, 0,
           {">D:/src/atlas/build/bin/atlas.exe", ">D:/src/atlas/build/bin/atlas.pdb", "<D:/src/atlas/build/lib/engine.lib"}},
          {"msbuild.exe", 0.10, 640, 0, 4, 0.02, {">D:/src/atlas/build/atlas.tlog"}},
          {"devenv.exe", 0.07, 3120, 2.5, 1.2, 0.05, {">D:/src/atlas/.vs/atlas/v17/Browse.VC.db"}},
          {"chrome.exe", 0.05, 1460, 6, 0.4, 0.38,
           {">C:/Users/dev/AppData/Local/Google/Chrome/User Data/Default/Cache/Cache_Data/data_3"}},
          {"Code.exe", 0.04, 890, 1.5, 0.2, 0.03},
          {"dwm.exe", 0.02, 180, 9, 0}, {"Spotify.exe", 0.01, 410, 0.5, 0, 0.04}, {"Docker Desktop.exe", 0.02, 730, 0, 0.3, 0.11},
          {"vmmemWSL", 0.05, 6140, 0, 2.2, 0.2, {">C:/Users/dev/AppData/Local/Docker/wsl/disk/docker_data.vhdx"}},
          {"WindowsTerminal.exe", 0.01, 96, 1, 0}, {"explorer.exe", 0.01, 210, 0.4, 0}},
         168},
        {"FORGE", "Windows 11 Pro for Workstations 25H2 (26200)", "AMD Ryzen Threadripper 7970X 32-Cores", 32, 64, 128,
         {{"NVIDIA GeForce RTX 5090", 32}, {"NVIDIA GeForce RTX 5090", 32}},
         {"Disk 0 \xC2\xB7 Crucial T705 4TB (C:)", "Disk 1 \xC2\xB7 Micron 7450 PRO 8TB (E:)"},
         {{"C:", 3726}, {"E:", 7452}},
         {{"python.exe", 0.46, 41800, 97, 310, 1.3,
           {"<E:/datasets/imagenet-21k/train-0412.tar", "<E:/datasets/imagenet-21k/train-0413.tar",
            "<E:/datasets/imagenet-21k/train-0414.tar", ">E:/runs/vit-l16/checkpoint-48000.safetensors"}},
          {"python.exe", 0.28, 22400, 74, 96, 0.2,
           {"<E:/datasets/laion-aesthetic/shard-00231.parquet", "<E:/datasets/laion-aesthetic/shard-00232.parquet"}},
          {"blender.exe", 0.12, 9800, 11, 2, 0, {">E:/renders/hangar_v12/frame_0412.exr"}},
          {"tensorboard.exe", 0.02, 620, 0, 0.6, 0.08, {"<E:/runs/vit-l16/events.out.tfevents.1765130412.forge"}},
          {"nvcontainer.exe", 0.01, 88, 0.4, 0}, {"dwm.exe", 0.01, 140, 1.2, 0},
          {"sshd.exe", 0.01, 12, 0, 0.1, 0.03}, {"conhost.exe", 0.005, 9, 0, 0}},
         121},
        {"STUDIO", "Windows 11 Home 25H2 (26200)", "Intel Core i7-14700K", 20, 28, 32,
         {{"NVIDIA GeForce RTX 4070 SUPER", 12}, {"Intel UHD Graphics 770", 0.5}},
         {"Disk 0 \xC2\xB7 Samsung SSD 980 PRO 1TB (C:)", "Disk 1 \xC2\xB7 Seagate FireCuda 530 2TB (R:)"},
         {{"C:", 931}, {"R:", 1863}},
         {{"obs64.exe", 0.38, 1240, 46, 9.4, 1.1, {">R:/Recordings/2026-12-07 19-02-11.mkv"}},
          {"NDI Screen Capture.exe", 0.11, 310, 14, 0, 14},
          {"vMix64.exe", 0.14, 2100, 23, 1.1, 2.4, {"<R:/Media/Stingers/intro_v3.mov", "<R:/Media/Lower Thirds/guest_pack.gtzip"}},
          {"Discord.exe", 0.06, 540, 4, 0.1, 0.12}, {"StreamDeck.exe", 0.02, 220, 0.3, 0},
          {"chrome.exe", 0.07, 1180, 7, 0.3, 0.31, {">C:/Users/studio/AppData/Local/Google/Chrome/User Data/Default/Cache/Cache_Data/data_1"}},
          {"voicemeeter8x64.exe", 0.03, 74, 0, 0}, {"dwm.exe", 0.03, 150, 5, 0}, {"audiodg.exe", 0.02, 38, 0, 0},
          {"Spotify.exe", 0.01, 380, 0.4, 0, 0.04}},
         142},
        {"VAULT", "Windows Server 2025 Standard 24H2 (26100)", "Intel Xeon E-2388G", 8, 16, 64,
         {{"Intel UHD Graphics P750", 0.5}},
         {"Disk 0 \xC2\xB7 Samsung PM9A3 960GB (C:)", "Disk 1 \xC2\xB7 WDC WUH722020ALE6L4", "Disk 2 \xC2\xB7 WDC WUH722020ALE6L4",
          "Disk 3 \xC2\xB7 WDC WUH722020ALE6L4", "Disk 4 \xC2\xB7 WDC WUH722020ALE6L4"},
         {{"C:", 893}, {"T:", 54900}},
         {{"System", 0.30, 0.2, 0, 180, 236,
           {">T:/Backups/ATLAS/2026-12-07/Users.vhdx", ">T:/Backups/ATLAS/2026-12-07/Projects.vhdx", ">T:/$LogFile"}},
          {"vssvc.exe", 0.12, 46, 0, 22, 0, {">T:/System Volume Information/{3808876b-c176-4e48-b7ae-04046e6cc752}"}},
          {"robocopy.exe", 0.22, 31, 0, 240, 0, {">T:/Backups/FORGE/2026-12-07/datasets.vhdx"}},
          {"MsMpEng.exe", 0.14, 410, 0, 12, 0, {"<T:/Backups/ATLAS/2026-12-07/Users.vhdx"}},
          {"sqlservr.exe", 0.10, 8200, 0, 4, 0.2, {">C:/SQL/Data/inventory.mdf", ">C:/SQL/Data/inventory_log.ldf"}},
          {"w3wp.exe", 0.04, 620, 0, 0.3, 0.4, {">C:/inetpub/logs/LogFiles/W3SVC1/u_ex261207.log"}},
          {"sshd.exe", 0.01, 11, 0, 0.1, 0.03}, {"dfsrs.exe", 0.03, 190, 0, 3, 2.1, {">T:/Shares/Projects/DfsrPrivate/Staging/staging.frx"}}},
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

inline void slow(int pi, double t, const proto::Fast& f, proto::Slow& out, double purgedAt) {
    const Profile& p = profiles()[pi];
    const uint32_t s = 5000u * (pi + 1);
    out = proto::Slow{};
    out.uptimeMs = static_cast<uint64_t>((3.0 + pi * 5.4) * 86400e3 + t * 1e3);
    // Most of what is "available" is standby cache. Emptied, it fills up again
    // over the next minute or so as files are read.
    {
        double avail = static_cast<double>(f.memAvail);
        double refill = 1.0 - 0.95 * exp(-std::max(0.0, t - purgedAt) / 35.0);
        out.memLists = 1;
        out.canPurge = 1;
        out.memModified = static_cast<uint64_t>(f.memTotal * (0.004 + 0.008 * noise(t * 0.05, s + 70)));
        out.memStandby = static_cast<uint64_t>(avail * (0.64 + 0.06 * noise(t * 0.03, s + 71)) * refill);
        out.memFree = static_cast<uint64_t>(avail) - out.memStandby;
    }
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
        pr.netBps = static_cast<float>(d.netMb * 1048576.0 * (0.55 + 0.9 * noise(t * 0.7, s + 300 + static_cast<uint32_t>(i))) *
                                       (d.netMb > 20 ? std::min(1.0, f.cpu / 40.0) : 1.0));
        pr.threads = 4 + static_cast<uint32_t>(hash01(i, s + 3) * 90);
        // The process's I/O, shared out between its files in shifting proportions.
        double wsum = 0;
        std::vector<double> wts;
        for (size_t j = 0; j < d.files.size(); j++) {
            double w = pow(noise(t * 0.35, s + 400 + static_cast<uint32_t>(i * 16 + j)), 3.0) + 0.02;
            wts.push_back(w);
            wsum += w;
        }
        for (size_t j = 0; j < d.files.size(); j++) {
            float rate = static_cast<float>(pr.ioBps * wts[j] / wsum);
            if (rate < 8192) continue;
            proto::FileIo fi;
            fi.pid = pr.pid;
            (d.files[j][0] == '<' ? fi.readBps : fi.writeBps) = rate;
            fi.path = d.files[j] + 1;
            for (char& c : fi.path)
                if (c == '/') c = 92;   // backslash
            out.files.push_back(std::move(fi));
        }
        out.procs.push_back(std::move(pr));
    }
    out.ioTrace = 0;
    // The files add up to what the disks are doing, as they would on a real machine.
    {
        double rd = 0, wr = 0, frd = 0, fwr = 0;
        for (auto& d : f.disks) { rd += d.readBps; wr += d.writeBps; }
        for (auto& fi : out.files) { frd += fi.readBps; fwr += fi.writeBps; }
        for (auto& fi : out.files) {
            fi.readBps = frd > 0 ? static_cast<float>(fi.readBps * rd / frd) : 0.f;
            fi.writeBps = fwr > 0 ? static_cast<float>(fi.writeBps * wr / fwr) : 0.f;
        }
        std::erase_if(out.files, [](const proto::FileIo& fi) { return fi.readBps + fi.writeBps < 8192; });
    }
    std::sort(out.files.begin(), out.files.end(), [](const proto::FileIo& a, const proto::FileIo& b) {
        return a.readBps + a.writeBps > b.readBps + b.writeBps;
    });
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

// Hardware health for the invented machines: mostly boring, as it should be,
// with a few findings of the kind the view exists for.
inline void health(int pi, proto::Health& out) {
    using namespace proto;
    const Profile& p = profiles()[pi];
    out = Health{};
    auto add = [&](uint8_t group, uint8_t index, uint8_t level, const char* label, std::string value, const char* note = "") {
        HealthItem i;
        i.group = group; i.index = index; i.level = level; i.label = label; i.value = std::move(value); i.note = note;
        out.items.push_back(std::move(i));
    };
    const char* DOT = " \xC2\xB7 ";
    const char* DEG = " \xC2\xB0" "C";
    const char* linkNote = "Below what the device supports. Usual causes: the slot it is in, a riser cable, an M.2 slot "
                           "that shares lanes, or a link-speed setting in the BIOS.";

    static const int mhz[4] = {4300, 4000, 3400, 3200};
    add(HG_CPU, HEALTH_ALL, HL_FINE, "Speed limit", "none (rated " + std::to_string(mhz[pi]) + " MHz)");

    static const char* modules[4] = {"64 GB in 2 of 4 slots", "128 GB in 4 of 8 slots", "32 GB in 2 of 4 slots", "64 GB in 2 of 4 slots"};
    static const char* speed[4] = {"DDR5 at 6000 MT/s", "DDR5 at 5600 MT/s", "DDR5 at 4800 MT/s", "DDR5 at 4800 MT/s"};
    add(HG_MEMORY, HEALTH_ALL, pi == 2 ? HL_NOTE : HL_FINE, "Modules", std::string(modules[pi]) + DOT + speed[pi],
        pi == 2 ? "The modules report 6000 MT/s. The faster memory profile (XMP or EXPO) may be switched off in the BIOS." : "");

    for (size_t g = 0; g < p.gpus.size(); g++) {
        const uint8_t idx = static_cast<uint8_t>(g);
        if (strstr(p.gpus[g].name, "Intel")) continue;   // integrated: nothing on the bus to report
        const bool gen5 = strstr(p.gpus[g].name, "50") != nullptr;
        if (pi == 1 && g == 1)
            add(HG_GPU, idx, HL_WARN, "PCIe link", "gen5 x8 of gen5 x16", linkNote);
        else
            add(HG_GPU, idx, HL_FINE, "PCIe link", gen5 ? "gen5 x16" : "gen4 x16");
        int window = 1;
        while (window < p.gpus[g].vramGb) window *= 2;
        add(HG_GPU, idx, HL_FINE, "Resizable BAR", "on (" + std::to_string(window) + " GB window)");
    }

    if (pi == 3) {
        add(HG_STORAGE, 0, HL_FINE, "Disk 0 link", "gen4 x4");
        add(HG_STORAGE, 0, HL_FINE, "Disk 0 health", std::string("4% of rated life used") + DOT + "spare 100%" + DOT + "38" + DEG);
        add(HG_STORAGE, HEALTH_ALL, HL_FINE, "Disks 1\xE2\x80\x93" "4 link", "gen3 x8");
        add(HG_STORAGE, 1, HL_FINE, "Disk 1 health", std::string("SMART reports no problem") + DOT + "34" + DEG);
        add(HG_STORAGE, 2, HL_FINE, "Disk 2 health", std::string("SMART reports no problem") + DOT + "35" + DEG);
        add(HG_STORAGE, 3, HL_BAD, "Disk 3 health", std::string("SMART predicts failure") + DOT + "41" + DEG,
            "The drive expects to fail. Back it up and replace it.");
        add(HG_STORAGE, 4, HL_FINE, "Disk 4 health", std::string("SMART reports no problem") + DOT + "34" + DEG);
    } else {
        static const int wear[3][2] = {{3, 1}, {7, 12}, {9, 2}};
        static const int temp[3][2] = {{44, 41}, {52, 47}, {46, 39}};
        static const char* link[3][2] = {{"gen4 x4", "gen4 x4"}, {"gen5 x4", "gen4 x4"}, {"gen4 x4", "gen3 x4"}};
        for (int k = 0; k < 2 && k < static_cast<int>(p.disks.size()); k++) {
            const std::string n = std::to_string(k);
            add(HG_STORAGE, static_cast<uint8_t>(k), HL_FINE, ("Disk " + n + " link").c_str(), link[pi][k]);
            add(HG_STORAGE, static_cast<uint8_t>(k), HL_FINE, ("Disk " + n + " health").c_str(),
                std::to_string(wear[pi][k]) + "% of rated life used" + DOT + "spare 100%" + DOT + std::to_string(temp[pi][k]) + DEG);
        }
    }

    static const char* nic[4] = {"10 Gbps \xC2\xB7 Marvell AQtion 10Gbit Network Adapter", "10 Gbps \xC2\xB7 Intel(R) Ethernet Controller X550",
                                 "1 Gbps \xC2\xB7 Realtek Gaming 2.5GbE Family Controller",
                                 "10 Gbps \xC2\xB7 Intel(R) Ethernet Converged Network Adapter X710"};
    add(HG_NETWORK, HEALTH_ALL, pi == 2 ? HL_NOTE : HL_FINE, "Link", nic[pi],
        pi == 2 ? "The adapter is a 2.5 Gbps model. The switch or router port it is plugged into, or the cable, is holding it to 1 Gbps." : "");
    out.items.back().headline = 1;
    add(HG_NETWORK, HEALTH_ALL, HL_FINE, "Errors", pi == 3 ? std::string("0 received, 0 sent") + DOT + "discards 71812 in, 0 out (since boot)" : "none");
    add(HG_NETWORK, HEALTH_ALL, HL_FINE, "PCIe link", pi == 2 ? "gen2 x1" : "gen3 x4");
    add(HG_NETWORK, HEALTH_ALL, HL_FINE, "TCP retransmits", pi == 0 ? "0.2% of segments sent (1/s)" : "0.0% of segments sent (0/s)");

    add(HG_SYSTEM, HEALTH_ALL, HL_FINE, "Hardware errors", "none logged since boot");
    add(HG_SYSTEM, HEALTH_ALL, pi == 3 ? HL_NOTE : HL_FINE, "Restart pending", pi == 3 ? "yes" : "no",
        pi == 3 ? "Windows is waiting for a restart to finish installing updates." : "");
    add(HG_SYSTEM, HEALTH_ALL, HL_FINE, "Power plan", pi == 1 || pi == 3 ? "High performance" : "Balanced");
    add(HG_SYSTEM, HEALTH_ALL, HL_FINE, "Memory integrity", pi == 0 || pi == 3 ? "on" : "off");
    if (pi != 3) add(HG_SYSTEM, HEALTH_ALL, HL_FINE, "GPU scheduling", "hardware-accelerated");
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
    slow(pi, start, f, sl, h->purgeAt.load());
    h->onSlow(sl);
    proto::Health hl;
    health(pi, hl);
    h->onHealth(hl);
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
            slow(pi, t, f, sl, h->purgeAt.load());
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
