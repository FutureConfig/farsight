#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <evntcons.h>
#include <evntrace.h>
#include <tdh.h>

#include <algorithm>
#include <atomic>
#include <cwchar>
#include <mutex>
#include <thread>

#include "iotrace.h"

namespace {

// Classic kernel event classes (the "MOF" providers of the system logger).
const GUID kDiskIo = {0x3d6fa8d4, 0xfe05, 0x11d0, {0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c}};
const GUID kFileIo = {0x90cbdc39, 0x4a3e, 0x11d1, {0x84, 0xf4, 0x00, 0x00, 0xf8, 0x04, 0x64, 0xe3}};
const GUID kTcpIp = {0x9a280ac0, 0xc8e0, 0x11d1, {0x84, 0xe2, 0x00, 0xc0, 0x4f, 0xb9, 0x98, 0xa2}};
const GUID kUdpIp = {0xbf3a50c5, 0xa9c9, 0x4988, {0xa0, 0x05, 0x2d, 0xf0, 0xb7, 0xc8, 0x0f, 0x80}};
const GUID kThread = {0x3d6fa8d1, 0xfe05, 0x11d0, {0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c}};

// Microsoft-Windows-USB-UCX, the USB host controller extension: every USB 3
// controller's transfers pass through it. Keywords: Default (devices coming and
// going), HeadersBusTrace (each transfer's request block, without its data) and
// Rundown (the controllers and devices already there, listed when enabled).
const GUID kUcx = {0x36da592d, 0xe43a, 0x4e28, {0xaf, 0x6f, 0x4b, 0xc5, 0x7c, 0x5a, 0x11, 0xe8}};
const ULONGLONG kUcxKeywords = 0x1 | 0x40 | 0x8000;
// Of its events, only these: controllers (3 listed, 8 arriving), devices (5 listed, 14 arriving,
// 15 leaving), and finished transfers (27 bulk and interrupt, 31 isochronous).
const USHORT kUcxEvents[] = {3, 5, 8, 14, 15, 27, 31};

const wchar_t kPrefix[] = L"Farsight-IO-";
const size_t kMaxFiles = 48;      // files reported per window: the ones that moved the most,
const size_t kMaxPerDisk = 12;    // and these many from every disk
const size_t kMaxRest = 6;        // processes per disk whose other files are added up separately
const size_t kMaxNames = 400000;  // file names remembered before starting over

struct Props {
    EVENT_TRACE_PROPERTIES p;
    wchar_t name[256];
    wchar_t file[4];
};

Props makeProps() {
    Props pr{};
    pr.p.Wnode.BufferSize = sizeof(Props);
    pr.p.LoggerNameOffset = offsetof(Props, name);
    pr.p.LogFileNameOffset = offsetof(Props, file);
    return pr;
}

// A real-time session that reads the system (kernel) providers.
Props sessionProps(uint32_t salt, ULONG flags, ULONG bufferKb, ULONG minBuffers, ULONG maxBuffers) {
    Props pr = makeProps();
    pr.p.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    pr.p.Wnode.ClientContext = 1;   // timestamps from the performance counter
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    // Any GUID that is not another session's.
    pr.p.Wnode.Guid = {salt ^ GetCurrentProcessId(), static_cast<unsigned short>(q.LowPart),
                       static_cast<unsigned short>(q.LowPart >> 16), {0x9c, 0x41, 0x46, 0x53, 0x49, 0x47, 0x48, 0x54}};
    pr.p.LogFileMode = EVENT_TRACE_REAL_TIME_MODE | EVENT_TRACE_SYSTEM_LOGGER_MODE;
    pr.p.EnableFlags = flags;
    pr.p.BufferSize = bufferKb;
    pr.p.MinimumBuffers = minBuffers;
    pr.p.MaximumBuffers = maxBuffers;
    pr.p.FlushTimer = 1;   // seconds: how stale a quiet machine's numbers can be
    return pr;
}

std::wstring g_sessionName;   // this process's session, for shutdown()
std::mutex g_sessionMu;
std::atomic<bool> g_closing{false};

void stopByName(const wchar_t* name) {
    Props pr = makeProps();
    ControlTraceW(0, name, &pr.p, EVENT_TRACE_CONTROL_STOP);
}

bool farsightAlive(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!h) return GetLastError() == ERROR_ACCESS_DENIED;   // exists, but not ours to judge
    bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    if (alive) {
        wchar_t path[1024];
        DWORD n = 1024;
        if (QueryFullProcessImageNameW(h, 0, path, &n)) {
            CharLowerBuffW(path, n);
            alive = wcsstr(path, L"farsight") != nullptr;   // the pid may have been reused
        }
    }
    CloseHandle(h);
    return alive;
}

