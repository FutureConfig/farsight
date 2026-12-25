// Farsight wire protocol: shared by the agent (collector side) and the viewer.
// Frames are [magic u32][type u16][version u16][payload length u32][payload].
// Both ends are built from this same header, so the encoding is simply
// little-endian PODs and length-prefixed UTF-8 strings.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace proto {

constexpr uint32_t MAGIC = 0x54485346;   // "FSHT"
constexpr uint16_t VERSION = 9;
constexpr uint32_t MAX_PAYLOAD = 8u << 20;

enum FrameType : uint16_t { F_HELLO = 1, F_FAST = 2, F_SLOW = 3, F_HEALTH = 4, F_NET = 5 };

#pragma pack(push, 1)
struct FrameHdr {
    uint32_t magic;
    uint16_t type;
    uint16_t version;
    uint32_t len;
};
#pragma pack(pop)

struct Writer {
    std::vector<uint8_t> b;
    template <class T> void put(const T& v) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(&v);
        b.insert(b.end(), p, p + sizeof(T));
    }
    void str(const std::string& s) {
        put<uint16_t>(static_cast<uint16_t>(s.size() > 65535 ? 65535 : s.size()));
        b.insert(b.end(), s.begin(), s.begin() + (s.size() > 65535 ? 65535 : s.size()));
    }
    template <class T> void vec(const std::vector<T>& v) {
        put<uint16_t>(static_cast<uint16_t>(v.size()));
        for (const T& x : v) put(x);
    }
};

struct Reader {
    const uint8_t* p;
    const uint8_t* e;
    bool ok = true;
    Reader(const uint8_t* data, size_t n) : p(data), e(data + n) {}
    template <class T> T get() {
        T v{};
        if (!ok || static_cast<size_t>(e - p) < sizeof(T)) { ok = false; return v; }
        memcpy(&v, p, sizeof(T));
        p += sizeof(T);
        return v;
    }
    std::string str() {
        uint16_t n = get<uint16_t>();
        if (!ok || static_cast<size_t>(e - p) < n) { ok = false; return {}; }
        std::string s(reinterpret_cast<const char*>(p), n);
        p += n;
        return s;
    }
    template <class T> std::vector<T> vec() {
        uint16_t n = get<uint16_t>();
        std::vector<T> v;
        if (!ok || static_cast<size_t>(e - p) < n * sizeof(T)) { ok = false; return v; }
        v.resize(n);
        if (n) memcpy(v.data(), p, n * sizeof(T));
        p += n * sizeof(T);
        return v;
    }
};

// ---------------------------------------------------------------- hello ----
struct GpuInfo {
    std::string name;
    uint64_t dedicatedTotal = 0;
    uint64_t sharedTotal = 0;
    std::vector<std::string> engines;   // one per GPU node, e.g. "3D", "Video Decode"
};

struct DiskInfo {
    uint16_t number = 0;       // as in \\.\PhysicalDriveN
    int16_t controller = -1;   // which of Hello::controllers it is attached to, -1 when that is not known
    std::string name;          // "Disk 0 · Samsung 990 PRO (C:)"
};

// What disks are attached to: an NVMe drive's own controller, a SATA, SAS or RAID
// controller, or for a USB drive the USB controller it ends up at.
struct ControllerInfo {
    std::string name;          // "Broadcom MegaRAID SAS 9560-8i"
    std::string where;         // "PCI bus 3, device 0, function 0"
    std::string link;          // "gen3 x8"; empty when it has none, or one that says nothing
    float linkBps = 0;         // what that link carries in practice, bytes/sec; 0 = not known
};

struct Hello {
    std::string host, os, cpu;
    uint32_t logical = 0, cores = 0;
    uint64_t ramTotal = 0;
    uint32_t intervalMs = 0;
    std::vector<GpuInfo> gpus;
    std::vector<DiskInfo> disks;
    std::vector<ControllerInfo> controllers;
};

