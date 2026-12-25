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
    // Files it is reading ('<') or writing ('>'), written with forward slashes. A drive alone: no file in particular.
    std::vector<const char*> files = {};
    int others = 0;    // how many small files it is busy with besides
};
struct Disk {
    const char* name;
    int controller;
};
struct Profile {
    const char* host;
    const char* os;
    const char* cpu;
    int cores, threads;
    double ramGb;
    std::vector<Gpu> gpus;
    std::vector<Disk> disks;   // the system drive, then the ones that hold everything else
    std::vector<proto::ControllerInfo> controllers;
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
         {{"Disk 0 \xC2\xB7 Samsung SSD 990 PRO 2TB (C:)", 0}, {"Disk 1 \xC2\xB7 WD_BLACK SN850X 4TB (D:)", 1}},
         {{"Standard NVM Express Controller", "PCI bus 1, device 0, function 0", "gen4 x4", 7.4e9f},
          {"Standard NVM Express Controller", "PCI bus 4, device 0, function 0", "gen4 x4", 7.4e9f}},
         {{"C:", 1862}, {"D:", 3726}},
         {{"cl.exe", 0.34, 1840, 0, 38, 0,
           {"<D:/src/atlas/engine/render/renderer.cpp", ">D:/src/atlas/build/obj/renderer.obj",
            ">D:/src/atlas/build/obj/scene_graph.obj", "<D:/src/atlas/build/pch/engine.pch",
            ">D:/src/atlas/build/obj/physics_world.obj"}, 318},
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
         {{"Disk 0 \xC2\xB7 Crucial T705 4TB (C:)", 0}, {"Disk 1 \xC2\xB7 Micron 7450 PRO 8TB (E:)", 1}},
         {{"Standard NVM Express Controller", "PCI bus 3, device 0, function 0", "gen5 x4", 14.8e9f},
          {"Standard NVM Express Controller", "PCI bus 5, device 0, function 0", "gen4 x4", 7.4e9f}},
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
         {{"Disk 0 \xC2\xB7 Samsung SSD 980 PRO 1TB (C:)", 0}, {"Disk 1 \xC2\xB7 Seagate FireCuda 530 2TB (R:)", 1}},
         {{"Standard NVM Express Controller", "PCI bus 2, device 0, function 0", "gen4 x4", 7.4e9f},
          {"Standard NVM Express Controller", "PCI bus 6, device 0, function 0", "gen3 x4", 3.7e9f}},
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
         {{"Disk 0 \xC2\xB7 Samsung PM9A3 960GB (C:)", 0}, {"Disk 1 \xC2\xB7 WDC WUH722020ALE6L4 (T:)", 1},
          {"Disk 2 \xC2\xB7 WDC WUH722020ALE6L4 (T:)", 1}, {"Disk 3 \xC2\xB7 WDC WUH722020ALE6L4 (T:)", 1},
          {"Disk 4 \xC2\xB7 WDC WUH722020ALE6L4 (T:)", 1}},
         {{"Standard NVM Express Controller", "PCI bus 4, device 0, function 0", "gen4 x4", 7.4e9f},
          {"Broadcom MegaRAID SAS 9560-8i", "PCI bus 1, device 0, function 0", "gen3 x8", 7.4e9f}},
         {{"C:", 893}, {"T:", 54900}},
         {{"System", 0.30, 0.2, 0, 180, 236,
           {">T:/Backups/ATLAS/2026-12-07/Users.vhdx", ">T:/Backups/ATLAS/2026-12-07/Projects.vhdx", ">T:/$LogFile"}},
          {"vssvc.exe", 0.12, 46, 0, 22, 0, {">T:/System Volume Information/{3808876b-c176-4e48-b7ae-04046e6cc752}", "<T:"}},
          {"robocopy.exe", 0.22, 31, 0, 240, 0, {">T:/Backups/FORGE/2026-12-07/datasets.vhdx"}},
          {"MsMpEng.exe", 0.14, 410, 0, 12, 0, {"<T:/Backups/ATLAS/2026-12-07/Users.vhdx"}, 46},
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
    for (auto& d : p.disks) {
        proto::DiskInfo i;
        i.number = static_cast<uint16_t>(h.disks.size());
        i.controller = static_cast<int16_t>(d.controller);
        i.name = d.name;
        h.disks.push_back(std::move(i));
    }
    h.controllers = p.controllers;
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
        // The first disk holds Windows; on the file server nearly all the work is on the array behind it.
        const double first = pi == 3 ? 0.06 : 0.25;
        double share = p.disks.size() == 1 ? 1.0 : (d == 0 ? first : (1.0 - first) / (p.disks.size() - 1));
        ds.readBps = static_cast<float>(rd * share);
        ds.writeBps = static_cast<float>(wr * share);
        // Flash answers in a fraction of a millisecond; the file server's spinning disks take several, more when busy.
        // One of those is failing, as its health says, and everything written across the four waits for it.
        const bool spinning = pi == 3 && d > 0, failing = spinning && d == 3;
        const double wobble = N(0.9, 60 + static_cast<uint32_t>(d));
        ds.active = static_cast<float>(std::clamp((rd + wr) * share / (failing ? 0.42e6 : spinning ? 1.2e6 : 4e6), 0.0, failing ? 100.0 : 99.0));
        if (ds.active >= 0.5f)
            ds.responseMs = static_cast<float>(failing ? 40 + 1.1 * ds.active + 50 * wobble
                                               : spinning ? 5.5 + 0.16 * ds.active + 3 * wobble : 0.07 + 0.004 * ds.active + 0.1 * wobble);
        f.disks.push_back(ds);
    }
    f.netRx = static_cast<float>(rx);
    f.netTx = static_cast<float>(tx);
}

// Who the invented processes are: the account, and a command line of the kind the real program has.
inline const char* userOf(int pi) {
    static const char* users[4] = {"dev", "FORGE-LAB\\mira", "studio", "VAULT\\backup"};
    return users[pi];
}
inline bool systemOwned(const std::string& name) {
    static const char* names[] = {"System", "dwm.exe", "sshd.exe", "vssvc.exe", "MsMpEng.exe", "sqlservr.exe", "w3wp.exe", "dfsrs.exe",
                                  "audiodg.exe", "nvcontainer.exe", "vmmemWSL", "csrss.exe", "services.exe", "lsass.exe", "winlogon.exe",
                                  "fontdrvhost.exe", "SearchIndexer.exe", "spoolsv.exe", "smss.exe", "wininit.exe", "Registry",
                                  "Secure System", "Memory Compression", "SecurityHealthService.exe", "WmiPrvSE.exe", "svchost.exe"};
    for (auto n : names)
        if (name == n) return true;
    return false;
}
inline std::string commandOf(int pi, size_t index, const std::string& name) {
    static const std::pair<const char*, const char*> known[] = {
        {"cl.exe", "cl.exe /nologo /std:c++20 /O2 /MP /Yuengine.h /Fpbuild\\pch\\engine.pch /Fobuild\\obj\\ /c engine\\render\\renderer.cpp "
                   "engine\\scene\\scene_graph.cpp engine\\physics\\physics_world.cpp"},
        {"link.exe", "link.exe /NOLOGO /OUT:build\\bin\\atlas.exe /PDB:build\\bin\\atlas.pdb /DEBUG /LTCG @build\\atlas.rsp"},
        {"msbuild.exe", "\"C:\\Program Files\\Microsoft Visual Studio\\2022\\Professional\\MSBuild\\Current\\Bin\\MSBuild.exe\" atlas.sln /m "
                        "/p:Configuration=Release /p:Platform=x64"},
        {"devenv.exe", "\"C:\\Program Files\\Microsoft Visual Studio\\2022\\Professional\\Common7\\IDE\\devenv.exe\" D:\\src\\atlas\\atlas.sln"},
        {"chrome.exe", "\"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe\""},
        {"Code.exe", "\"C:\\Users\\dev\\AppData\\Local\\Programs\\Microsoft VS Code\\Code.exe\" D:\\src\\atlas"},
        {"dwm.exe", "\"dwm.exe\""},
        {"Spotify.exe", "\"C:\\Program Files\\WindowsApps\\SpotifyAB.SpotifyMusic_1.275.412.0_x64__zpdnekdrzrea0\\Spotify.exe\""},
        {"Docker Desktop.exe", "\"C:\\Program Files\\Docker\\Docker\\frontend\\Docker Desktop.exe\" --name=dashboard"},
        {"WindowsTerminal.exe", "\"C:\\Program Files\\WindowsApps\\Microsoft.WindowsTerminal_1.23.12811.0_x64__8wekyb3d8bbwe\\WindowsTerminal.exe\""},
        {"explorer.exe", "C:\\Windows\\Explorer.EXE"},
        {"blender.exe", "\"C:\\Program Files\\Blender Foundation\\Blender 4.5\\blender.exe\" -b E:\\scenes\\hangar_v12.blend -o "
                        "E:\\renders\\hangar_v12\\frame_#### -a"},
        {"tensorboard.exe", "\"C:\\Python312\\Scripts\\tensorboard.exe\" --logdir E:\\runs --port 6006"},
        {"nvcontainer.exe", "\"C:\\Program Files\\NVIDIA Corporation\\NvContainer\\nvcontainer.exe\" -s NvContainerLocalSystem"},
        {"sshd.exe", "\"C:\\Windows\\System32\\OpenSSH\\sshd.exe\" -R"},
        {"conhost.exe", "\\??\\C:\\Windows\\system32\\conhost.exe 0x4"},
        {"obs64.exe", "\"C:\\Program Files\\obs-studio\\bin\\64bit\\obs64.exe\" --startrecording --profile \"Friday show\""},
        {"NDI Screen Capture.exe", "\"C:\\Program Files\\NDI\\NDI 6 Tools\\Screen Capture\\NDI Screen Capture.exe\""},
        {"vMix64.exe", "\"C:\\Program Files (x86)\\vMix\\vMix64.exe\" \"R:\\Shows\\friday.vmix\""},
        {"Discord.exe", "\"C:\\Users\\studio\\AppData\\Local\\Discord\\app-1.0.9218\\Discord.exe\""},
        {"StreamDeck.exe", "\"C:\\Program Files\\Elgato\\StreamDeck\\StreamDeck.exe\" --runinbk"},
        {"voicemeeter8x64.exe", "\"C:\\Program Files (x86)\\VB\\Voicemeeter\\voicemeeter8x64.exe\""},
        {"audiodg.exe", "C:\\Windows\\system32\\AUDIODG.EXE 0x4f8"},
        {"vssvc.exe", "C:\\Windows\\system32\\vssvc.exe"},
        {"robocopy.exe", "robocopy \\\\FORGE\\e$\\datasets T:\\Backups\\FORGE\\2026-12-07 /MIR /MT:16 /R:2 /W:5 /NP "
                         "/LOG:T:\\Backups\\logs\\forge-2026-12-07.log"},
        {"MsMpEng.exe", "\"C:\\ProgramData\\Microsoft\\Windows Defender\\Platform\\4.18.26110.5-0\\MsMpEng.exe\""},
        {"sqlservr.exe", "\"C:\\Program Files\\Microsoft SQL Server\\MSSQL16.MSSQLSERVER\\MSSQL\\Binn\\sqlservr.exe\" -sMSSQLSERVER"},
        {"w3wp.exe", "c:\\windows\\system32\\inetsrv\\w3wp.exe -ap \"inventory\" -v \"v4.0\" -l \"webengine4.dll\" -a \\\\.\\pipe\\iisipm3c1d "
                     "-h \"C:\\inetpub\\temp\\apppools\\inventory\\inventory.config\" -w \"\" -m 0"},
        {"dfsrs.exe", "C:\\Windows\\system32\\DFSRs.exe"},
    };
    if (name == "python.exe")
        return pi == 1 && index == 1 ? "python.exe -m clip_finetune --shards E:\\datasets\\laion-aesthetic --device cuda:1 --batch-size 384"
                                     : "python.exe train.py --config configs\\vit-l16.yaml --device cuda:0 --resume E:\\runs\\vit-l16 "
                                       "--workers 24";
    for (auto& k : known)
        if (name == k.first) return k.second;
    if (name == "System" || name == "Registry" || name == "Secure System" || name == "Memory Compression" || name == "vmmemWSL") return {};
    return "C:\\Windows\\System32\\" + name;
}
// The services behind the svchost.exe rows, in the order the rows are made.
inline const std::vector<std::string>& serviceHosts() {
    static const std::vector<std::string> v = {
        "BrokerInfrastructure\tBackground Tasks Infrastructure Service\nDcomLaunch\tDCOM Server Process Launcher\nPlugPlay\tPlug and Play\n"
        "Power\tPower\nSystemEventsBroker\tSystem Events Broker",
        "RpcEptMapper\tRPC Endpoint Mapper\nRpcSs\tRemote Procedure Call (RPC)",
        "LSM\tLocal Session Manager", "Dnscache\tDNS Client", "TermService\tRemote Desktop Services", "EventLog\tWindows Event Log",
        "Schedule\tTask Scheduler", "IKEEXT\tIKE and AuthIP IPsec Keying Modules", "SSDPSRV\tSSDP Discovery", "W32Time\tWindows Time",
        "BFE\tBase Filtering Engine\nmpssvc\tWindows Defender Firewall", "Dhcp\tDHCP Client", "nsi\tNetwork Store Interface Service",
        "NlaSvc\tNetwork Location Awareness", "netprofm\tNetwork List Service", "LanmanServer\tServer", "LanmanWorkstation\tWorkstation",
        "Winmgmt\tWindows Management Instrumentation", "CryptSvc\tCryptographic Services",
        "BITS\tBackground Intelligent Transfer Service", "wuauserv\tWindows Update", "UsoSvc\tUpdate Orchestrator Service",
        "WinRM\tWindows Remote Management (WS-Management)", "ProfSvc\tUser Profile Service", "Themes\tThemes",
        "AudioEndpointBuilder\tWindows Audio Endpoint Builder", "Audiosrv\tWindows Audio", "FontCache\tWindows Font Cache Service",
        "gpsvc\tGroup Policy Client", "SENS\tSystem Event Notification Service", "ShellHWDetection\tShell Hardware Detection",
        "iphlpsvc\tIP Helper", "SysMain\tSysMain", "TimeBrokerSvc\tTime Broker", "TokenBroker\tWeb Account Manager",
        "StateRepository\tState Repository Service", "WpnService\tWindows Push Notifications System Service",
        "DiagTrack\tConnected User Experiences and Telemetry", "Appinfo\tApplication Information",
        "camsvc\tCapability Access Manager Service", "CDPSvc\tConnected Devices Platform Service", "DPS\tDiagnostic Policy Service",
        "DusmSvc\tData Usage", "InstallService\tMicrosoft Store Install Service", "LicenseManager\tWindows License Manager Service",
        "NcbService\tNetwork Connection Broker", "PcaSvc\tProgram Compatibility Assistant Service", "StorSvc\tStorage Service",
        "UserManager\tUser Manager", "WdiServiceHost\tDiagnostic Service Host", "Wcmsvc\tWindows Connection Manager",
        "DispBrokerDesktopSvc\tDisplay Policy Service", "lfsvc\tGeolocation Service", "TrkWks\tDistributed Link Tracking Client",
        "WSearch\tWindows Search", "Spooler\tPrint Spooler", "SecurityHealthService\tWindows Security Service",
        "sppsvc\tSoftware Protection", "DoSvc\tDelivery Optimization", "wscsvc\tSecurity Center", "KeyIso\tCNG Key Isolation",
        "SamSs\tSecurity Accounts Manager", "VaultSvc\tCredential Manager", "WbioSrvc\tWindows Biometric Service",
        "TabletInputService\tTouch Keyboard and Handwriting Panel Service", "hidserv\tHuman Interface Device Service",
        "DeviceAssociationService\tDevice Association Service", "NgcSvc\tMicrosoft Passport", "wlidsvc\tMicrosoft Account Sign-in Assistant",
        "OneSyncSvc\tSync Host", "cbdhsvc\tClipboard User Service", "WebClient\tWebClient", "fdPHost\tFunction Discovery Provider Host",
        "FDResPub\tFunction Discovery Resource Publication", "QWAVE\tQuality Windows Audio Video Experience",
        "RasMan\tRemote Access Connection Manager", "SstpSvc\tSecure Socket Tunneling Protocol Service", "PolicyAgent\tIPsec Policy Agent",
        "lmhosts\tTCP/IP NetBIOS Helper", "WinHttpAutoProxySvc\tWinHTTP Web Proxy Auto-Discovery Service",
    };
    return v;
}

// What a megabyte costs a disk: small transfers from all over it take far longer than one long run.
inline float effortOf(const std::string& name) {
    return name == "sqlservr.exe" ? 6.f : name == "dfsrs.exe" ? 5.f : name == "vssvc.exe" ? 3.f : name == "MsMpEng.exe" ? 2.f : 1.f;
}

inline void slow(int pi, double t, const proto::Fast& f, proto::Slow& out, double purgedAt) {
    const Profile& p = profiles()[pi];
    const uint32_t s = 5000u * (pi + 1);
    out = proto::Slow{};
    out.uptimeMs = static_cast<uint64_t>((3.0 + pi * 5.4) * 86400e3 + t * 1e3);
    {
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        out.clock = ((uint64_t(ft.dwHighDateTime) << 32 | ft.dwLowDateTime) - 116444736000000000ull) / 10000000ull;
    }
    // The file server leans on its page file while a backup runs; the others hardly at all.
    out.hardFaults = static_cast<float>(pi == 3 ? 14 + 420 * burst(t * 0.045, 1000u * (pi + 1) + 1, 0.42) * noise(t * 0.8, s + 72)
                                                : 1 + 9 * noise(t * 0.6, s + 72));
    double gpuWeights = 0, vramUsed = 0;
    for (auto& d : p.procs) gpuWeights += d.gpu;
    for (auto& g : f.gpus) vramUsed += static_cast<double>(g.dedicatedUsed);
    const uint64_t booted = out.clock - out.uptimeMs / 1000;
    // Every process is described on every pass: there is no connection here to save anything on.
    auto describe = [&](proto::Proc& pr, size_t index, double age) {
        pr.described = 1;
        pr.started = booted + static_cast<uint64_t>((out.clock - booted) * (1.0 - age));
        pr.user = systemOwned(pr.name) ? (pr.name == "dwm.exe" ? "Window Manager\\DWM-1" : "SYSTEM") : userOf(pi);
        pr.command = commandOf(pi, index, pr.name);
    };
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
        pr.handles = 180 + static_cast<uint32_t>(hash01(i, s + 4) * 2400);
        // Whoever works the card holds its memory, in the same proportions.
        if (d.gpu > 0 && gpuWeights > 0)
            pr.gpuMem = static_cast<uint64_t>(vramUsed * 0.93 * d.gpu / gpuWeights * (0.98 + 0.04 * noise(t * 0.05, s + 60 + static_cast<uint32_t>(i))));
        pr.faults = static_cast<float>(out.hardFaults * d.cpuShare * wob);
        describe(pr, i, d.cpuShare > 0.09 ? 0.0004 + 0.002 * hash01(i, s + 8) : 0.05 + 0.9 * hash01(i, s + 8));
        // The process's I/O, shared out between its files in shifting proportions.
        double wsum = 0;
        std::vector<double> wts;
        for (size_t j = 0; j < d.files.size(); j++) {
            double w = pow(noise(t * 0.35, s + 400 + static_cast<uint32_t>(i * 16 + j)), 3.0) + 0.02;
            wts.push_back(w);
            wsum += w;
        }
        auto moves = [&](const char* file, double rate, uint32_t more) {
            if (rate < 8192) return;
            // The system drive is a disk of its own; a volume on the disks after it is spread over all of them.
            const int first = file[1] == 'C' ? 0 : 1, count = first ? static_cast<int>(p.disks.size()) - 1 : 1;
            for (int k = first; k < first + count; k++) {
                proto::FileIo fi;
                fi.pid = pr.pid;
                fi.disk = static_cast<int16_t>(k);
                fi.more = more;
                (file[0] == '<' ? fi.readBps : fi.writeBps) = static_cast<float>(rate / count);
                fi.busy = effortOf(pr.name);   // for a megabyte: see below
                if (!more && strchr(file, '/')) fi.path = file + 1;
                for (char& c : fi.path)
                    if (c == '/') c = 92;   // backslash
                out.files.push_back(std::move(fi));
            }
        };
        const double others = d.others ? 0.2 : 0.0;   // their part of it
        for (size_t j = 0; j < d.files.size(); j++) moves(d.files[j], pr.ioBps * (1 - others) * wts[j] / wsum, 0);
        if (d.others) moves(d.files.back(), pr.ioBps * others, static_cast<uint32_t>(d.others * (0.7 + 0.6 * noise(t * 0.9, s + 500 + static_cast<uint32_t>(i)))));
        out.procs.push_back(std::move(pr));
    }
    out.ioTrace = 0;
    // The files on each disk add up to what it is doing, as they would on a real machine.
    for (size_t k = 0; k < f.disks.size(); k++) {
        double frd = 0, fwr = 0;
        for (auto& fi : out.files)
            if (fi.disk == static_cast<int>(k)) { frd += fi.readBps; fwr += fi.writeBps; }
        for (auto& fi : out.files) {
            if (fi.disk != static_cast<int>(k)) continue;
            fi.readBps = frd > 0 ? static_cast<float>(fi.readBps * f.disks[k].readBps / frd) : 0.f;
            fi.writeBps = fwr > 0 ? static_cast<float>(fi.writeBps * f.disks[k].writeBps / fwr) : 0.f;
            fi.busy *= (fi.readBps + fi.writeBps) / 1048576.f;
        }
    }
    std::erase_if(out.files, [](const proto::FileIo& fi) { return fi.readBps + fi.writeBps < 8192; });
    std::sort(out.files.begin(), out.files.end(), [](const proto::FileIo& a, const proto::FileIo& b) {
        return a.readBps + a.writeBps > b.readBps + b.writeBps;
    });
    static const char* background[] = {"svchost.exe", "RuntimeBroker.exe", "csrss.exe", "services.exe", "lsass.exe",
                                       "winlogon.exe", "fontdrvhost.exe", "SearchIndexer.exe", "ctfmon.exe",
                                       "sihost.exe", "taskhostw.exe", "spoolsv.exe", "conhost.exe", "smss.exe",
                                       "wininit.exe", "Registry", "Secure System", "Memory Compression",
                                       "SecurityHealthService.exe", "WmiPrvSE.exe"};
    size_t nextService = 0;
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
        pr.handles = 90 + static_cast<uint32_t>(a * 900);
        describe(pr, 100 + i, 0.97 + 0.03 * a);
        const bool userSide = pr.name == "RuntimeBroker.exe" || pr.name == "ctfmon.exe" || pr.name == "sihost.exe" ||
                              pr.name == "taskhostw.exe" || pr.name == "conhost.exe";
        if (userSide) pr.user = userOf(pi);
        if (pr.name == "svchost.exe" && nextService < serviceHosts().size()) {
            pr.services = serviceHosts()[nextService++];
            const std::string first = pr.services.substr(0, pr.services.find('\t'));
            static const char* groups[3] = {"netsvcs", "LocalServiceNetworkRestricted", "NetworkService"};
            pr.command = std::string("C:\\Windows\\System32\\svchost.exe -k ") + groups[static_cast<size_t>(a * 2.99)] + " -p -s " + first;
            pr.user = a < 0.5 ? "SYSTEM" : a < 0.8 ? "LOCAL SERVICE" : "NETWORK SERVICE";
        }
        out.procs.push_back(std::move(pr));
    }
    out.nproc = static_cast<uint32_t>(out.procs.size());
    out.nthreads = out.nproc * 17 + 300;
    out.nhandles = out.nproc * 410;
}

