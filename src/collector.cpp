#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2ipdef.h>
#include <windows.h>
#include <winternl.h>
#include <winioctl.h>
#include <psapi.h>
#include <iphlpapi.h>
#include <dxgi.h>
#include <d3dkmthk.h>
#include <intrin.h>

#include <algorithm>
#include <cmath>
#include <unordered_map>

#include <mutex>

#include "collector.h"
#include "health.h"
#include "iotrace.h"

#ifndef NT_SUCCESS
#define NT_SUCCESS(s) (((NTSTATUS)(s)) >= 0)
#endif

namespace {

std::string utf8(const wchar_t* w, int len = -1) {
    if (!w) return {};
    if (len < 0) len = static_cast<int>(wcslen(w));
    if (len == 0) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w, len, nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, len, s.data(), n, nullptr, nullptr);
    return s;
}

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\0')) s.pop_back();
    size_t i = 0;
    while (i < s.size() && s[i] == ' ') i++;
    return s.substr(i);
}

std::wstring regString(HKEY root, const wchar_t* key, const wchar_t* value) {
    wchar_t buf[256];
    DWORD cb = sizeof(buf);
    if (RegGetValueW(root, key, value, RRF_RT_REG_SZ, nullptr, buf, &cb) != ERROR_SUCCESS) return {};
    return buf;
}

// ---- undocumented-but-stable ntdll bits ------------------------------------
struct SysProcPerf {   // SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION
    LARGE_INTEGER IdleTime, KernelTime, UserTime, DpcTime, InterruptTime;
    ULONG InterruptCount;
};

struct SysProcInfo {   // SYSTEM_PROCESS_INFORMATION
    ULONG NextEntryOffset;
    ULONG NumberOfThreads;
    LARGE_INTEGER WorkingSetPrivateSize;
    ULONG HardFaultCount;
    ULONG NumberOfThreadsHighWatermark;
    ULONGLONG CycleTime;
    LARGE_INTEGER CreateTime;
    LARGE_INTEGER UserTime;
    LARGE_INTEGER KernelTime;
    UNICODE_STRING ImageName;
    LONG BasePriority;
    HANDLE UniqueProcessId;
    HANDLE InheritedFromUniqueProcessId;
    ULONG HandleCount;
    ULONG SessionId;
    ULONG_PTR UniqueProcessKey;
    SIZE_T PeakVirtualSize;
    SIZE_T VirtualSize;
    ULONG PageFaultCount;
    SIZE_T PeakWorkingSetSize;
    SIZE_T WorkingSetSize;
    SIZE_T QuotaPeakPagedPoolUsage;
    SIZE_T QuotaPagedPoolUsage;
    SIZE_T QuotaPeakNonPagedPoolUsage;
    SIZE_T QuotaNonPagedPoolUsage;
    SIZE_T PagefileUsage;
    SIZE_T PeakPagefileUsage;
    SIZE_T PrivatePageCount;
    LARGE_INTEGER ReadOperationCount;
    LARGE_INTEGER WriteOperationCount;
    LARGE_INTEGER OtherOperationCount;
    LARGE_INTEGER ReadTransferCount;
    LARGE_INTEGER WriteTransferCount;
    LARGE_INTEGER OtherTransferCount;
};

struct SysMemLists {   // SYSTEM_MEMORY_LIST_INFORMATION, in pages
    ULONG_PTR ZeroPageCount, FreePageCount, ModifiedPageCount, ModifiedNoWritePageCount, BadPageCount;
    ULONG_PTR PageCountByPriority[8];   // the standby list, one count per priority
    ULONG_PTR RepurposedPagesByPriority[8];
    ULONG_PTR ModifiedPageCountPageFile;
};

constexpr ULONG kSystemProcessorPerformanceInformation = 8;
constexpr ULONG kSystemProcessInformation = 5;
constexpr ULONG kSystemMemoryListInformation = 80;
constexpr ULONG kMemoryPurgeStandbyList = 4;   // SYSTEM_MEMORY_LIST_COMMAND

bool enablePrivilege(const wchar_t* name) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return false;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    // AdjustTokenPrivileges succeeds even when the token does not hold the
    // privilege; the last error tells the two apart.
    bool ok = LookupPrivilegeValueW(nullptr, name, &tp.Privileges[0].Luid) &&
              AdjustTokenPrivileges(tok, FALSE, &tp, 0, nullptr, nullptr) && GetLastError() == ERROR_SUCCESS;
    CloseHandle(tok);
    return ok;
}

using NtQsiEx = NTSTATUS(NTAPI*)(ULONG, PVOID, ULONG, PVOID, ULONG, PULONG);