inline void encode(Writer& w, const Hello& h) {
    w.str(h.host); w.str(h.os); w.str(h.cpu);
    w.put(h.logical); w.put(h.cores); w.put(h.ramTotal); w.put(h.intervalMs);
    w.put<uint16_t>(static_cast<uint16_t>(h.gpus.size()));
    for (auto& g : h.gpus) {
        w.str(g.name); w.put(g.dedicatedTotal); w.put(g.sharedTotal);
        w.put<uint16_t>(static_cast<uint16_t>(g.engines.size()));
        for (auto& e : g.engines) w.str(e);
    }
    w.put<uint16_t>(static_cast<uint16_t>(h.disks.size()));
    for (auto& d : h.disks) { w.put(d.number); w.put(d.controller); w.str(d.name); }
    w.put<uint16_t>(static_cast<uint16_t>(h.controllers.size()));
    for (auto& c : h.controllers) { w.str(c.name); w.str(c.where); w.str(c.link); w.put(c.linkBps); }
}

inline bool decode(Reader& r, Hello& h) {
    h.host = r.str(); h.os = r.str(); h.cpu = r.str();
    h.logical = r.get<uint32_t>(); h.cores = r.get<uint32_t>();
    h.ramTotal = r.get<uint64_t>(); h.intervalMs = r.get<uint32_t>();
    uint16_t ng = r.get<uint16_t>();
    h.gpus.clear();
    for (uint16_t i = 0; i < ng && r.ok; i++) {
        GpuInfo g;
        g.name = r.str(); g.dedicatedTotal = r.get<uint64_t>(); g.sharedTotal = r.get<uint64_t>();
        uint16_t ne = r.get<uint16_t>();
        for (uint16_t k = 0; k < ne && r.ok; k++) g.engines.push_back(r.str());
        h.gpus.push_back(std::move(g));
    }
    uint16_t nd = r.get<uint16_t>();
    h.disks.clear();
    for (uint16_t i = 0; i < nd && r.ok; i++) {
        DiskInfo d;
        d.number = r.get<uint16_t>(); d.controller = r.get<int16_t>(); d.name = r.str();
        h.disks.push_back(std::move(d));
    }
    uint16_t nc = r.get<uint16_t>();
    h.controllers.clear();
    for (uint16_t i = 0; i < nc && r.ok; i++) {
        ControllerInfo c;
        c.name = r.str(); c.where = r.str(); c.link = r.str(); c.linkBps = r.get<float>();
        h.controllers.push_back(std::move(c));
    }
    return r.ok;
}

// ----------------------------------------------------------------- fast ----
struct GpuSample {
    float util = 0;           // busiest engine, percent
    float temp = -1;          // Celsius, <0 when the driver does not report it
    float power = -1;         // percent of rated power, <0 when not reported
    uint32_t fanRpm = 0;
    uint64_t dedicatedUsed = 0;
    uint64_t sharedUsed = 0;
    std::vector<float> engines;   // percent per node, parallel to GpuInfo::engines
};

struct DiskSample {
    float readBps = 0, writeBps = 0, active = 0;
    float responseMs = -1;   // how long a transfer took on average over the last second or so; <0 = none to measure
};

struct Fast {
    uint64_t tUs = 0;             // agent monotonic clock, microseconds
    float cpu = 0;                // total utilisation, percent
    float cpuKernel = 0;          // kernel share of the total, percent
    std::vector<float> cores;     // per logical processor, percent
    uint64_t memTotal = 0, memAvail = 0, commitUsed = 0, commitLimit = 0, cached = 0;
    std::vector<GpuSample> gpus;
    std::vector<DiskSample> disks;
    float netRx = 0, netTx = 0;   // bytes/sec summed over physical adapters
};

inline void encode(Writer& w, const Fast& f) {
    w.put(f.tUs); w.put(f.cpu); w.put(f.cpuKernel); w.vec(f.cores);
    w.put(f.memTotal); w.put(f.memAvail); w.put(f.commitUsed); w.put(f.commitLimit); w.put(f.cached);
    w.put<uint16_t>(static_cast<uint16_t>(f.gpus.size()));
    for (auto& g : f.gpus) {
        w.put(g.util); w.put(g.temp); w.put(g.power); w.put(g.fanRpm);
        w.put(g.dedicatedUsed); w.put(g.sharedUsed); w.vec(g.engines);
    }
    w.vec(f.disks);
    w.put(f.netRx); w.put(f.netTx);
}