// Connections and listening ports for the invented machines. The machines sit
// on one invented network (10.20.0.x); everything further away uses addresses
// set aside for examples, which belong to nobody.
struct Talk {
    const char* proc;      // "System" is the kernel; "svc:<name>" the svchost.exe hosting that service
    const char* remote;
    uint16_t port;         // the remote port; for incoming, the local one
    double share;          // of the process's traffic
    bool incoming = false;
    double sent = 0.15;    // how much of it is outgoing
};
struct Listen {
    const char* proc;
    uint16_t port;
    bool udp = false;
    int where = 0;         // 0 any address, 1 this machine only, 2 the network address only
};

inline void net(int pi, double t, const proto::Slow& sl, proto::Net& out) {
    static const std::vector<Listen> everywhere = {
        {"svc:RpcSs", 135}, {"System", 445}, {"System", 139, false, 2}, {"System", 5985}, {"lsass.exe", 49664}, {"wininit.exe", 49665},
        {"svc:EventLog", 49666}, {"svc:Schedule", 49667}, {"services.exe", 49668}, {"svc:TermService", 3389},
        {"svc:TermService", 3389, true}, {"System", 137, true, 2}, {"System", 138, true, 2}, {"svc:Dnscache", 5353, true},
        {"svc:Dnscache", 5355, true}, {"svc:IKEEXT", 500, true}, {"svc:IKEEXT", 4500, true}, {"svc:SSDPSRV", 1900, true},
        {"svc:W32Time", 123, true, 1},
    };
    static const std::vector<Listen> own[4] = {
        {{"Code.exe", 51290, false, 1}, {"Docker Desktop.exe", 2375, false, 1}, {"vmmemWSL", 5432, false, 1}, {"vmmemWSL", 8080},
         {"chrome.exe", 5353, true}, {"Spotify.exe", 57621}, {"Spotify.exe", 57621, true}, {"devenv.exe", 49790, false, 1}},
        {{"sshd.exe", 22}, {"tensorboard.exe", 6006, false, 1}, {"python.exe", 29500, false, 1}, {"nvcontainer.exe", 49710, false, 1}},
        {{"obs64.exe", 4455}, {"NDI Screen Capture.exe", 5960}, {"NDI Screen Capture.exe", 5961}, {"vMix64.exe", 8088},
         {"vMix64.exe", 8099, false, 1}, {"chrome.exe", 5353, true}, {"Discord.exe", 6463, false, 1}, {"Spotify.exe", 57621},
         {"StreamDeck.exe", 28196, false, 1}},
        {{"sshd.exe", 22}, {"System", 80}, {"System", 443}, {"sqlservr.exe", 1433}, {"sqlservr.exe", 1434, false, 1},
         {"dfsrs.exe", 5722}, {"svc:Dnscache", 53, true, 1}},
    };
    static const std::vector<Talk> talks[4] = {
        {{"chrome.exe", "203.0.113.41", 443, 0.55}, {"chrome.exe", "203.0.113.87", 443, 0.3}, {"chrome.exe", "198.51.100.12", 443, 0.15},
         {"devenv.exe", "198.51.100.77", 443, 1}, {"msbuild.exe", "10.20.0.14", 445, 1, false, 0.7}, {"Code.exe", "198.51.100.140", 443, 1},
         {"Spotify.exe", "192.0.2.61", 4070, 1}, {"Docker Desktop.exe", "192.0.2.118", 443, 1}, {"vmmemWSL", "203.0.113.9", 443, 0.8},
         {"vmmemWSL", "10.20.0.14", 5432, 0.2, false, 0.5}, {"System", "10.20.0.14", 445, 1, false, 0.9}},
        {{"python.exe", "10.20.0.14", 445, 0.9}, {"python.exe", "198.51.100.33", 443, 0.1, false, 0.6},
         {"tensorboard.exe", "10.20.0.11", 6006, 1, true, 0.9}, {"sshd.exe", "10.20.0.11", 22, 1, true, 0.6},
         {"System", "10.20.0.14", 445, 1, false, 0.1}},
        {{"obs64.exe", "203.0.113.200", 1935, 1, false, 0.98}, {"NDI Screen Capture.exe", "10.20.0.31", 5961, 1, true, 0.97},
         {"vMix64.exe", "10.20.0.31", 5960, 0.9}, {"vMix64.exe", "198.51.100.90", 443, 0.1}, {"Discord.exe", "192.0.2.201", 443, 0.6},
         {"Discord.exe", "192.0.2.144", 443, 0.4, false, 0.5}, {"chrome.exe", "203.0.113.41", 443, 0.7},
         {"chrome.exe", "198.51.100.12", 443, 0.3}, {"Spotify.exe", "192.0.2.61", 4070, 1}},
        {{"System", "10.20.0.11", 445, 0.46, true, 0.02}, {"System", "10.20.0.12", 445, 0.5, true, 0.02},
         {"System", "10.20.0.13", 445, 0.04, true, 0.6}, {"sqlservr.exe", "10.20.0.21", 1433, 0.7, true, 0.7},
         {"sqlservr.exe", "10.20.0.22", 1433, 0.3, true, 0.7}, {"w3wp.exe", "10.20.0.21", 443, 0.6, true, 0.85},
         {"w3wp.exe", "10.20.0.37", 443, 0.4, true, 0.85}, {"sshd.exe", "10.20.0.11", 22, 1, true, 0.6},
         {"dfsrs.exe", "10.20.0.15", 5722, 1, false, 0.9}, {"robocopy.exe", "10.20.0.12", 445, 1, false, 0.03}},
    };
    out = proto::Net{};
    out.rates = 1;
    // Which process a name means, and how much it is sending and receiving in all.
    auto find = [&](const char* who) -> const proto::Proc* {
        const bool service = strncmp(who, "svc:", 4) == 0;
        const std::string want = service ? std::string(who + 4) + "\t" : std::string(who);
        for (auto& p : sl.procs) {
            if (!service ? p.name == want : p.services.rfind(want, 0) == 0 || p.services.find("\n" + want) != std::string::npos) return &p;
        }
        return nullptr;
    };
    auto address = [](const char* text, uint8_t* to) {
        unsigned a = 0, b = 0, c = 0, d = 0;
        sscanf_s(text, "%u.%u.%u.%u", &a, &b, &c, &d);
        to[0] = static_cast<uint8_t>(a); to[1] = static_cast<uint8_t>(b); to[2] = static_cast<uint8_t>(c); to[3] = static_cast<uint8_t>(d);
    };
    const std::string self = "10.20.0." + std::to_string(11 + pi);
    const uint32_t s = 7000u * (pi + 1);
    size_t n = 0;
    for (const Talk& k : talks[pi]) {
        n++;
        const proto::Proc* p = find(k.proc);
        if (!p && strcmp(k.proc, "System") != 0) continue;
        proto::Conn c;
        c.state = proto::CS_OPEN;
        c.pid = p ? p->pid : 4;
        address(self.c_str(), c.local);
        address(k.remote, c.remote);
        const uint16_t passing = static_cast<uint16_t>(49152 + hash01(static_cast<int64_t>(n), s) * 16000);
        c.localPort = k.incoming ? k.port : passing;
        c.remotePort = k.incoming ? passing : k.port;
        // The machine as a whole has a file copy in flight when its kernel is the one talking.
        const double rate = p ? p->netBps : 0.0;
        const double share = rate * k.share * (0.7 + 0.6 * noise(t * 0.5, s + static_cast<uint32_t>(n)));
        c.txBps = static_cast<float>(share * k.sent);
        c.rxBps = static_cast<float>(share * (1.0 - k.sent));
        if (c.txBps + c.rxBps < 600) c.txBps = c.rxBps = 0;
        out.conns.push_back(c);
    }
    // A connection or two caught half way.
    if (!out.conns.empty() && noise(t * 0.2, s + 90) > 0.55) {
        proto::Conn c = out.conns[0];
        c.state = proto::CS_CLOSING;
        c.localPort = static_cast<uint16_t>(c.localPort + 7);
        c.rxBps = c.txBps = 0;
        out.conns.push_back(c);
    }
    auto listen = [&](const Listen& l) {
        const proto::Proc* p = find(l.proc);
        if (!p && strcmp(l.proc, "System") != 0) return;
        proto::Conn c;
        c.udp = l.udp ? 1 : 0;
        c.pid = p ? p->pid : 4;
        c.localPort = l.port;
        if (l.where == 1) address("127.0.0.1", c.local);
        else if (l.where == 2) address(self.c_str(), c.local);
        out.conns.push_back(c);
        if (l.where != 2) {   // and the same again on IPv6
            c.v6 = 1;
            memset(c.local, 0, sizeof(c.local));
            if (l.where == 1) c.local[15] = 1;
            out.conns.push_back(c);
        }
    };
    for (auto& l : everywhere) listen(l);
    for (auto& l : own[pi]) listen(l);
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
        if (strstr(p.gpus[g].name, "Intel")) {   // integrated: nothing on the bus to report
            add(HG_GPU, idx, HL_FINE, "Driver", std::string("32.0.101.6987") + DOT + "2026-09-30" + DOT + "Intel Corporation");
            continue;
        }
        const bool gen5 = strstr(p.gpus[g].name, "50") != nullptr;
        if (pi == 1 && g == 1)
            add(HG_GPU, idx, HL_WARN, "PCIe link", "gen5 x8 of gen5 x16", linkNote);
        else
            add(HG_GPU, idx, HL_FINE, "PCIe link", gen5 ? "gen5 x16" : "gen4 x16");
        int window = 1;
        while (window < p.gpus[g].vramGb) window *= 2;
        add(HG_GPU, idx, HL_FINE, "Resizable BAR", "on (" + std::to_string(window) + " GB window)");
        // The streaming PC is a few releases behind, as streaming PCs are.
        add(HG_GPU, idx, HL_FINE, "Driver",
            std::string(pi == 2 ? "566.36 (32.0.15.6636)" : "591.44 (32.0.15.9144)") + DOT + (pi == 2 ? "2025-12-03" : "2026-11-18") + DOT + "NVIDIA");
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
        add(HG_STORAGE, HEALTH_ALL, HL_FINE, "Driver", std::string("Standard NVM Express Controller") + DOT + "10.0.26100.7171" + DOT + "Microsoft");
        add(HG_STORAGE, HEALTH_ALL, HL_FINE, "Driver",
            std::string("Broadcom MegaRAID SAS 9560-8i") + DOT + "7.728.2.0" + DOT + "2026-05-14" + DOT + "Broadcom Inc");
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
        add(HG_STORAGE, HEALTH_ALL, HL_FINE, "Driver", std::string("Standard NVM Express Controller") + DOT + "10.0.26200.7462" + DOT + "Microsoft");
    }

    static const char* nic[4] = {"10 Gbps \xC2\xB7 Marvell AQtion 10Gbit Network Adapter", "10 Gbps \xC2\xB7 Intel(R) Ethernet Controller X550",
                                 "1 Gbps \xC2\xB7 Realtek Gaming 2.5GbE Family Controller",
                                 "10 Gbps \xC2\xB7 Intel(R) Ethernet Converged Network Adapter X710"};
    add(HG_NETWORK, HEALTH_ALL, pi == 2 ? HL_NOTE : HL_FINE, "Link", nic[pi],
        pi == 2 ? "The adapter is a 2.5 Gbps model. The switch or router port it is plugged into, or the cable, is holding it to 1 Gbps." : "");
    out.items.back().headline = 1;
    add(HG_NETWORK, HEALTH_ALL, HL_FINE, "Errors", pi == 3 ? std::string("0 received, 0 sent") + DOT + "discards 71812 in, 0 out (since boot)" : "none");
    add(HG_NETWORK, HEALTH_ALL, HL_FINE, "PCIe link", pi == 2 ? "gen2 x1" : "gen3 x4");
    static const char* nicDriver[4] = {"3.1.10.0 \xC2\xB7 2026-03-02 \xC2\xB7 Marvell", "4.1.254.0 \xC2\xB7 2026-01-19 \xC2\xB7 Intel",
                                       "10.76.1021.2025 \xC2\xB7 2025-10-21 \xC2\xB7 Realtek", "1.19.196.0 \xC2\xB7 2026-04-08 \xC2\xB7 Intel"};
    add(HG_NETWORK, HEALTH_ALL, HL_FINE, "Driver", nicDriver[pi]);
    add(HG_NETWORK, HEALTH_ALL, HL_FINE, "TCP retransmits", pi == 0 ? "0.2% of segments sent (1/s)" : "0.0% of segments sent (0/s)");

    // USB: every machine's devices behind the "Connected" line's hover, and on the streaming PC the
    // reason its capture card will not start. The agents run as administrators, so traffic is counted.
    const std::string busyNote = "\n#Busy: the share of what the link carries in practice, about 40 MB/s at 480 Mbps"
                                 "\n#(both ways together), 450 MB/s at 5 Gbps and 1 GB/s at 10 Gbps (each way).";
    auto usb = [&](const char* connected, std::initializer_list<const char*> devices) {
        add(HG_USB, HEALTH_ALL, HL_FINE, "Connected", connected);
        std::string d;
        for (const char* l : devices) d += (d.empty() ? "" : "\n") + std::string(l);
        out.items.back().detail = d + "\n#mA: the most each device says it will draw. Nothing on a PC port measures it."
                                      "\n#Reserves: bus time held for the device's audio, video and input streams."
                                      "\n#Now: what moved over the last 5 seconds. In is to the computer, out to the device." +
                                  busyNote;
    };
    auto traffic = [&](const char* value, std::initializer_list<const char*> lines) {
        add(HG_USB, HEALTH_ALL, HL_FINE, "Traffic", value);
        std::string d;
        for (const char* l : lines) d += (d.empty() ? "" : "\n") + std::string(l);
        out.items.back().detail = d + "\n#Now: the last 5 seconds. Up to: the most over the last minute." + busyNote;
    };
    if (pi == 0) {
        usb("6 devices \xC2\xB7 2 hubs",
            {"#AMD USB 3.20 eXtensible Host Controller \xC2\xB7 PCI bus 15, device 0, function 3",
             "Keychron Q1 Pro \xC2\xB7 12 Mbps \xC2\xB7 asks for 500 mA \xC2\xB7 reserves 64 KB/s",
             "Logitech USB Receiver \xC2\xB7 12 Mbps \xC2\xB7 asks for 98 mA \xC2\xB7 reserves 24 KB/s",
             "#AMD USB 3.20 eXtensible Host Controller \xC2\xB7 PCI bus 16, device 0, function 0",
             "USB3.2 Hub \xC2\xB7 5 Gbps \xC2\xB7 own power",
             "USB2.1 Hub \xC2\xB7 480 Mbps \xC2\xB7 own power \xC2\xB7 devices on it reserve 130 KB/s, under 1% of its link \xC2\xB7 38 KB/s out now",
             "  AURA LED Controller \xC2\xB7 12 Mbps \xC2\xB7 asks for 100 mA \xC2\xB7 reserves 64 KB/s",
             "  Bluetooth Radio \xC2\xB7 12 Mbps \xC2\xB7 asks for 100 mA \xC2\xB7 reserves 66 KB/s \xC2\xB7 38 KB/s out now",
             "Logitech BRIO \xC2\xB7 5 Gbps \xC2\xB7 asks for 896 mA",
             "YubiKey OTP+FIDO+CCID \xC2\xB7 12 Mbps \xC2\xB7 asks for 30 mA \xC2\xB7 reserves 64 KB/s"});
        traffic("38 KB/s", {"#AMD USB 3.20 eXtensible Host Controller \xC2\xB7 PCI bus 16, device 0, function 0 \xC2\xB7 38 KB/s",
                            "  USB2.1 Hub \xC2\xB7 480 Mbps \xC2\xB7 38 KB/s out"});
    } else if (pi == 1) {
        usb("5 devices",
            {"#AMD USB 3.20 eXtensible Host Controller \xC2\xB7 PCI bus 6, device 0, function 3",
             "Logi Bolt Receiver \xC2\xB7 12 Mbps \xC2\xB7 asks for 98 mA \xC2\xB7 reserves 40 KB/s",
             "Jabra Link 380 \xC2\xB7 12 Mbps \xC2\xB7 asks for 100 mA \xC2\xB7 reserves 213 KB/s \xC2\xB7 32 KB/s in, 96 KB/s out now, link 13% busy",
             "#AMD USB 3.20 eXtensible Host Controller \xC2\xB7 PCI bus 70, device 0, function 3",
             "ASRock LED Controller \xC2\xB7 12 Mbps \xC2\xB7 asks for 100 mA \xC2\xB7 reserves 64 KB/s",
             "SpaceMouse Pro \xC2\xB7 12 Mbps \xC2\xB7 asks for 100 mA \xC2\xB7 reserves 12 KB/s",
             "HX1500i \xC2\xB7 12 Mbps \xC2\xB7 own power \xC2\xB7 reserves 64 KB/s"});
        traffic("128 KB/s", {"#AMD USB 3.20 eXtensible Host Controller \xC2\xB7 PCI bus 6, device 0, function 3 \xC2\xB7 128 KB/s",
                             "  Jabra Link 380 \xC2\xB7 12 Mbps \xC2\xB7 32 KB/s in, 96 KB/s out, link 13% busy"});
    } else if (pi == 2) {
        usb("7 devices \xC2\xB7 1 hub",
            {"#Intel(R) USB 3.20 eXtensible Host Controller",
             "!Game Capture HD60 X \xC2\xB7 480 Mbps (can do USB 3) \xC2\xB7 asks for 500 mA",
             "Stream Deck MK.2 \xC2\xB7 12 Mbps \xC2\xB7 asks for 500 mA \xC2\xB7 reserves 64 KB/s",
             "Elgato Wave:3 \xC2\xB7 12 Mbps \xC2\xB7 asks for 500 mA \xC2\xB7 reserves 291 KB/s \xC2\xB7 144 KB/s in now, link 14% busy",
             "Logitech BRIO \xC2\xB7 5 Gbps \xC2\xB7 asks for 896 mA \xC2\xB7 reserves at least 8.2 MB/s \xC2\xB7 8.1 MB/s in now",
             "USB2.0 Hub \xC2\xB7 480 Mbps \xC2\xB7 own power \xC2\xB7 devices on it reserve 152 KB/s, under 1% of its link",
             "  Razer BlackWidow V4 \xC2\xB7 12 Mbps \xC2\xB7 asks for 500 mA \xC2\xB7 reserves 128 KB/s",
             "  Razer Basilisk V3 \xC2\xB7 12 Mbps \xC2\xB7 asks for 100 mA \xC2\xB7 reserves 24 KB/s",
             "Intel(R) Wireless Bluetooth(R) \xC2\xB7 12 Mbps \xC2\xB7 asks for 100 mA \xC2\xB7 reserves 66 KB/s"});
        traffic("8.2 MB/s", {"#Intel(R) USB 3.20 eXtensible Host Controller \xC2\xB7 8.2 MB/s",
                             "  Logitech BRIO \xC2\xB7 5 Gbps \xC2\xB7 8.1 MB/s in \xC2\xB7 up to 8.2 MB/s",
                             "  Elgato Wave:3 \xC2\xB7 12 Mbps \xC2\xB7 144 KB/s in, link 14% busy"});
        add(HG_USB, HEALTH_ALL, HL_WARN, "USB link", std::string("Game Capture HD60 X at 480 Mbps") + DOT + "can do USB 3",
            "The port and the device both do USB 3, but their USB 3 link is not up. Usually a cable that only carries USB 2 "
            "(charging cables and some Thunderbolt 3 cables), or a plug not fully in; turning a USB-C plug over is worth a try. "
            "Nothing much has crossed it over the last minute.");
    } else {
        usb("2 devices \xC2\xB7 1 hub",
            {"#Intel(R) USB 3.10 eXtensible Host Controller",
             "USB 2.0 Hub \xC2\xB7 480 Mbps \xC2\xB7 own power \xC2\xB7 devices on it reserve 16 KB/s, under 1% of its link",
             "  Virtual Keyboard and Mouse \xC2\xB7 12 Mbps \xC2\xB7 asks for 100 mA \xC2\xB7 reserves 16 KB/s",
             "Back-UPS RS 1500MS2 FW:969.e2 .I USB FW:e2 \xC2\xB7 12 Mbps \xC2\xB7 own power"});
        traffic("under 10 KB/s", {"#Nothing has moved more than 10 KB/s over the last minute."});
    }

    add(HG_SYSTEM, HEALTH_ALL, HL_FINE, "Hardware errors", "none logged since boot");
    if (pi == 2)
        add(HG_SYSTEM, HEALTH_ALL, HL_WARN, "Device", "Elgato Game Capture HD60 X cannot start (code 10)",
            "Device Manager marks this device with a warning. Its Properties page says more.");
    else
        add(HG_SYSTEM, HEALTH_ALL, HL_FINE, "Devices", "all working");
    add(HG_SYSTEM, HEALTH_ALL, pi == 3 ? HL_NOTE : HL_FINE, "Restart pending", pi == 3 ? "yes" : "no",
        pi == 3 ? "Windows is waiting for a restart to finish installing updates." : "");
    add(HG_SYSTEM, HEALTH_ALL, HL_FINE, "Power plan", pi == 1 || pi == 3 ? "High performance" : "Balanced");
    add(HG_SYSTEM, HEALTH_ALL, HL_FINE, "Memory integrity", pi == 0 || pi == 3 ? "on" : "off");
    if (pi != 3) add(HG_SYSTEM, HEALTH_ALL, HL_FINE, "GPU scheduling", "hardware-accelerated");
    static const char* bios[4] = {"1402 \xC2\xB7 2026-08-22 \xC2\xB7 ASUSTeK COMPUTER INC. ProArt X870E-CREATOR WIFI",
                                  "2.10 \xC2\xB7 2026-05-06 \xC2\xB7 ASRock TRX50 WS",
                                  "F7 \xC2\xB7 2025-02-11 \xC2\xB7 Gigabyte Technology Co., Ltd. Z790 AORUS ELITE AX",
                                  "2.6 \xC2\xB7 2026-02-27 \xC2\xB7 Supermicro X12STH-F"};
    add(HG_SYSTEM, HEALTH_ALL, HL_FINE, "BIOS", bios[pi]);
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
    proto::Net nt;
    net(pi, start, sl, nt);
    h->onNet(nt);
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
            net(pi, t, sl, nt);
            h->onNet(nt);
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