const char* engineTypeName(DXGK_ENGINE_TYPE t) {
    switch (t) {
        case DXGK_ENGINE_TYPE_3D: return "3D";
        case DXGK_ENGINE_TYPE_VIDEO_DECODE: return "Video Decode";
        case DXGK_ENGINE_TYPE_VIDEO_ENCODE: return "Video Encode";
        case DXGK_ENGINE_TYPE_VIDEO_PROCESSING: return "Video Processing";
        case DXGK_ENGINE_TYPE_SCENE_ASSEMBLY: return "Scene Assembly";
        case DXGK_ENGINE_TYPE_COPY: return "Copy";
        case DXGK_ENGINE_TYPE_OVERLAY: return "Overlay";
        case DXGK_ENGINE_TYPE_CRYPTO: return "Crypto";
        case DXGK_ENGINE_TYPE_VIDEO_CODEC: return "Video Codec";
        default: return nullptr;
    }
}

constexpr uint16_t kQuietPolls = 30;

struct Adapter {
    LUID luid{};
    std::string name;
    uint64_t dedicatedTotal = 0, sharedTotal = 0;
    health::GpuRef pci;   // how to find the same card on the PCI bus
    float load = 0;       // recent peak utilisation; written by the fast thread, glanced at by the health thread
    D3DKMT_HANDLE handle = 0;
    uint32_t nodes = 0, segments = 0;
    std::vector<std::string> engines;
    // fast thread only
    std::vector<int64_t> prevRun, prevQpc;
    std::vector<float> util;
    std::vector<uint16_t> quiet;       // consecutive polls with no activity
    bool primed = false;
    bool perfOk = true;
    float temp = -1, power = -1;
    uint32_t fan = 0;
};

struct Disk {
    HANDLE h = INVALID_HANDLE_VALUE;
    int number = 0;   // as in \\.\PhysicalDriveN
    std::string name;
    int64_t prevRead = 0, prevWrite = 0, prevIdle = 0, prevQuery = 0;
    bool primed = false;
};

struct ProcPrev {
    int64_t createTime = 0;
    int64_t cpuTime = 0;
    int64_t ioBytes = 0;
    std::vector<int64_t> gpuRun;   // flat across adapters/nodes; empty = not a GPU client
    bool seen = false;
};

}  // namespace

struct Collector::Impl {
    double qpcFreq = 1;
    uint32_t ncpu = 0, ncores = 0;
    WORD groups = 1;
    NtQsiEx qsiEx = nullptr;

    // fast state
    int64_t prevQpc = 0;
    uint64_t prevTsc = 0;
    std::vector<ULONG64> idleCycles, prevIdleCycles;
    std::vector<SysProcPerf> perf, prevPerf;
    std::vector<float> tickCores;
    bool cyclesOk = true;
    int cycleMismatch = 0;
    bool primed = false;
    int64_t lastPerfQuery = 0;
    double timing[5]{};   // cumulative seconds after cpu, mem, gpu, disk, net
    uint32_t tick = 0;
    uint32_t dormantStride = 10;

    std::vector<Adapter> adapters;
    uint32_t totalNodes = 0;
    std::vector<Disk> disks;

    std::vector<NET_LUID> nics;
    int64_t lastNicScan = 0;
    uint64_t prevRx = 0, prevTx = 0;
    bool netPrimed = false;

    // health state (its own thread); the slow thread leaves it a note of who is retransmitting
    health::Probe health;
    std::mutex retransMu;
    std::unordered_map<std::string, uint64_t> retrans;
    uint64_t retransSeq = 0;

    // slow state
    IoTrace io;
    std::vector<uint8_t> procBuf;
    std::unordered_map<uint32_t, ProcPrev> procs;
    int64_t slowPrevQpc = 0;

    int64_t qpc() const {
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        return q.QuadPart;
    }