inline bool decode(Reader& r, Fast& f) {
    f.tUs = r.get<uint64_t>(); f.cpu = r.get<float>(); f.cpuKernel = r.get<float>();
    f.cores = r.vec<float>();
    f.memTotal = r.get<uint64_t>(); f.memAvail = r.get<uint64_t>();
    f.commitUsed = r.get<uint64_t>(); f.commitLimit = r.get<uint64_t>(); f.cached = r.get<uint64_t>();
    uint16_t ng = r.get<uint16_t>();
    f.gpus.clear();
    for (uint16_t i = 0; i < ng && r.ok; i++) {
        GpuSample g;
        g.util = r.get<float>(); g.temp = r.get<float>(); g.power = r.get<float>();
        g.fanRpm = r.get<uint32_t>();
        g.dedicatedUsed = r.get<uint64_t>(); g.sharedUsed = r.get<uint64_t>();
        g.engines = r.vec<float>();
        f.gpus.push_back(std::move(g));
    }
    f.disks = r.vec<DiskSample>();
    f.netRx = r.get<float>(); f.netTx = r.get<float>();
    return r.ok;
}

// ----------------------------------------------------------------- slow ----
struct Proc {
    uint32_t pid = 0;
    uint32_t threads = 0;
    float cpu = 0;        // percent of the whole machine
    float gpu = 0;        // percent of the busiest engine it touches
    float ioBps = 0;      // read + write bytes/sec the process asked for (files, pipes)
    float netBps = 0;     // sent + received bytes/sec; only with Slow::ioTrace == 0
    uint64_t mem = 0;     // private working set
    uint64_t gpuMem = 0;  // dedicated video memory it has committed, over every adapter
    float faults = 0;     // hard page faults per second: memory it had to read back from disk
    uint32_t handles = 0;
    std::string name;
    // Who it is. Sent once, when the process is first seen, and again if the
    // services it hosts change: these do not change and a command line is long.
    uint8_t described = 0;
    uint32_t parent = 0;      // process id it was started by (which may be gone, or reused)
    uint64_t started = 0;     // Unix seconds, by this machine's clock (see Slow::clock)
    std::string user;         // "name" or "DOMAIN\name"; empty when Windows would not say
    std::string command;      // the command line, or failing that the path of the program
    std::string services;     // one per line, "name<TAB>display name", for a process that hosts services
};

struct Volume {
    std::string name;     // "C:"
    uint64_t total = 0, free = 0;
};

// A file a disk is being read from or written to right now. A file on several disks has an
// entry for each. What a process moved besides the files listed is added up in entries without
// a path, so that a disk's entries account for everything it did.
struct FileIo {
    uint32_t pid = 0;                    // process whose thread issued the transfer; often System, for cached writes
    int16_t disk = -1;                   // physical drive number, -1 when the trace does not say
    uint32_t more = 0;                   // without a path: how many files these are, 0 = transfers that belong to none
    float readBps = 0, writeBps = 0;     // bytes/sec that reached the disk
    float busy = 0;                      // how many of these transfers were under way, on average: what they took of the disk's time
    std::string path;
};
constexpr uint32_t PID_SEVERAL = 0xFFFFFFFF;   // FileIo::pid of an entry that stands for more than one process

struct Slow {
    uint64_t uptimeMs = 0;
    uint32_t nproc = 0, nthreads = 0, nhandles = 0;
    std::vector<Proc> procs;
    std::vector<Volume> vols;
    uint8_t ioTrace = 2;                 // 0 = files and Proc::netBps are live, 1 = needs an administrator, 2 = unavailable
    std::vector<FileIo> files;           // busiest first
    // What physical memory is doing, in bytes. In use is the rest of Fast::memTotal.
    uint8_t memLists = 0;                // 1 = the three figures below are live
    uint8_t canPurge = 0;                // 1 = this collector is allowed to empty the standby list
    uint64_t memStandby = 0;             // cached file data and trimmed pages: handed out the moment anything asks
    uint64_t memModified = 0;            // waiting to be written to disk before it can be reused
    uint64_t memFree = 0;                // holds nothing (free and zeroed pages)
    float hardFaults = 0;                // hard page faults per second, all processes together
    uint64_t clock = 0;                  // Unix seconds on this machine, to age Proc::started against
};