// A session whose owner was killed keeps running until the next boot. Any
// Farsight that starts later stops the ones left behind.
void stopStale() {
    const ULONG kMax = 64;
    std::vector<Props> all(kMax);
    std::vector<EVENT_TRACE_PROPERTIES*> ptrs(kMax);
    for (ULONG i = 0; i < kMax; i++) {
        all[i] = makeProps();
        ptrs[i] = &all[i].p;
    }
    ULONG count = 0;
    if (QueryAllTracesW(ptrs.data(), kMax, &count) != ERROR_SUCCESS) return;
    for (ULONG i = 0; i < count && i < kMax; i++) {
        const wchar_t* name = all[i].name;
        if (wcsncmp(name, kPrefix, wcslen(kPrefix)) != 0) continue;
        DWORD pid = wcstoul(name + wcslen(kPrefix), nullptr, 10);
        if (pid == GetCurrentProcessId() || !farsightAlive(pid)) stopByName(name);
    }
}

std::string narrow(const wchar_t* s, size_t n) {
    if (!n) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
    std::string out(len, 0);
    WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(n), out.data(), len, nullptr, nullptr);
    return out;
}

// Payload of a file-name event: the file object, then its path.
bool nameEvent(EVENT_RECORD* r, uint64_t& key, std::string& path) {
    if (r->UserDataLength < 8 + 2) return false;
    const uint8_t* d = static_cast<const uint8_t*>(r->UserData);
    memcpy(&key, d, 8);
    const wchar_t* s = reinterpret_cast<const wchar_t*>(d + 8);
    size_t n = 0, cap = (r->UserDataLength - 8) / 2;
    while (n < cap && s[n]) n++;
    path = narrow(s, n);
    return true;
}

// The names of the files that were already open when tracing began: tens of
// thousands, nearly all never asked for. Kept packed (folders stored once,
// entries sorted for binary search) at a fraction of what a map would cost.
struct NameStore {
    struct Entry {
        uint64_t key;
        uint32_t dir, name;   // offsets into the blobs below
    };
    std::vector<Entry> entries;
    std::string dirs, names;                              // NUL-terminated strings, back to back
    std::unordered_map<std::string, uint32_t> dirIds;     // only while loading

    void add(uint64_t key, const std::string& path) {
        size_t cut = path.find_last_of(static_cast<char>(92));   // backslash
        std::string dir = cut == std::string::npos ? std::string() : path.substr(0, cut + 1);
        auto it = dirIds.find(dir);
        if (it == dirIds.end()) {
            it = dirIds.emplace(dir, static_cast<uint32_t>(dirs.size())).first;
            dirs.append(dir.c_str(), dir.size() + 1);
        }
        entries.push_back({key, it->second, static_cast<uint32_t>(names.size())});
        names.append(path.c_str() + dir.size(), path.size() - dir.size() + 1);
    }
    void finish() {
        std::unordered_map<std::string, uint32_t>().swap(dirIds);
        std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.key < b.key; });
        entries.shrink_to_fit();
        dirs.shrink_to_fit();
        names.shrink_to_fit();
    }
    const Entry* find(uint64_t key) const {
        auto it = std::lower_bound(entries.begin(), entries.end(), key, [](const Entry& e, uint64_t k) { return e.key < k; });
        return it != entries.end() && it->key == key && it->name != UINT32_MAX ? &*it : nullptr;
    }
    std::string path(const Entry& e) const { return std::string(dirs.c_str() + e.dir) + (names.c_str() + e.name); }
    void erase(uint64_t key) {
        if (const Entry* e = find(key)) const_cast<Entry*>(e)->name = UINT32_MAX;
    }
};

// A file with transfers in the current window. One that is closed for good before the window is over (a temporary
// file, deleted) keeps its name until then, and stays apart from the next file Windows puts at the same address.
struct FileInUse {
    uint64_t object;
    bool closed = false;
    std::string path;   // once it is closed
};
struct FileKey {
    uint32_t pid;
    int disk;
    uint32_t file;   // place in Impl::inUse
    bool operator==(const FileKey&) const = default;
};
struct FileKeyHash {
    size_t operator()(const FileKey& k) const {
        return std::hash<uint64_t>()((uint64_t(k.file) << 32 | k.pid) ^ uint64_t(uint32_t(k.disk)) << 20);
    }
};
struct Rw {
    uint64_t read = 0, written = 0;
    uint64_t ticks = 0;   // how long the transfers took, added up
};

// Who is talking to whom, as a map key: protocol, family, both ports, both addresses.
struct ConnKey {
    uint8_t b[38] = {};
    bool operator==(const ConnKey& o) const { return memcmp(b, o.b, sizeof(b)) == 0; }
};
struct ConnKeyHash {
    size_t operator()(const ConnKey& k) const {
        uint64_t h = 1469598103934665603ull;
        for (uint8_t c : k.b) h = (h ^ c) * 1099511628211ull;
        return static_cast<size_t>(h);
    }
};
const size_t kMaxConns = 8192;   // conversations followed per window

}  // namespace