    void initCpu() {
        groups = GetActiveProcessorGroupCount();
        ncpu = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        DWORD len = 0;
        GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
        std::vector<uint8_t> buf(len);
        if (GetLogicalProcessorInformationEx(
                RelationProcessorCore,
                reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len)) {
            for (DWORD off = 0; off < len;) {
                auto* e = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + off);
                ncores++;
                off += e->Size;
            }
        }
        if (!ncores) ncores = ncpu;
        qsiEx = reinterpret_cast<NtQsiEx>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformationEx"));
        idleCycles.assign(ncpu, 0);
        prevIdleCycles.assign(ncpu, 0);
        perf.assign(ncpu, SysProcPerf{});
        prevPerf.assign(ncpu, SysProcPerf{});
        tickCores.assign(ncpu, 0.f);
    }

    void readCpu() {
        uint32_t off = 0;
        for (WORD g = 0; g < groups && off < ncpu; g++) {
            DWORD n = GetActiveProcessorCount(g);
            if (off + n > ncpu) n = ncpu - off;
            ULONG cb = n * sizeof(ULONG64);
            if (!QueryIdleProcessorCycleTimeEx(g, &cb, idleCycles.data() + off)) cyclesOk = false;
            ULONG ret = 0;
            NTSTATUS st;
            if (qsiEx && groups > 1) {
                USHORT grp = g;
                st = qsiEx(kSystemProcessorPerformanceInformation, &grp, sizeof(grp), perf.data() + off,
                           n * sizeof(SysProcPerf), &ret);
            } else {
                st = NtQuerySystemInformation(
                    static_cast<SYSTEM_INFORMATION_CLASS>(kSystemProcessorPerformanceInformation),
                    perf.data() + off, n * sizeof(SysProcPerf), &ret);
            }
            (void)st;
            off += n;
        }
    }

    void initGpu() {
        IDXGIFactory1* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) return;
        IDXGIAdapter1* a = nullptr;
        for (UINT i = 0; factory->EnumAdapters1(i, &a) == S_OK; i++) {
            DXGI_ADAPTER_DESC1 desc{};
            a->GetDesc1(&desc);
            a->Release();
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;

            Adapter ad;
            ad.luid = desc.AdapterLuid;
            ad.name = utf8(desc.Description);
            ad.dedicatedTotal = desc.DedicatedVideoMemory;
            ad.sharedTotal = desc.SharedSystemMemory;
            ad.pci = {desc.VendorId, desc.DeviceId, desc.SubSysId, desc.Revision, desc.DedicatedVideoMemory};

            D3DKMT_QUERYSTATISTICS qs{};
            qs.Type = D3DKMT_QUERYSTATISTICS_ADAPTER;
            qs.AdapterLuid = ad.luid;
            if (!NT_SUCCESS(D3DKMTQueryStatistics(&qs))) continue;
            ad.nodes = qs.QueryResult.AdapterInformation.NodeCount;
            ad.segments = qs.QueryResult.AdapterInformation.NbSegments;
            if (ad.nodes == 0 || ad.nodes > 256) continue;

            bool dup = false;
            for (auto& o : adapters)
                if (o.luid.LowPart == ad.luid.LowPart && o.luid.HighPart == ad.luid.HighPart) dup = true;
            if (dup) continue;

            D3DKMT_OPENADAPTERFROMLUID open{};
            open.AdapterLuid = ad.luid;
            if (NT_SUCCESS(D3DKMTOpenAdapterFromLuid(&open))) ad.handle = open.hAdapter;

            // Indirect display adapters (Parsec, RDP, USB docks...) borrow the
            // name and statistics of the GPU that renders for them: skip them.
            if (ad.handle) {
                D3DKMT_ADAPTERTYPE type{};
                D3DKMT_QUERYADAPTERINFO qi{};
                qi.hAdapter = ad.handle;
                qi.Type = KMTQAITYPE_ADAPTERTYPE;
                qi.pPrivateDriverData = &type;
                qi.PrivateDriverDataSize = sizeof(type);
                if (NT_SUCCESS(D3DKMTQueryAdapterInfo(&qi)) &&
                    (type.IndirectDisplayDevice || type.SoftwareDevice || !type.RenderSupported)) {
                    D3DKMT_CLOSEADAPTER c{ad.handle};
                    D3DKMTCloseAdapter(&c);
                    continue;
                }
            }

            for (uint32_t n = 0; n < ad.nodes; n++) {
                std::string nm;
                if (ad.handle) {
                    D3DKMT_NODEMETADATA md{};
                    md.NodeOrdinalAndAdapterIndex = MAKELONG(n, 0);
                    D3DKMT_QUERYADAPTERINFO qi{};
                    qi.hAdapter = ad.handle;
                    qi.Type = KMTQAITYPE_NODEMETADATA;
                    qi.pPrivateDriverData = &md;
                    qi.PrivateDriverDataSize = sizeof(md);
                    if (NT_SUCCESS(D3DKMTQueryAdapterInfo(&qi))) {
                        if (const char* t = engineTypeName(md.NodeData.EngineType)) {
                            nm = t;
                        } else {
                            md.NodeData.FriendlyName[DXGK_MAX_METADATA_NAME_LENGTH - 1] = 0;
                            nm = trim(utf8(md.NodeData.FriendlyName));
                        }
                    }
                }
                if (nm.empty()) nm = "Engine " + std::to_string(n);
                ad.engines.push_back(nm);
            }
            ad.prevRun.assign(ad.nodes, 0);
            ad.prevQpc.assign(ad.nodes, 0);
            ad.util.assign(ad.nodes, 0.f);
            ad.quiet.assign(ad.nodes, 0);
            totalNodes += ad.nodes;
            adapters.push_back(std::move(ad));
        }
        factory->Release();
    }

    void initDisks() {
        // drive letters per physical disk
        std::string letters[64];
        DWORD mask = GetLogicalDrives();
        for (int i = 0; i < 26; i++) {
            if (!(mask & (1u << i))) continue;
            wchar_t root[] = {wchar_t(L'A' + i), L':', L'\\', 0};
            if (GetDriveTypeW(root) != DRIVE_FIXED) continue;
            wchar_t path[] = {L'\\', L'\\', L'.', L'\\', wchar_t(L'A' + i), L':', 0};
            HANDLE h = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) continue;
            uint8_t buf[512];
            DWORD ret = 0;
            if (DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0, buf, sizeof(buf), &ret, nullptr)) {
                auto* ext = reinterpret_cast<VOLUME_DISK_EXTENTS*>(buf);
                for (DWORD k = 0; k < ext->NumberOfDiskExtents && k < 8; k++) {
                    DWORD dn = ext->Extents[k].DiskNumber;
                    if (dn < 64) {
                        if (!letters[dn].empty()) letters[dn] += ' ';
                        letters[dn] += char('A' + i);
                        letters[dn] += ':';
                    }
                }
            }
            CloseHandle(h);
        }

        for (int n = 0; n < 64; n++) {
            wchar_t path[64];
            swprintf_s(path, L"\\\\.\\PhysicalDrive%d", n);
            HANDLE h = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) continue;
            DISK_PERFORMANCE dp{};
            DWORD ret = 0;
            if (!DeviceIoControl(h, IOCTL_DISK_PERFORMANCE, nullptr, 0, &dp, sizeof(dp), &ret, nullptr)) {
                CloseHandle(h);
                continue;
            }
            Disk d;
            d.h = h;
            d.number = n;
            std::string model;
            STORAGE_PROPERTY_QUERY q{};
            q.PropertyId = StorageDeviceProperty;
            q.QueryType = PropertyStandardQuery;
            uint8_t buf[1024]{};
            if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), buf, sizeof(buf) - 1, &ret, nullptr)) {
                auto* sd = reinterpret_cast<STORAGE_DEVICE_DESCRIPTOR*>(buf);
                if (sd->ProductIdOffset && sd->ProductIdOffset < sizeof(buf))
                    model = trim(reinterpret_cast<char*>(buf) + sd->ProductIdOffset);
            }
            d.name = "Disk " + std::to_string(n);
            if (!model.empty()) d.name += " \xC2\xB7 " + model;
            if (!letters[n].empty()) d.name += " (" + letters[n] + ")";
            disks.push_back(std::move(d));
        }
    }

    void scanNics() {
        nics.clear();
        PMIB_IF_TABLE2 tbl = nullptr;
        if (GetIfTable2(&tbl) != NO_ERROR || !tbl) return;
        for (ULONG i = 0; i < tbl->NumEntries; i++) {
            const MIB_IF_ROW2& r = tbl->Table[i];
            if (!r.InterfaceAndOperStatusFlags.HardwareInterface) continue;
            if (r.InterfaceAndOperStatusFlags.FilterInterface) continue;
            if (r.OperStatus != IfOperStatusUp) continue;
            nics.push_back(r.InterfaceLuid);
        }
        FreeMibTable(tbl);
    }
};