inline void encode(Writer& w, const Slow& s) {
    w.put(s.uptimeMs); w.put(s.nproc); w.put(s.nthreads); w.put(s.nhandles);
    w.put<uint32_t>(static_cast<uint32_t>(s.procs.size()));
    for (auto& p : s.procs) {
        w.put(p.pid); w.put(p.threads); w.put(p.cpu); w.put(p.gpu); w.put(p.ioBps); w.put(p.netBps); w.put(p.mem);
        w.put(p.gpuMem); w.put(p.faults); w.put(p.handles);
        w.str(p.name);
        w.put(p.described);
        if (p.described) {
            w.put(p.parent); w.put(p.started);
            w.str(p.user); w.str(p.command); w.str(p.services);
        }
    }
    w.put<uint16_t>(static_cast<uint16_t>(s.vols.size()));
    for (auto& v : s.vols) { w.str(v.name); w.put(v.total); w.put(v.free); }
    w.put(s.ioTrace);
    w.put<uint16_t>(static_cast<uint16_t>(s.files.size()));
    for (auto& f : s.files) {
        w.put(f.pid); w.put(f.disk); w.put(f.more); w.put(f.readBps); w.put(f.writeBps); w.put(f.busy);
        w.str(f.path);
    }
    w.put(s.memLists); w.put(s.canPurge); w.put(s.memStandby); w.put(s.memModified); w.put(s.memFree);
    w.put(s.hardFaults); w.put(s.clock);
}

inline bool decode(Reader& r, Slow& s) {
    s.uptimeMs = r.get<uint64_t>(); s.nproc = r.get<uint32_t>();
    s.nthreads = r.get<uint32_t>(); s.nhandles = r.get<uint32_t>();
    uint32_t np = r.get<uint32_t>();
    s.procs.clear();
    for (uint32_t i = 0; i < np && r.ok; i++) {
        Proc p;
        p.pid = r.get<uint32_t>(); p.threads = r.get<uint32_t>();
        p.cpu = r.get<float>(); p.gpu = r.get<float>(); p.ioBps = r.get<float>(); p.netBps = r.get<float>();
        p.mem = r.get<uint64_t>();
        p.gpuMem = r.get<uint64_t>(); p.faults = r.get<float>(); p.handles = r.get<uint32_t>();
        p.name = r.str();
        p.described = r.get<uint8_t>();
        if (p.described) {
            p.parent = r.get<uint32_t>(); p.started = r.get<uint64_t>();
            p.user = r.str(); p.command = r.str(); p.services = r.str();
        }
        s.procs.push_back(std::move(p));
    }
    uint16_t nv = r.get<uint16_t>();
    s.vols.clear();
    for (uint16_t i = 0; i < nv && r.ok; i++) {
        Volume v;
        v.name = r.str(); v.total = r.get<uint64_t>(); v.free = r.get<uint64_t>();
        s.vols.push_back(std::move(v));
    }
    s.ioTrace = r.get<uint8_t>();
    uint16_t nf = r.get<uint16_t>();
    s.files.clear();
    for (uint16_t i = 0; i < nf && r.ok; i++) {
        FileIo f;
        f.pid = r.get<uint32_t>(); f.disk = r.get<int16_t>(); f.more = r.get<uint32_t>();
        f.readBps = r.get<float>(); f.writeBps = r.get<float>(); f.busy = r.get<float>();
        f.path = r.str();
        s.files.push_back(std::move(f));
    }
    s.memLists = r.get<uint8_t>(); s.canPurge = r.get<uint8_t>();
    s.memStandby = r.get<uint64_t>(); s.memModified = r.get<uint64_t>(); s.memFree = r.get<uint64_t>();
    s.hardFaults = r.get<float>(); s.clock = r.get<uint64_t>();
    return r.ok;
}