struct IoTrace::Impl {
    std::atomic<Status> status{Unavailable};
    TRACEHANDLE session = 0;
    std::wstring name;
    std::thread consumer;
    int64_t freq = 1;

    // ---- consumer thread only ----
    std::unordered_map<uint64_t, std::string> names;   // file object -> device path, for files opened since
    NameStore older;                                   // ... and for the ones that were open already
    std::unordered_map<uint32_t, uint32_t> threads;    // thread id -> process id
    std::unordered_map<uint32_t, IoProc> procs;
    std::unordered_map<FileKey, Rw, FileKeyHash> files;
    std::vector<FileInUse> inUse;
    std::unordered_map<uint64_t, uint32_t> inUseAt;    // file object -> its place there, while it is open
    std::unordered_map<ConnKey, IoConn, ConnKeyHash> conns;
    int64_t winStart = 0;
    std::vector<std::pair<std::string, std::string>> devices;   // "\Device\HarddiskVolume3" -> "C:"
    int64_t devicesAt = 0;
    int diskTid = -2, diskSize = 8, diskFile = 24, diskNumber = 0, diskTime = 40;   // payload offsets; -2 = not worked out yet
    Counters cnt;
    bool sawEvent = false;
    std::unordered_map<uint64_t, std::string> usbCtrls;   // USB controller -> "<PCI bus>.<device>.<function>"
    std::unordered_map<uint64_t, IoUsb*> usbDevs;         // USB device -> the totals of the place it is plugged in
    std::unordered_map<std::string, IoUsb> usbPlaces;     // place -> bytes moved there since tracing began

    // ---- files that were already open: listed by a second, short-lived session ----
    std::thread lister;
    std::mutex listMu;
    NameStore listing;   // the lister's alone until listReady, then handed over under listMu
    std::atomic<bool> listReady{false};

    // ---- shared ----
    mutable std::mutex mu;
    IoWindow published;
    int64_t publishedAt = 0;
    Counters cntPublished;
    std::unordered_map<std::string, IoUsb> usbPublished;
    uint64_t usbStrayAsked = 0;   // transfers that could not be placed, as of the last time the devices were asked for again
    int64_t usbAskedAt = 0;
    int usbAsks = 0;
    std::atomic<bool> flowing{false};       // the consumer is receiving events
    std::atomic<bool> usbOn{false};         // USB transfers are being traced
    std::atomic<uint32_t> usbEnable{~0u};   // what enabling the USB provider last returned

    int64_t qpc() const {
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        return q.QuadPart;
    }

    void loadDevices() {
        devices.clear();
        wchar_t target[512];
        for (wchar_t c = L'A'; c <= L'Z'; c++) {
            wchar_t drive[3] = {c, L':', 0};
            if (!QueryDosDeviceW(drive, target, 512)) continue;
            devices.emplace_back(narrow(target, wcslen(target)), std::string(1, static_cast<char>(c)) + ":");
        }
        devicesAt = qpc();
    }

    std::string dosPath(const std::string& dev) {
        for (int attempt = 0; attempt < 2; attempt++) {
            for (auto& d : devices)
                if (dev.size() > d.first.size() && dev[d.first.size()] == '\\' && dev.compare(0, d.first.size(), d.first) == 0)
                    return d.second + dev.substr(d.first.size());
            // A volume mounted since the table was read.
            if (attempt == 0 && dev.rfind("\\Device\\Harddisk", 0) == 0 && qpc() - devicesAt > freq * 10) loadDevices();
            else break;
        }
        if (dev.rfind("\\Device\\Mup\\", 0) == 0) return "\\" + dev.substr(11);
        return dev;
    }