Collector::Collector() : d(new Impl) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    d->qpcFreq = static_cast<double>(f.QuadPart);
    d->initCpu();
    d->initGpu();
    d->initDisks();
    d->scanNics();
    d->lastNicScan = d->qpc();
}

Collector::~Collector() {
    for (auto& a : d->adapters) {
        if (a.handle) {
            D3DKMT_CLOSEADAPTER c{a.handle};
            D3DKMTCloseAdapter(&c);
        }
    }
    for (auto& k : d->disks)
        if (k.h != INVALID_HANDLE_VALUE) CloseHandle(k.h);
}

const std::vector<float>& Collector::tickCores() const { return d->tickCores; }
bool Collector::usingCycles() const { return d->cyclesOk; }
const double* Collector::timings() const { return d->timing; }

proto::Hello Collector::hello() const {
    proto::Hello h;
    wchar_t name[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD n = MAX_COMPUTERNAME_LENGTH + 1;
    if (GetComputerNameW(name, &n)) h.host = utf8(name, n);

    const wchar_t* cv = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    std::wstring product = regString(HKEY_LOCAL_MACHINE, cv, L"ProductName");
    std::wstring display = regString(HKEY_LOCAL_MACHINE, cv, L"DisplayVersion");
    std::wstring build = regString(HKEY_LOCAL_MACHINE, cv, L"CurrentBuildNumber");
    if (_wtoi(build.c_str()) >= 22000) {
        size_t p = product.find(L"Windows 10");
        if (p != std::wstring::npos) product.replace(p, 10, L"Windows 11");
    }
    h.os = utf8(product.c_str());
    if (!display.empty()) h.os += " " + utf8(display.c_str());
    if (!build.empty()) h.os += " (" + utf8(build.c_str()) + ")";

    h.cpu = trim(utf8(regString(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                                L"ProcessorNameString")
                          .c_str()));
    h.logical = d->ncpu;
    h.cores = d->ncores;
    MEMORYSTATUSEX ms{sizeof(ms)};
    GlobalMemoryStatusEx(&ms);
    h.ramTotal = ms.ullTotalPhys;
    for (auto& a : d->adapters) {
        proto::GpuInfo g;
        g.name = a.name;
        g.dedicatedTotal = a.dedicatedTotal;
        g.sharedTotal = a.sharedTotal;
        g.engines = a.engines;
        h.gpus.push_back(std::move(g));
    }
    for (auto& k : d->disks) h.disks.push_back(k.name);
    return h;
}

void Collector::sampleFast(proto::Fast& out) {
    Impl& s = *d;
    int64_t now = s.qpc();
    uint64_t tsc = __rdtsc();
    s.readCpu();
    double dt = s.primed ? (now - s.prevQpc) / s.qpcFreq : 0.0;
    double dTsc = static_cast<double>(tsc - s.prevTsc);

    out.tUs = static_cast<uint64_t>(now * (1e6 / s.qpcFreq));
    s.tick++;
    if (dt > 0) s.dormantStride = static_cast<uint32_t>(std::clamp(1.0 / dt, 2.0, 50.0));

    // ---- CPU ----
    out.cores.assign(s.ncpu, 0.f);
    double busyTicks = 0, kernelTicks = 0, totalTicks = 0, sumCycle = 0, sumTick = 0;
    if (s.primed && dt > 0) {
        for (uint32_t i = 0; i < s.ncpu; i++) {
            double idle = double(s.perf[i].IdleTime.QuadPart - s.prevPerf[i].IdleTime.QuadPart);
            double kern = double(s.perf[i].KernelTime.QuadPart - s.prevPerf[i].KernelTime.QuadPart);  // includes idle
            double user = double(s.perf[i].UserTime.QuadPart - s.prevPerf[i].UserTime.QuadPart);
            double total = kern + user;
            double tick = total > 0 ? std::clamp(1.0 - idle / total, 0.0, 1.0) : 0.0;
            s.tickCores[i] = static_cast<float>(tick * 100.0);
            busyTicks += std::max(0.0, total - idle);
            kernelTicks += std::max(0.0, kern - idle);
            totalTicks += total;
            sumTick += tick;

            double cyc = tick;
            if (s.cyclesOk && dTsc > 0) {
                double idleCyc = static_cast<double>(s.idleCycles[i] - s.prevIdleCycles[i]);
                cyc = std::clamp(1.0 - idleCyc / dTsc, 0.0, 1.0);
            }
            sumCycle += cyc;
            out.cores[i] = static_cast<float>(cyc * 100.0);
        }
        // The cycle counters are the precise source. If they persistently
        // disagree with the kernel's own accounting (e.g. an odd hypervisor
        // clock), fall back to the tick-based numbers.
        if (s.cyclesOk) {
            double diff = std::fabs(sumCycle - sumTick) / s.ncpu;
            if (diff > 0.30 && dt > 0.2) s.cycleMismatch++; else if (s.cycleMismatch > 0) s.cycleMismatch--;
            if (s.cycleMismatch > 8) s.cyclesOk = false;
        }
        out.cpu = static_cast<float>(sumCycle / s.ncpu * 100.0);
        out.cpuKernel = busyTicks > 0 ? static_cast<float>(out.cpu * std::min(1.0, kernelTicks / busyTicks)) : 0.f;
    }

    s.timing[0] = (s.qpc() - now) / s.qpcFreq;

    // ---- memory ----
    PERFORMANCE_INFORMATION pi{sizeof(pi)};
    if (GetPerformanceInfo(&pi, sizeof(pi))) {
        uint64_t page = pi.PageSize;
        out.memTotal = pi.PhysicalTotal * page;
        out.memAvail = pi.PhysicalAvailable * page;
        out.commitUsed = pi.CommitTotal * page;
        out.commitLimit = pi.CommitLimit * page;
        out.cached = pi.SystemCache * page;
    }
    s.timing[1] = (s.qpc() - now) / s.qpcFreq;

    // ---- GPU ----
    bool queryPerf = (now - s.lastPerfQuery) / s.qpcFreq >= 0.5;
    if (queryPerf) s.lastPerfQuery = now;
    out.gpus.resize(s.adapters.size());
    for (size_t ai = 0; ai < s.adapters.size(); ai++) {
        Adapter& a = s.adapters[ai];
        proto::GpuSample& g = out.gpus[ai];
        g = proto::GpuSample{};
        g.engines.assign(a.nodes, 0.f);
        // Each node query calls into the display driver (0.1-0.8 ms apiece), so
        // only engines that have been busy recently are read every sample;
        // dormant ones are revisited round-robin about once a second.
        for (uint32_t n = 0; n < a.nodes; n++) {
            bool due = !a.primed || a.quiet[n] < kQuietPolls || (n % s.dormantStride) == (s.tick % s.dormantStride);
            if (due) {
                D3DKMT_QUERYSTATISTICS qs{};
                qs.Type = D3DKMT_QUERYSTATISTICS_NODE;
                qs.AdapterLuid = a.luid;
                qs.QueryNode.NodeId = n;
                if (NT_SUCCESS(D3DKMTQueryStatistics(&qs))) {
                    int64_t run = qs.QueryResult.NodeInformation.GlobalInformation.RunningTime.QuadPart;
                    double ndt = (now - a.prevQpc[n]) / s.qpcFreq;
                    if (a.primed && ndt > 0) {
                        double pct = (run - a.prevRun[n]) / (ndt * 1e7) * 100.0;
                        a.util[n] = static_cast<float>(std::clamp(pct, 0.0, 100.0));
                    }
                    if (run != a.prevRun[n]) a.quiet[n] = 0; else if (a.quiet[n] < 0xFFFF) a.quiet[n]++;
                    a.prevRun[n] = run;
                    a.prevQpc[n] = now;
                }
            }
            g.engines[n] = a.util[n];
            g.util = std::max(g.util, a.util[n]);
        }
        a.primed = true;
        a.load = std::max(g.util, a.load * 0.98f);
        for (uint32_t sgi = 0; sgi < a.segments; sgi++) {
            D3DKMT_QUERYSTATISTICS qs{};
            qs.Type = D3DKMT_QUERYSTATISTICS_SEGMENT;
            qs.AdapterLuid = a.luid;
            qs.QuerySegment.SegmentId = sgi;
            if (!NT_SUCCESS(D3DKMTQueryStatistics(&qs))) continue;
            uint64_t bytes = qs.QueryResult.SegmentInformation.BytesResident;
            if (qs.QueryResult.SegmentInformation.Aperture) g.sharedUsed += bytes; else g.dedicatedUsed += bytes;
        }
        if (queryPerf && a.handle && a.perfOk) {
            D3DKMT_ADAPTER_PERFDATA pd{};
            D3DKMT_QUERYADAPTERINFO qi{};
            qi.hAdapter = a.handle;
            qi.Type = KMTQAITYPE_ADAPTERPERFDATA;
            qi.pPrivateDriverData = &pd;
            qi.PrivateDriverDataSize = sizeof(pd);
            if (NT_SUCCESS(D3DKMTQueryAdapterInfo(&qi))) {
                a.temp = pd.Temperature ? pd.Temperature / 10.f : -1.f;
                a.power = pd.Power ? pd.Power / 10.f : -1.f;
                a.fan = pd.FanRPM;
            } else {
                a.perfOk = false;
            }
        }
        g.temp = a.temp;
        g.power = a.power;
        g.fanRpm = a.fan;
    }

    s.timing[2] = (s.qpc() - now) / s.qpcFreq;

    // ---- disks ----
    out.disks.resize(s.disks.size());
    for (size_t i = 0; i < s.disks.size(); i++) {
        Disk& k = s.disks[i];
        proto::DiskSample& o = out.disks[i];
        o = proto::DiskSample{};
        DISK_PERFORMANCE dp{};
        DWORD ret = 0;
        if (!DeviceIoControl(k.h, IOCTL_DISK_PERFORMANCE, nullptr, 0, &dp, sizeof(dp), &ret, nullptr)) continue;
        if (k.primed && dt > 0) {
            o.readBps = static_cast<float>(std::max<int64_t>(0, dp.BytesRead.QuadPart - k.prevRead) / dt);
            o.writeBps = static_cast<float>(std::max<int64_t>(0, dp.BytesWritten.QuadPart - k.prevWrite) / dt);
            double dq = double(dp.QueryTime.QuadPart - k.prevQuery);
            double di = double(dp.IdleTime.QuadPart - k.prevIdle);
            if (dq > 0) o.active = static_cast<float>(std::clamp(1.0 - di / dq, 0.0, 1.0) * 100.0);
        }
        k.prevRead = dp.BytesRead.QuadPart;
        k.prevWrite = dp.BytesWritten.QuadPart;
        k.prevIdle = dp.IdleTime.QuadPart;
        k.prevQuery = dp.QueryTime.QuadPart;
        k.primed = true;
    }

    s.timing[3] = (s.qpc() - now) / s.qpcFreq;

    // ---- network ----
    if ((now - s.lastNicScan) / s.qpcFreq > 10.0) {
        // Adapter set may have changed; rescan and re-prime so the totals
        // do not jump when an interface appears or disappears.
        s.scanNics();
        s.lastNicScan = now;
        s.netPrimed = false;
    }
    uint64_t rx = 0, tx = 0;
    for (const NET_LUID& luid : s.nics) {
        MIB_IF_ROW2 row{};
        row.InterfaceLuid = luid;
        if (GetIfEntry2(&row) == NO_ERROR) {
            rx += row.InOctets;
            tx += row.OutOctets;
        }
    }
    if (s.netPrimed && dt > 0 && rx >= s.prevRx && tx >= s.prevTx) {
        out.netRx = static_cast<float>((rx - s.prevRx) / dt);
        out.netTx = static_cast<float>((tx - s.prevTx) / dt);
    } else {
        out.netRx = out.netTx = 0;
    }
    s.prevRx = rx;
    s.prevTx = tx;
    s.netPrimed = true;
    s.timing[4] = (s.qpc() - now) / s.qpcFreq;

    s.prevQpc = now;
    s.prevTsc = tsc;
    s.prevIdleCycles = s.idleCycles;
    s.prevPerf = s.perf;
    s.primed = true;
}

void Collector::sampleSlow(proto::Slow& out) {
    Impl& s = *d;
    out = proto::Slow{};
    out.uptimeMs = GetTickCount64();

    PERFORMANCE_INFORMATION pi{sizeof(pi)};
    if (GetPerformanceInfo(&pi, sizeof(pi))) {
        out.nproc = pi.ProcessCount;
        out.nthreads = pi.ThreadCount;
        out.nhandles = pi.HandleCount;
    }

    // ---- what physical memory is doing ----
    out.canPurge = canPurgeStandby() ? 1 : 0;   // also turns on the privilege the query below is checked against
    SysMemLists ml{};
    if (NtQuerySystemInformation(static_cast<SYSTEM_INFORMATION_CLASS>(kSystemMemoryListInformation), &ml, sizeof(ml),
                                 nullptr) >= 0) {
        uint64_t page = pi.PageSize ? pi.PageSize : 4096, standby = 0;
        for (ULONG_PTR n : ml.PageCountByPriority) standby += n;
        out.memLists = 1;
        out.memStandby = standby * page;
        out.memModified = (uint64_t(ml.ModifiedPageCount) + ml.ModifiedNoWritePageCount) * page;
        out.memFree = (uint64_t(ml.ZeroPageCount) + ml.FreePageCount) * page;
    }

    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; i++) {
        if (!(mask & (1u << i))) continue;
        wchar_t root[] = {wchar_t(L'A' + i), L':', L'\\', 0};
        if (GetDriveTypeW(root) != DRIVE_FIXED) continue;
        ULARGE_INTEGER freeB{}, totalB{};
        if (!GetDiskFreeSpaceExW(root, nullptr, &totalB, &freeB)) continue;
        proto::Volume v;
        v.name = std::string(1, char('A' + i)) + ":";
        v.total = totalB.QuadPart;
        v.free = freeB.QuadPart;
        out.vols.push_back(std::move(v));
    }

    if (s.procBuf.empty()) s.procBuf.resize(1 << 20);
    ULONG ret = 0;
    NTSTATUS st;
    for (;;) {
        st = NtQuerySystemInformation(static_cast<SYSTEM_INFORMATION_CLASS>(kSystemProcessInformation),
                                      s.procBuf.data(), static_cast<ULONG>(s.procBuf.size()), &ret);
        if (st == static_cast<NTSTATUS>(0xC0000004L)) {   // STATUS_INFO_LENGTH_MISMATCH
            s.procBuf.resize(std::max<size_t>(s.procBuf.size() * 2, ret + (64 << 10)));
            continue;
        }
        break;
    }
    if (!NT_SUCCESS(st)) return;

    int64_t now = s.qpc();
    double dt = s.slowPrevQpc ? (now - s.slowPrevQpc) / s.qpcFreq : 0.0;
    s.slowPrevQpc = now;

    IoWindow io;
    bool haveIo = s.io.latest(io);
    out.ioTrace = s.io.status();
    for (auto& f : io.files) {
        proto::FileIo o;
        o.pid = f.pid;
        o.readBps = static_cast<float>(f.read / io.seconds);
        o.writeBps = static_cast<float>(f.written / io.seconds);
        o.path = f.path;
        out.files.push_back(std::move(o));
    }

    for (auto& kv : s.procs) kv.second.seen = false;

    const uint8_t* p = s.procBuf.data();
    for (;;) {
        const SysProcInfo* pi2 = reinterpret_cast<const SysProcInfo*>(p);
        uint32_t pid = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pi2->UniqueProcessId));
        if (pid != 0) {
            proto::Proc pr;
            pr.pid = pid;
            pr.threads = pi2->NumberOfThreads;
            pr.mem = static_cast<uint64_t>(pi2->WorkingSetPrivateSize.QuadPart);
            if (pi2->ImageName.Buffer && pi2->ImageName.Length)
                pr.name = utf8(pi2->ImageName.Buffer, pi2->ImageName.Length / sizeof(wchar_t));
            else
                pr.name = pid == 4 ? "System" : "?";

            int64_t cpuTime = pi2->UserTime.QuadPart + pi2->KernelTime.QuadPart;
            int64_t ioBytes = pi2->ReadTransferCount.QuadPart + pi2->WriteTransferCount.QuadPart;

            ProcPrev& prev = s.procs[pid];
            bool same = prev.createTime == pi2->CreateTime.QuadPart && prev.createTime != 0;
            if (!same) {
                prev = ProcPrev{};
                prev.createTime = pi2->CreateTime.QuadPart;
            } else if (dt > 0) {
                pr.cpu = static_cast<float>(
                    std::clamp((cpuTime - prev.cpuTime) / (dt * 1e7 * s.ncpu) * 100.0, 0.0, 100.0));
                pr.ioBps = static_cast<float>(std::max<int64_t>(0, ioBytes - prev.ioBytes) / dt);
            }
            if (haveIo) {
                auto it = io.procs.find(pid);
                if (it != io.procs.end()) {
                    pr.netBps = static_cast<float>((it->second.netSent + it->second.netReceived) / io.seconds);
                    if (it->second.retransmits && io.seq != s.retransSeq) {
                        std::lock_guard<std::mutex> lk(s.retransMu);
                        s.retrans[pr.name] += it->second.retransmits;
                    }
                }
            }
            prev.cpuTime = cpuTime;
            prev.ioBytes = ioBytes;
            prev.seen = true;

            // ---- per-process GPU: running time on each engine it has a context on ----
            if (s.totalNodes && pid != 4) {
                HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
                if (h) {
                    bool client = false;
                    float best = 0;
                    uint32_t flat = 0;
                    for (Adapter& a : s.adapters) {
                        D3DKMT_QUERYSTATISTICS qa{};
                        qa.Type = D3DKMT_QUERYSTATISTICS_PROCESS_ADAPTER;
                        qa.AdapterLuid = a.luid;
                        qa.hProcess = h;
                        if (!NT_SUCCESS(D3DKMTQueryStatistics(&qa)) ||
                            qa.QueryResult.ProcessAdapterInformation.NodeCount == 0) {
                            flat += a.nodes;
                            continue;
                        }
                        client = true;
                        if (prev.gpuRun.size() != s.totalNodes) prev.gpuRun.assign(s.totalNodes, -1);
                        for (uint32_t n = 0; n < a.nodes; n++, flat++) {
                            D3DKMT_QUERYSTATISTICS qs{};
                            qs.Type = D3DKMT_QUERYSTATISTICS_PROCESS_NODE;
                            qs.AdapterLuid = a.luid;
                            qs.hProcess = h;
                            qs.QueryProcessNode.NodeId = n;
                            if (!NT_SUCCESS(D3DKMTQueryStatistics(&qs))) continue;
                            int64_t run = qs.QueryResult.ProcessNodeInformation.RunningTime.QuadPart;
                            if (prev.gpuRun[flat] >= 0 && dt > 0) {
                                float pct = static_cast<float>(
                                    std::clamp((run - prev.gpuRun[flat]) / (dt * 1e7) * 100.0, 0.0, 100.0));
                                best = std::max(best, pct);
                            }
                            prev.gpuRun[flat] = run;
                        }
                    }
                    if (!client) prev.gpuRun.clear();
                    pr.gpu = best;
                    CloseHandle(h);
                }
            }
            out.procs.push_back(std::move(pr));
        }
        if (!pi2->NextEntryOffset) break;
        p += pi2->NextEntryOffset;
    }

    for (auto it = s.procs.begin(); it != s.procs.end();) {
        if (!it->second.seen) it = s.procs.erase(it); else ++it;
    }
    if (haveIo) s.retransSeq = io.seq;   // each window's retransmits are counted once
}