// ------------------------------------------------------------------ net ----
// Every TCP connection, and every port something is listening on, with the
// process that owns it. Windows hands this list to anyone; how much each one
// is carrying comes from the same trace as the files view (Slow::ioTrace).
enum ConnState : uint8_t { CS_LISTEN, CS_OPEN, CS_OPENING, CS_CLOSING };

#pragma pack(push, 1)
struct Conn {
    uint8_t udp = 0;          // 0 TCP, 1 UDP (a UDP row is a port a program has bound: state is CS_LISTEN)
    uint8_t v6 = 0;
    uint8_t state = CS_LISTEN;
    uint32_t pid = 0;
    uint16_t localPort = 0, remotePort = 0;
    uint8_t local[16] = {}, remote[16] = {};   // an IPv4 address is the first four bytes
    float rxBps = 0, txBps = 0;                // only with Net::rates
};
#pragma pack(pop)

struct Net {
    uint8_t rates = 0;        // 1 = Conn::rxBps and txBps are measured
    uint32_t dropped = 0;     // rows left out because there were too many to send
    std::vector<Conn> conns;
};

inline void encode(Writer& w, const Net& n) {
    w.put(n.rates); w.put(n.dropped);
    w.vec(n.conns);
}

inline bool decode(Reader& r, Net& n) {
    n.rates = r.get<uint8_t>(); n.dropped = r.get<uint32_t>();
    n.conns = r.vec<Conn>();
    return r.ok;
}

// --------------------------------------------------------------- health ----
// Facts about the hardware that should be boring: link speeds, error counters,
// drive wear, settings that cost performance. The sampler puts them into
// words; the viewer only lays them out, so a new check needs no new field.
enum HealthGroup : uint8_t { HG_SYSTEM, HG_CPU, HG_MEMORY, HG_GPU, HG_STORAGE, HG_NETWORK, HG_USB, HG_COUNT };
enum HealthLevel : uint8_t { HL_FINE, HL_NOTE, HL_WARN, HL_BAD };
constexpr uint8_t HEALTH_ALL = 0xFF;

struct HealthItem {
    uint8_t group = HG_SYSTEM;
    uint8_t index = HEALTH_ALL;   // which GPU or disk, in Hello order, when it is about one of them
    uint8_t level = HL_FINE;
    uint8_t headline = 0;         // 1 = the value belongs in that panel's header (the network link)
    std::string label, value;
    std::string note;             // what it means and what to look at, when it is not fine
    // The facts behind the line, shown while the mouse is over it: one per '\n'-separated line.
    // A line starting '#' is a heading, '!' one that is not fine; leading spaces indent.
    std::string detail;
};

struct Health {
    std::vector<HealthItem> items;
};

inline void encode(Writer& w, const Health& h) {
    w.put<uint16_t>(static_cast<uint16_t>(h.items.size()));
    for (auto& i : h.items) {
        w.put(i.group); w.put(i.index); w.put(i.level); w.put(i.headline);
        w.str(i.label); w.str(i.value); w.str(i.note); w.str(i.detail);
    }
}

inline bool decode(Reader& r, Health& h) {
    uint16_t n = r.get<uint16_t>();
    h.items.clear();
    for (uint16_t k = 0; k < n && r.ok; k++) {
        HealthItem i;
        i.group = r.get<uint8_t>(); i.index = r.get<uint8_t>(); i.level = r.get<uint8_t>(); i.headline = r.get<uint8_t>();
        i.label = r.str(); i.value = r.str(); i.note = r.str(); i.detail = r.str();
        h.items.push_back(std::move(i));
    }
    return r.ok;
}

template <class T>
inline std::vector<uint8_t> frame(FrameType type, const T& body) {
    Writer w;
    w.put(FrameHdr{MAGIC, static_cast<uint16_t>(type), VERSION, 0});
    encode(w, body);
    uint32_t len = static_cast<uint32_t>(w.b.size() - sizeof(FrameHdr));
    memcpy(w.b.data() + offsetof(FrameHdr, len), &len, sizeof(len));
    return std::move(w.b);
}

}  // namespace proto