    // Where the fields of a disk read/write event sit. Asked of Windows once,
    // with the long-standing layout as the fallback.
    void diskLayout(EVENT_RECORD* r) {
        diskTid = r->UserDataLength >= 52 ? 48 : -1;
        ULONG size = 0;
        if (TdhGetEventInformation(r, 0, nullptr, nullptr, &size) != ERROR_INSUFFICIENT_BUFFER) return;
        std::vector<uint8_t> buf(size);
        auto* info = reinterpret_cast<TRACE_EVENT_INFO*>(buf.data());
        if (TdhGetEventInformation(r, 0, nullptr, info, &size) != ERROR_SUCCESS) return;
        const int ptr = (r->EventHeader.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER) ? 4 : 8;
        int off = 0, tid = -1, sz = -1, file = -1, number = -1, time = -1;
        for (ULONG i = 0; i < info->TopLevelPropertyCount; i++) {
            const EVENT_PROPERTY_INFO& p = info->EventPropertyInfoArray[i];
            const wchar_t* nm = reinterpret_cast<const wchar_t*>(buf.data() + p.NameOffset);
            if (!_wcsicmp(nm, L"IssuingThreadId")) tid = off;
            else if (!_wcsicmp(nm, L"TransferSize")) sz = off;
            else if (!_wcsicmp(nm, L"FileObject")) file = off;
            else if (!_wcsicmp(nm, L"DiskNumber")) number = off;
            else if (!_wcsicmp(nm, L"HighResResponseTime")) time = off;
            if (p.Flags & (PropertyStruct | PropertyParamLength | PropertyParamCount)) break;
            int w = 0;
            switch (p.nonStructType.InType) {
                case TDH_INTYPE_INT8: case TDH_INTYPE_UINT8: w = 1; break;
                case TDH_INTYPE_INT16: case TDH_INTYPE_UINT16: w = 2; break;
                case TDH_INTYPE_INT32: case TDH_INTYPE_UINT32: case TDH_INTYPE_HEXINT32: case TDH_INTYPE_BOOLEAN: w = 4; break;
                case TDH_INTYPE_INT64: case TDH_INTYPE_UINT64: case TDH_INTYPE_HEXINT64: case TDH_INTYPE_FILETIME: w = 8; break;
                case TDH_INTYPE_POINTER: case TDH_INTYPE_SIZET: w = ptr; break;
                default: w = 0;
            }
            if (!w) break;
            off += w;
        }
        if (sz < 0 || file < 0 || file + ptr > r->UserDataLength) return;   // not what was expected: keep the fallback
        diskSize = sz;
        diskFile = file;
        diskTid = tid >= 0 && tid + 4 <= r->UserDataLength ? tid : -1;
        diskNumber = number >= 0 && number + 4 <= r->UserDataLength ? number : -1;
        diskTime = time >= 0 && time + 8 <= r->UserDataLength ? time : -1;
        cnt.tdh = true;
    }