void Collector::sampleHealth(proto::Health& out) {
    Impl& s = *d;
    health::Context ctx;
    for (auto& a : s.adapters) {
        ctx.gpus.push_back(a.pci);
        ctx.gpus.back().busy = a.load >= 30.f;
    }
    for (auto& k : s.disks) ctx.disks.push_back(k.number);
    {
        std::lock_guard<std::mutex> lk(s.retransMu);
        for (auto& kv : s.retrans)
            if (kv.second > ctx.topRetransmits) { ctx.topRetransmits = kv.second; ctx.topRetransmitter = kv.first; }
        s.retrans.clear();
    }
    out = proto::Health{};
    s.health.sample(ctx, out);
}

bool Collector::killProcess(uint32_t pid) {
    if (pid == 0 || pid == 4 || pid == GetCurrentProcessId()) return false;
    HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
    if (!h) return false;
    BOOL ok = TerminateProcess(h, 1);
    CloseHandle(h);
    return ok != FALSE;
}

bool Collector::canPurgeStandby() {
    static const bool ok = enablePrivilege(L"SeProfileSingleProcessPrivilege");   // administrators hold it
    return ok;
}

bool Collector::purgeStandby() {
    if (!canPurgeStandby()) return false;
    using NtSsi = NTSTATUS(NTAPI*)(ULONG, PVOID, ULONG);
    auto set = reinterpret_cast<NtSsi>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetSystemInformation"));
    ULONG command = kMemoryPurgeStandbyList;
    return set && set(kSystemMemoryListInformation, &command, sizeof(command)) >= 0;
}