    uint32_t pidOfThread(uint32_t tid) {
        auto it = threads.find(tid);
        if (it != threads.end()) return it->second;
        uint32_t pid = 0;
        if (HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid)) {
            pid = GetProcessIdOfThread(h);
            CloseHandle(h);
        }
        if (pid) threads[tid] = pid;
        else cnt.unknownThread++;
        return pid;
    }

    // A name learned since tracing began wins over the older list.
    bool named(uint64_t file) const { return names.count(file) || older.find(file); }
    std::string nameOf(uint64_t file) const {
        auto it = names.find(file);
        if (it != names.end()) return it->second;
        const NameStore::Entry* e = older.find(file);
        return e ? older.path(*e) : std::string();
    }
    bool named(const FileInUse& f) const { return f.closed ? !f.path.empty() : named(f.object); }
    std::string nameOf(const FileInUse& f) const { return f.closed ? f.path : nameOf(f.object); }

    // The files that moved the most, and from every disk the ones that took most of its time, so that a slow
    // disk's files are not crowded out by a fast one's. The rest is added up by disk and process.
    void listFiles(std::vector<IoFile>& out) {
        struct One {
            FileKey key;
            Rw rw;
            bool named, keep;
        };
        std::vector<One> all;
        all.reserve(files.size());
        for (auto& kv : files) all.push_back({kv.first, kv.second, named(inUse[kv.first.file]), false});
        std::sort(all.begin(), all.end(), [](const One& a, const One& b) { return a.key.disk < b.key.disk; });

        std::vector<One*> some;
        auto keepMost = [&some](size_t most, auto weight) {
            const size_t n = std::min(most, some.size());
            std::partial_sort(some.begin(), some.begin() + n, some.end(), [&](const One* a, const One* b) { return weight(*a) > weight(*b); });
            for (size_t i = 0; i < n; i++) some[i]->keep = true;
        };
        auto fill = [this](IoFile& f, const One& o) {
            f.pid = o.key.pid;
            f.disk = o.key.disk;
            f.read += o.rw.read;
            f.written += o.rw.written;
            f.busy += double(o.rw.ticks) / double(freq);
        };
        for (One& o : all)
            if (o.named) some.push_back(&o);
        keepMost(kMaxFiles, [](const One& o) { return o.rw.read + o.rw.written; });

        std::vector<IoFile> rest;
        for (size_t a = 0, b = 0; a < all.size(); a = b) {
            some.clear();
            for (b = a; b < all.size() && all[b].key.disk == all[a].key.disk; b++)
                if (all[b].named) some.push_back(&all[b]);
            keepMost(kMaxPerDisk, [](const One& o) { return o.rw.ticks; });
            std::unordered_map<uint64_t, IoFile> left;   // by process, those with a name apart from those without
            for (size_t i = a; i < b; i++) {
                const One& o = all[i];
                if (o.keep) continue;
                IoFile& f = left[uint64_t(o.key.pid) << 1 | (o.named ? 1 : 0)];
                fill(f, o);
                f.more += o.named;
            }
            std::vector<IoFile> most;
            for (auto& kv : left) most.push_back(std::move(kv.second));
            std::sort(most.begin(), most.end(), [](const IoFile& x, const IoFile& y) { return x.busy > y.busy; });
            for (size_t i = kMaxRest + 1; i < most.size(); i++) {   // more processes than that: the others together
                IoFile& f = most[kMaxRest];
                f.pid = IoFile::Several;
                f.more += most[i].more;
                f.read += most[i].read;
                f.written += most[i].written;
                f.busy += most[i].busy;
            }
            if (most.size() > kMaxRest + 1) most.resize(kMaxRest + 1);
            rest.insert(rest.end(), most.begin(), most.end());
        }
        for (const One& o : all) {
            if (!o.keep) continue;
            IoFile f;
            fill(f, o);
            f.path = dosPath(nameOf(inUse[o.key.file]));
            out.push_back(std::move(f));
        }
        std::sort(out.begin(), out.end(), [](const IoFile& a, const IoFile& b) { return a.read + a.written > b.read + b.written; });
        out.insert(out.end(), rest.begin(), rest.end());
    }

    void publish() {
        IoWindow w;
        w.seconds = 1.0;
        w.procs = std::move(procs);
        listFiles(w.files);
        w.conns.reserve(conns.size());
        for (auto& kv : conns) w.conns.push_back(kv.second);
        procs.clear();
        files.clear();
        inUse.clear();
        inUseAt.clear();
        conns.clear();
        cnt.nameMap = names.size() + older.entries.size();
        cnt.threadMap = threads.size();
        std::unordered_map<std::string, IoUsb> usb = usbPlaces;
        std::lock_guard<std::mutex> lk(mu);
        w.seq = published.seq + 1;
        published = std::move(w);
        publishedAt = qpc();
        cntPublished = cnt;
        usbPublished = std::move(usb);
    }

    // USB: which device each finished transfer was for, and how many bytes it moved.
    // Payloads as Windows 10 and 11 lay them out on x64 (checked against the provider's manifest).
    void usbEvent(USHORT id, const uint8_t* d, USHORT len) {
        auto u16 = [&](int off) { uint16_t v = 0; if (off + 2 <= len) memcpy(&v, d + off, 2); return v; };
        auto u32 = [&](int off) { uint32_t v = 0; if (off + 4 <= len) memcpy(&v, d + off, 4); return v; };
        auto u64 = [&](int off) { uint64_t v = 0; if (off + 8 <= len) memcpy(&v, d + off, 8); return v; };
        switch (id) {
            case 3:   // a controller, there already or arriving: where it sits on the PCI bus
            case 8:
                if (len >= 24)
                    usbCtrls[u64(0)] = std::to_string(u32(12)) + "." + std::to_string(u32(16)) + "." + std::to_string(u32(20));
                break;
            case 5:    // a device, there already or arriving: its controller, and the ports leading to it
            case 14: {
                const uint32_t depth = u32(28);
                auto c = usbCtrls.find(u64(0));
                if (len < 56 || depth < 1 || depth > 6 || c == usbCtrls.end()) {
                    cnt.usbUnplaced++;
                    break;
                }
                std::string place = c->second + "/";
                for (uint32_t i = 0; i < depth; i++) place += (i ? "." : "") + std::to_string(u32(32 + 4 * i));
                usbDevs[u64(16)] = &usbPlaces[place];
                break;
            }
            case 15:   // a device leaving
                usbDevs.erase(u64(16));
                break;
            case 27:     // a bulk or interrupt transfer finished: its request block (URB) starts at byte 40,
            case 31: {   // an isochronous one's at 42, after the packet count
                const int urb = id == 27 ? 40 : 42;
                const uint16_t fn = u16(urb + 2);
                const bool shaped = id == 27 ? fn == 0x09 || fn == 0x37 : fn == 0x0A || fn == 0x38;
                if (len < urb + 40 || !shaped) {
                    cnt.usbUnread++;
                    break;
                }
                auto it = usbDevs.find(u64(8));
                if (it == usbDevs.end()) {
                    cnt.usbUnplaced++;
                    break;
                }
                // Once done, the buffer length is what actually moved; bit 0 of the flags is the direction.
                (u32(urb + 32) & 1 ? it->second->in : it->second->out) += u32(urb + 36);
                cnt.usb++;
                break;
            }
            default:
                break;
        }
    }

    // Asks for USB transfers. Enabling also has the USB stack list the controllers
    // and devices already there, so it is asked again if transfers turn up from a
    // device that was missed.
    void enableUsb() {
        alignas(8) uint8_t buf[sizeof(EVENT_FILTER_EVENT_ID) + sizeof(kUcxEvents)] = {};
        auto* f = reinterpret_cast<EVENT_FILTER_EVENT_ID*>(buf);
        f->FilterIn = TRUE;
        f->Count = static_cast<USHORT>(sizeof(kUcxEvents) / sizeof(kUcxEvents[0]));
        memcpy(f->Events, kUcxEvents, sizeof(kUcxEvents));
        EVENT_FILTER_DESCRIPTOR fd{};
        fd.Ptr = reinterpret_cast<ULONGLONG>(f);
        fd.Size = static_cast<ULONG>(offsetof(EVENT_FILTER_EVENT_ID, Events) + sizeof(kUcxEvents));
        fd.Type = EVENT_FILTER_TYPE_EVENT_ID;
        ENABLE_TRACE_PARAMETERS ep{};
        ep.Version = ENABLE_TRACE_PARAMETERS_VERSION_2;
        ep.EnableFilterDesc = &fd;
        ep.FilterDescCount = 1;
        ULONG e = EnableTraceEx2(session, &kUcx, EVENT_CONTROL_CODE_ENABLE_PROVIDER, TRACE_LEVEL_VERBOSE, kUcxKeywords, 0, 0, &ep);
        if (e != ERROR_SUCCESS)   // no event filters: take everything it sends
            e = EnableTraceEx2(session, &kUcx, EVENT_CONTROL_CODE_ENABLE_PROVIDER, TRACE_LEVEL_VERBOSE, kUcxKeywords, 0, 0, nullptr);
        usbEnable = e;
        if (e == ERROR_SUCCESS) usbOn = true;
    }

    void onEvent(EVENT_RECORD* r) {
        cnt.events++;
        if (!sawEvent) {
            sawEvent = true;
            flowing = true;
        }
        if (listReady.exchange(false)) {
            std::lock_guard<std::mutex> lk(listMu);
            older = std::move(listing);
            listing = NameStore();
        }
        // Totals are cut into one-second windows by the events' own
        // timestamps, so a late delivery cannot smear one second into the next.
        const int64_t ts = r->EventHeader.TimeStamp.QuadPart;
        if (!winStart) winStart = ts;
        if (ts - winStart >= freq) {
            publish();
            winStart += (ts - winStart) / freq * freq;
        }

        const GUID& g = r->EventHeader.ProviderId;
        const UCHAR op = r->EventHeader.EventDescriptor.Opcode;
        const uint8_t* d = static_cast<const uint8_t*>(r->UserData);
        const USHORT len = r->UserDataLength;
        auto u32 = [&](int off) { uint32_t v = 0; if (off >= 0 && off + 4 <= len) memcpy(&v, d + off, 4); return v; };
        auto u64 = [&](int off) { uint64_t v = 0; if (off >= 0 && off + 8 <= len) memcpy(&v, d + off, 8); return v; };

        if (IsEqualGUID(g, kDiskIo)) {
            if (op != 10 && op != 11) return;   // read, write
            if (diskTid == -2) diskLayout(r);
            cnt.disk++;
            // The event is logged when the transfer completes, on whatever
            // thread that happens to be: the thread that asked is in the payload.
            uint32_t pid = diskTid >= 0 ? pidOfThread(u32(diskTid)) : 0;
            if (!pid && r->EventHeader.ProcessId != 0xFFFFFFFF) pid = r->EventHeader.ProcessId;
            uint64_t file = u64(diskFile);
            const auto [at, added] = inUseAt.try_emplace(file, static_cast<uint32_t>(inUse.size()));
            if (added) inUse.push_back({file});
            Rw& rw = files[FileKey{pid, diskNumber >= 0 ? static_cast<int>(u32(diskNumber)) : -1, at->second}];
            (op == 10 ? rw.read : rw.written) += u32(diskSize);
            rw.ticks += u64(diskTime);
            if (!named(file)) cnt.unnamedDisk++;
        } else if (IsEqualGUID(g, kFileIo)) {
            uint64_t key;
            if (op == 0 || op == 32 || op == 36) {   // name, opened, already open
                std::string path;
                if (!nameEvent(r, key, path)) return;
                if (names.size() >= kMaxNames) names.clear();
                names[key] = std::move(path);
                cnt.names++;
            } else if (op == 35) {   // closed for good
                key = u64(0);
                if (auto at = inUseAt.find(key); at != inUseAt.end()) {
                    FileInUse& f = inUse[at->second];
                    f.path = nameOf(key);
                    f.closed = true;
                    inUseAt.erase(at);
                }
                names.erase(key);
                older.erase(key);
            }
        } else if (IsEqualGUID(g, kTcpIp) || IsEqualGUID(g, kUdpIp)) {
            // Payload starts with the owning process and the byte count.
            const bool send = op == 10 || op == 26, receive = op == 11 || op == 27;   // IPv4 and IPv6
            if (send) procs[u32(0)].netSent += u32(4);
            else if (receive) procs[u32(0)].netReceived += u32(4);
            // Data sent again (14, 30) and connection attempts retried (16, 32): both are what
            // the system-wide retransmit counter counts.
            else if ((op == 14 || op == 30 || op == 16 || op == 32) && IsEqualGUID(g, kTcpIp)) procs[u32(0)].retransmits++;
            else return;
            cnt.net++;
            if (send || receive) {
                // Then the two ends: the far address, this machine's, the far
                // port, this machine's (ports in network order). "Source" in
                // these events is taken to be the local end whichever way the
                // data went; the collector also tries the other reading.
                const bool v6 = op >= 26;
                const int alen = v6 ? 16 : 4, ports = 8 + 2 * alen;
                if (ports + 4 > len) return;
                ConnKey k;
                k.b[0] = IsEqualGUID(g, kUdpIp) ? 1 : 0;
                k.b[1] = v6 ? 1 : 0;
                memcpy(k.b + 2, d + ports, 4);              // both ports, as logged
                memcpy(k.b + 6, d + 8, 2 * alen);           // both addresses, as logged
                auto it = conns.find(k);
                if (it == conns.end()) {
                    if (conns.size() >= kMaxConns) return;
                    IoConn c;
                    c.udp = k.b[0];
                    c.v6 = k.b[1];
                    c.pid = u32(0);
                    memcpy(c.remote, d + 8, alen);
                    memcpy(c.local, d + 8 + alen, alen);
                    c.remotePort = static_cast<uint16_t>((d[ports] << 8) | d[ports + 1]);
                    c.localPort = static_cast<uint16_t>((d[ports + 2] << 8) | d[ports + 3]);
                    it = conns.emplace(k, c).first;
                }
                (send ? it->second.sent : it->second.received) += u32(4);
            }
        } else if (IsEqualGUID(g, kThread)) {
            if (op == 1 || op == 3) threads[u32(4)] = u32(0);   // started, or already running
            else if (op == 2 || op == 4) threads.erase(u32(4));
            cnt.threads++;
        } else if (IsEqualGUID(g, kUcx)) {
            usbEvent(r->EventHeader.EventDescriptor.Id, d, len);
        }
    }

    static void WINAPI callback(EVENT_RECORD* r) { static_cast<Impl*>(r->UserContext)->onEvent(r); }

    void consume() {
        EVENT_TRACE_LOGFILEW lf{};
        lf.LoggerName = const_cast<wchar_t*>(name.c_str());
        lf.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD | PROCESS_TRACE_MODE_RAW_TIMESTAMP;
        lf.EventRecordCallback = callback;
        lf.Context = this;
        TRACEHANDLE h = OpenTraceW(&lf);
        if (h == INVALID_PROCESSTRACE_HANDLE) {
            status = Unavailable;
            return;
        }
        ProcessTrace(&h, 1, nullptr, nullptr);   // returns when the session stops
        CloseTrace(h);
    }

    // Windows names the files that are already open only when a trace session
    // ends. So a second session is started and ended at once, purely for that
    // list; files opened from now on are named by the main session as they open.
    static void WINAPI listCallback(EVENT_RECORD* r) {
        Impl* self = static_cast<Impl*>(r->UserContext);
        const UCHAR op = r->EventHeader.EventDescriptor.Opcode;
        if (!IsEqualGUID(r->EventHeader.ProviderId, kFileIo) || (op != 0 && op != 32 && op != 36)) return;
        uint64_t key;
        std::string path;
        if (!nameEvent(r, key, path)) return;
        if (self->listing.entries.size() < kMaxNames) self->listing.add(key, path);
    }

    void listOpenFiles() {
        std::wstring ln = name + L"-names";
        stopByName(ln.c_str());
        Props pr = sessionProps(0xFA251648u, EVENT_TRACE_FLAG_DISK_IO | EVENT_TRACE_FLAG_DISK_FILE_IO, 256, 64, 512);
        TRACEHANDLE s = 0;
        if (g_closing || StartTraceW(&s, ln.c_str(), &pr.p) != ERROR_SUCCESS) return;
        EVENT_TRACE_LOGFILEW lf{};
        lf.LoggerName = const_cast<wchar_t*>(ln.c_str());
        lf.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD;
        lf.EventRecordCallback = listCallback;
        lf.Context = this;
        TRACEHANDLE h = OpenTraceW(&lf);
        if (h == INVALID_PROCESSTRACE_HANDLE) {
            stopByName(ln.c_str());
            return;
        }
        std::thread reader([&] { ProcessTrace(&h, 1, nullptr, nullptr); });
        Sleep(250);   // let the reader attach before the session ends
        stopByName(ln.c_str());
        reader.join();
        CloseTrace(h);
        {
            std::lock_guard<std::mutex> lk(listMu);
            listing.finish();
        }
        listReady = true;
    }

    void start() {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        freq = f.QuadPart;
        stopStale();
        name = kPrefix + std::to_wstring(GetCurrentProcessId());

        // Disk transfers (with file names), TCP and UDP traffic, and thread
        // start/exit so a transfer can be traced back to its process.
        Props pr = sessionProps(0xFA251647u,
                                EVENT_TRACE_FLAG_DISK_IO | EVENT_TRACE_FLAG_DISK_FILE_IO | EVENT_TRACE_FLAG_NETWORK_TCPIP |
                                    EVENT_TRACE_FLAG_THREAD,
                                64, 32, 128);
        ULONG e = StartTraceW(&session, name.c_str(), &pr.p);
        if (e == ERROR_ALREADY_EXISTS) {
            stopByName(name.c_str());
            e = StartTraceW(&session, name.c_str(), &pr.p);
        }
        if (e != ERROR_SUCCESS) {
            status = (e == ERROR_ACCESS_DENIED || e == ERROR_PRIVILEGE_NOT_HELD) ? NeedsAdmin : Unavailable;
            return;
        }
        {
            std::lock_guard<std::mutex> lk(g_sessionMu);
            g_sessionName = name;
        }
        g_closing = false;
        loadDevices();
        status = Running;
        consumer = std::thread([this] { consume(); });
        lister = std::thread([this] {
            listOpenFiles();
            // USB is asked for once events are arriving, so the list of devices
            // that comes back at once has a reader.
            for (int i = 0; i < 50 && !flowing && !g_closing; i++) Sleep(100);
            if (!g_closing && status == Running) enableUsb();
        });
    }

    void stop() {
        if (lister.joinable()) lister.join();
        if (session) {
            IoTrace::shutdown();
            session = 0;
        }
        if (consumer.joinable()) consumer.join();
    }
};

IoTrace::IoTrace() : d(new Impl) { d->start(); }
IoTrace::~IoTrace() { d->stop(); }

IoTrace::Status IoTrace::status() const { return d->status; }

bool IoTrace::latest(IoWindow& out) {
    out = IoWindow{};
    if (d->status != Running) return false;
    std::lock_guard<std::mutex> lk(d->mu);
    // A window only closes when a later event arrives. If none has for a
    // while the machine really is that quiet, and the old numbers are stale.
    if (!d->published.seq || d->qpc() - d->publishedAt > d->freq * 3) return false;
    out = d->published;
    return true;
}

bool IoTrace::usbTotals(std::unordered_map<std::string, IoUsb>& out) {
    out.clear();
    if (d->status != Running || !d->usbOn) return false;
    bool askAgain = false;
    {
        std::lock_guard<std::mutex> lk(d->mu);
        if (!d->published.seq || d->qpc() - d->publishedAt > d->freq * 3) return false;
        out = d->usbPublished;
        // Transfers from a device the list missed: ask for the list again, now and then.
        if (d->cntPublished.usbUnplaced > d->usbStrayAsked && d->usbAsks < 10 && d->qpc() - d->usbAskedAt > d->freq * 30) {
            d->usbStrayAsked = d->cntPublished.usbUnplaced;
            d->usbAskedAt = d->qpc();
            d->usbAsks++;
            askAgain = true;
        }
    }
    if (askAgain) d->enableUsb();
    return true;
}

void IoTrace::shutdown() {
    g_closing = true;
    std::lock_guard<std::mutex> lk(g_sessionMu);
    if (g_sessionName.empty()) return;
    stopByName((g_sessionName + L"-names").c_str());
    stopByName(g_sessionName.c_str());
    g_sessionName.clear();
}

IoTrace::Counters IoTrace::counters() const {
    std::lock_guard<std::mutex> lk(d->mu);
    Counters c = d->cntPublished;
    c.usbEnable = d->usbEnable;
    if (d->session) {
        Props pr = makeProps();
        if (ControlTraceW(d->session, nullptr, &pr.p, EVENT_TRACE_CONTROL_QUERY) == ERROR_SUCCESS)
            c.lost = pr.p.EventsLost + pr.p.RealTimeBuffersLost;
    }
    return c;
}
