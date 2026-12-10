// See health.h. Each check stands alone: if a machine does not answer one, that
// line is simply absent.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2ipdef.h>
#include <windows.h>
#include <winternl.h>
#include <winioctl.h>
#include <iphlpapi.h>
#include <cfgmgr32.h>
#include <winevt.h>
#include <powrprof.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "health.h"

using proto::HealthItem;

namespace {

const char* const DOT = " \xC2\xB7 ";       // " · "
const char* const DEG = "\xC2\xB0" "C";     // "°C"

// Property keys and the disk interface class, spelled out so nothing depends
// on which headers instantiate GUIDs.
const GUID kPciProps = {0x3ab22e31, 0x8264, 0x4b4e, {0x9a, 0xf5, 0xa8, 0xd2, 0xd8, 0xe3, 0x3e, 0x62}};
const DEVPROPKEY kCurLinkSpeed = {kPciProps, 9}, kCurLinkWidth = {kPciProps, 10}, kMaxLinkSpeed = {kPciProps, 11},
                 kMaxLinkWidth = {kPciProps, 12};
const DEVPROPKEY kDeviceClass = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 9};
const DEVPROPKEY kInstanceId = {{0x78c34fc8, 0x104a, 0x4aca, {0x9e, 0xa4, 0x52, 0x4d, 0x52, 0x99, 0x6e, 0x57}}, 256};
const GUID kDriverProps = {0xa8b865dd, 0x2e3d, 0x4094, {0xad, 0x97, 0xe5, 0x93, 0xa7, 0x0c, 0x75, 0xd6}};
const DEVPROPKEY kDriverDate = {kDriverProps, 2}, kDriverVersion = {kDriverProps, 3}, kDriverProvider = {kDriverProps, 9};
const DEVPROPKEY kDeviceName = {{0xb725f130, 0x47ef, 0x101a, {0xa5, 0xf1, 0x02, 0x60, 0x8c, 0x9e, 0xeb, 0xac}}, 10};
const GUID kDiskInterface = {0x53f56307, 0xb6bf, 0x11d0, {0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b}};
const GUID kPowerSaver = {0xa1841308, 0x3541, 0x4fab, {0xbc, 0x81, 0xf7, 0x15, 0x56, 0xf2, 0x0b, 0x4a}};

std::string fmt(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    vsnprintf(buf, sizeof(buf), f, ap);
    va_end(ap);
    return buf;
}

std::string utf8(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s(n - 1, 0);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

double seconds() { return GetTickCount64() / 1000.0; }

HealthItem item(uint8_t group, uint8_t index, uint8_t level, std::string label, std::string value, std::string note = {}) {
    HealthItem i;
    i.group = group;
    i.index = index;
    i.level = level;
    i.label = std::move(label);
    i.value = std::move(value);
    i.note = std::move(note);
    return i;
}

bool elevated() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    TOKEN_ELEVATION e{};
    DWORD n = 0;
    bool ok = GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &n) && e.TokenIsElevated;
    CloseHandle(tok);
    return ok;
}

std::string speedText(uint64_t bps) {
    if (bps >= 1000000000ull) {
        double g = bps / 1e9;
        return g == static_cast<uint64_t>(g) ? fmt("%.0f Gbps", g) : fmt("%.1f Gbps", g);
    }
    if (bps >= 1000000ull) return fmt("%.0f Mbps", bps / 1e6);
    return fmt("%.0f kbps", bps / 1e3);
}

// ---- the PCI bus: negotiated link, and how much address space a card was given
struct Link {
    uint32_t speed = 0, width = 0, maxSpeed = 0, maxWidth = 0;   // speed as a PCIe generation
    bool known() const { return speed && width; }
    bool narrow() const { return maxWidth && width < maxWidth; }
    bool slow() const { return maxSpeed && speed < maxSpeed; }
    std::string text() const {
        std::string s = fmt("gen%u x%u", speed, width);
        if (narrow() || slow()) s += fmt(" of gen%u x%u", maxSpeed ? maxSpeed : speed, maxWidth ? maxWidth : width);
        return s;
    }
    uint8_t level() const { return narrow() ? proto::HL_WARN : slow() ? proto::HL_NOTE : proto::HL_FINE; }
};

bool propU32(DEVINST inst, const DEVPROPKEY& key, uint32_t& out) {
    DEVPROPTYPE type = 0;
    ULONG size = sizeof(out);
    return CM_Get_DevNode_PropertyW(inst, &key, &type, reinterpret_cast<PBYTE>(&out), &size, 0) == CR_SUCCESS &&
           type == DEVPROP_TYPE_UINT32;
}

std::wstring propText(DEVINST inst, const DEVPROPKEY& key) {
    wchar_t buf[256] = {};
    DEVPROPTYPE type = 0;
    ULONG size = sizeof(buf) - sizeof(wchar_t);
    if (CM_Get_DevNode_PropertyW(inst, &key, &type, reinterpret_cast<PBYTE>(buf), &size, 0) != CR_SUCCESS || type != DEVPROP_TYPE_STRING)
        return {};
    return buf;
}

// The driver a device runs on: version, date and who wrote it. Empty when the
// device has none of its own.
std::string driverText(DEVINST inst, uint32_t vendor = 0) {
    const std::wstring version = propText(inst, kDriverVersion);
    if (version.empty()) return {};
    std::string out = utf8(version.c_str());
    if (vendor == 0x10DE) {
        // NVIDIA's own numbering is the last five digits: 32.0.15.6094 is driver 560.94.
        unsigned a = 0, b = 0, c = 0, d = 0;
        if (swscanf_s(version.c_str(), L"%u.%u.%u.%u", &a, &b, &c, &d) == 4 && d <= 9999) {
            const unsigned n = (c % 10) * 10000 + d;
            out = fmt("%u.%02u (%s)", n / 100, n % 100, out.c_str());
        }
    }
    const std::wstring provider = propText(inst, kDriverProvider);
    FILETIME ft{};
    DEVPROPTYPE type = 0;
    ULONG size = sizeof(ft);
    SYSTEMTIME st{};
    if (CM_Get_DevNode_PropertyW(inst, &kDriverDate, &type, reinterpret_cast<PBYTE>(&ft), &size, 0) == CR_SUCCESS &&
        type == DEVPROP_TYPE_FILETIME && FileTimeToSystemTime(&ft, &st)) {
        // The drivers that ship inside Windows all carry the same date, 21 June 2006: it says nothing.
        if (!(st.wYear == 2006 && st.wMonth == 6 && st.wDay == 21)) out += fmt("%s%04u-%02u-%02u", DOT, st.wYear, st.wMonth, st.wDay);
    }
    if (!provider.empty()) out += DOT + utf8(provider.c_str());
    return out;
}

bool readLink(DEVINST inst, Link& l) {
    l = Link{};
    if (!propU32(inst, kCurLinkSpeed, l.speed) || !propU32(inst, kCurLinkWidth, l.width)) return false;
    propU32(inst, kMaxLinkSpeed, l.maxSpeed);
    propU32(inst, kMaxLinkWidth, l.maxWidth);
    return l.known();
}

// The largest memory range the device was assigned. A graphics card with
// Resizable BAR on gets one as large as its memory; without it, 256 MB.
uint64_t largestMemoryRange(DEVINST inst) {
    uint64_t best = 0;
    LOG_CONF conf = 0;
    if (CM_Get_First_Log_Conf(&conf, inst, ALLOC_LOG_CONF) != CR_SUCCESS) return 0;
    RES_DES prev = static_cast<RES_DES>(conf), cur = 0;
    RESOURCEID type = 0;
    bool first = true;
    while (CM_Get_Next_Res_Des(&cur, prev, ResType_All, &type, 0) == CR_SUCCESS) {
        if (!first) CM_Free_Res_Des_Handle(prev);
        first = false;
        prev = cur;
        if (type != ResType_Mem && type != ResType_MemLarge) continue;
        ULONG size = 0;
        if (CM_Get_Res_Des_Data_Size(&size, cur, 0) != CR_SUCCESS || size < 24 || size > 4096) continue;
        uint8_t buf[4096];
        if (CM_Get_Res_Des_Data(cur, buf, size, 0) != CR_SUCCESS) continue;
        uint64_t base, end;   // MEM_DES and MEM_LARGE_DES both: count, type, then base and end
        memcpy(&base, buf + 8, 8);
        memcpy(&end, buf + 16, 8);
        if (end >= base) best = std::max(best, end - base + 1);
    }
    if (!first) CM_Free_Res_Des_Handle(prev);
    CM_Free_Log_Conf_Handle(conf);
    return best;
}

struct PciDev {
    DEVINST inst = 0;
    std::wstring cls;                // "Display", "Net"
    uint32_t vendor = 0, device = 0, subsys = 0, revision = 0;
    Link link;
    bool hasLink = false;
    uint64_t memRange = 0;
    std::wstring netGuid;            // for a network card: the interface it backs, "{...}"
    std::string driver;
    bool taken = false;
};

uint32_t hexAfter(const std::wstring& id, const wchar_t* tag) {
    size_t p = id.find(tag);
    return p == std::wstring::npos ? 0 : static_cast<uint32_t>(wcstoul(id.c_str() + p + wcslen(tag), nullptr, 16));
}

std::vector<PciDev> scanPci() {
    std::vector<PciDev> out;
    const ULONG flags = CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT;
    ULONG len = 0;
    if (CM_Get_Device_ID_List_SizeW(&len, L"PCI", flags) != CR_SUCCESS || len < 2) return out;
    std::vector<wchar_t> list(len + 1, 0);
    if (CM_Get_Device_ID_ListW(L"PCI", list.data(), len, flags) != CR_SUCCESS) return out;
    for (const wchar_t* p = list.data(); *p; p += wcslen(p) + 1) {
        PciDev d;
        if (CM_Locate_DevNodeW(&d.inst, const_cast<DEVINSTID_W>(p), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) continue;
        wchar_t cls[64] = {};
        DEVPROPTYPE type = 0;
        ULONG size = sizeof(cls) - sizeof(wchar_t);
        if (CM_Get_DevNode_PropertyW(d.inst, &kDeviceClass, &type, reinterpret_cast<PBYTE>(cls), &size, 0) != CR_SUCCESS) continue;
        d.cls = cls;
        if (d.cls != L"Display" && d.cls != L"Net") continue;
        std::wstring id = p;
        d.vendor = hexAfter(id, L"VEN_");
        d.device = hexAfter(id, L"DEV_");
        d.subsys = hexAfter(id, L"SUBSYS_");
        d.revision = hexAfter(id, L"REV_");
        d.hasLink = readLink(d.inst, d.link);
        d.driver = driverText(d.inst, d.vendor);
        if (d.cls == L"Display") {
            d.memRange = largestMemoryRange(d.inst);
        } else {
            HKEY key = nullptr;
            if (CM_Open_DevNode_Key(d.inst, KEY_READ, 0, RegDisposition_OpenExisting, &key, CM_REGISTRY_SOFTWARE) == CR_SUCCESS) {
                wchar_t guid[64] = {};
                DWORD n = sizeof(guid) - sizeof(wchar_t);
                if (RegQueryValueExW(key, L"NetCfgInstanceId", nullptr, nullptr, reinterpret_cast<LPBYTE>(guid), &n) == ERROR_SUCCESS)
                    d.netGuid = guid;
                RegCloseKey(key);
            }
        }
        out.push_back(std::move(d));
    }
    return out;
}

const char* kLinkNote = "Below what the device supports. Usual causes: the slot it is in, a riser cable, an M.2 slot "
                        "that shares lanes, or a link-speed setting in the BIOS.";

void gpuItems(const health::Context& ctx, std::vector<PciDev>& pci, std::vector<HealthItem>& out) {
    for (size_t i = 0; i < ctx.gpus.size() && i < 250; i++) {
        const health::GpuRef& g = ctx.gpus[i];
        PciDev* dev = nullptr;
        for (int pass = 0; pass < 2 && !dev; pass++)   // exact card first, then any card of that model
            for (PciDev& d : pci) {
                if (d.taken || d.cls != L"Display" || d.vendor != g.vendor || d.device != g.device) continue;
                if (pass == 0 && (d.subsys != g.subsys || d.revision != g.revision)) continue;
                dev = &d;
                break;
            }
        if (!dev) continue;
        dev->taken = true;
        const uint8_t idx = static_cast<uint8_t>(i);
        if (dev->hasLink) {
            // Graphics cards lower their link speed while idle to save power, so
            // a slow link only counts while the card is working. Width never changes.
            const Link& l = dev->link;
            if (l.slow() && !l.narrow() && !g.busy)
                out.push_back(item(proto::HG_GPU, idx, proto::HL_FINE, "PCIe link", l.text(),
                                   "Cards lower their link speed while idle. It only matters if it stays low under load."));
            else
                out.push_back(item(proto::HG_GPU, idx, l.level(), "PCIe link", l.text(), l.level() ? kLinkNote : ""));
        }
        if (dev->memRange >= (1ull << 30)) {
            out.push_back(item(proto::HG_GPU, idx, proto::HL_FINE, "Resizable BAR",
                               fmt("on (%.0f GB window)", dev->memRange / 1073741824.0)));
        } else if (dev->memRange && g.dedicated > (4ull << 30)) {
            out.push_back(item(proto::HG_GPU, idx, proto::HL_FINE, "Resizable BAR",
                               fmt("off (%.0f MB window)", dev->memRange / 1048576.0),
                               "The card's memory is reached through a small window. Cards from about 2020 on gain a "
                               "little with it on: BIOS settings Above 4G Decoding and Resizable BAR."));
        }
        if (!dev->driver.empty()) out.push_back(item(proto::HG_GPU, idx, proto::HL_FINE, "Driver", dev->driver));
    }
}

// ---- drives ------------------------------------------------------------------
struct DiskDev {
    std::wstring path;
    Link link;
    bool hasLink = false;
    std::string controller;   // the storage controller it hangs off, and that controller's driver
};

std::unordered_map<int, DiskDev> scanDisks() {
    std::unordered_map<int, DiskDev> out;
    ULONG len = 0;
    GUID cls = kDiskInterface;
    if (CM_Get_Device_Interface_List_SizeW(&len, &cls, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || len < 2)
        return out;
    std::vector<wchar_t> list(len + 1, 0);
    if (CM_Get_Device_Interface_ListW(&cls, nullptr, list.data(), len, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS)
        return out;
    for (const wchar_t* p = list.data(); *p; p += wcslen(p) + 1) {
        HANDLE h = CreateFileW(p, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        STORAGE_DEVICE_NUMBER dn{};
        DWORD ret = 0;
        bool ok = DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &dn, sizeof(dn), &ret, nullptr) &&
                  dn.DeviceType == FILE_DEVICE_DISK;
        // A PCIe link only says something about a drive that sits on the bus
        // itself (NVMe, or a SATA/SAS/RAID controller card), not one behind USB.
        bool onPci = false;
        STORAGE_PROPERTY_QUERY pq{};
        pq.PropertyId = StorageDeviceProperty;
        pq.QueryType = PropertyStandardQuery;
        uint8_t desc[1024] = {};
        if (ok && DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &pq, sizeof(pq), desc, sizeof(desc), &ret, nullptr)) {
            switch (reinterpret_cast<STORAGE_DEVICE_DESCRIPTOR*>(desc)->BusType) {
                case BusTypeNvme: case BusTypeSata: case BusTypeAta: case BusTypeSas: case BusTypeRAID: case BusTypeScsi:
                    onPci = true;
                    break;
                default:
                    break;
            }
        }
        CloseHandle(h);
        if (!ok) continue;
        DiskDev d;
        d.path = p;
        wchar_t id[512] = {};
        DEVPROPTYPE type = 0;
        ULONG size = sizeof(id) - sizeof(wchar_t);
        DEVINST inst = 0;
        if (onPci &&
            CM_Get_Device_Interface_PropertyW(p, &kInstanceId, &type, reinterpret_cast<PBYTE>(id), &size, 0) == CR_SUCCESS &&
            CM_Locate_DevNodeW(&inst, id, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) {
            // The controller the drive hangs off is a few steps up the tree.
            for (int up = 0; up < 5 && !(d.hasLink && !d.controller.empty()); up++) {
                DEVINST parent = 0;
                if (CM_Get_Parent(&parent, inst, 0) != CR_SUCCESS) break;
                inst = parent;
                if (!d.hasLink) d.hasLink = readLink(inst, d.link);
                if (d.controller.empty()) {
                    const std::wstring cls = propText(inst, kDeviceClass);
                    const std::string driver = cls == L"SCSIAdapter" || cls == L"HDC" ? driverText(inst) : std::string();
                    if (!driver.empty()) d.controller = utf8(propText(inst, kDeviceName).c_str()) + DOT + driver;
                }
            }
        }
        out[static_cast<int>(dn.DeviceNumber)] = std::move(d);
    }
    return out;
}

// NVMe SMART / health log (log page 2), 512 bytes.
bool nvmeHealth(HANDLE h, uint8_t* log) {
    uint8_t buf[FIELD_OFFSET(STORAGE_PROPERTY_QUERY, AdditionalParameters) + sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA) + 512] = {};
    auto* q = reinterpret_cast<STORAGE_PROPERTY_QUERY*>(buf);
    q->PropertyId = StorageDeviceProtocolSpecificProperty;
    q->QueryType = PropertyStandardQuery;
    auto* psd = reinterpret_cast<STORAGE_PROTOCOL_SPECIFIC_DATA*>(q->AdditionalParameters);
    psd->ProtocolType = ProtocolTypeNvme;
    psd->DataType = NVMeDataTypeLogPage;
    psd->ProtocolDataRequestValue = 2;
    psd->ProtocolDataOffset = sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA);
    psd->ProtocolDataLength = 512;
    DWORD ret = 0;
    if (!DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, buf, sizeof(buf), buf, sizeof(buf), &ret, nullptr)) return false;
    auto* desc = reinterpret_cast<STORAGE_PROTOCOL_DATA_DESCRIPTOR*>(buf);
    const STORAGE_PROTOCOL_SPECIFIC_DATA& r = desc->ProtocolSpecificData;
    size_t off = FIELD_OFFSET(STORAGE_PROTOCOL_DATA_DESCRIPTOR, ProtocolSpecificData) + r.ProtocolDataOffset;
    if (r.ProtocolDataLength < 512 || off + 512 > sizeof(buf)) return false;
    memcpy(log, buf + off, 512);
    return true;
}

bool driveTemperature(HANDLE h, int& celsius) {
    STORAGE_PROPERTY_QUERY q{};
    q.PropertyId = StorageDeviceTemperatureProperty;
    q.QueryType = PropertyStandardQuery;
    uint8_t buf[512] = {};
    DWORD ret = 0;
    if (!DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), buf, sizeof(buf), &ret, nullptr)) return false;
    auto* t = reinterpret_cast<STORAGE_TEMPERATURE_DATA_DESCRIPTOR*>(buf);
    if (ret < sizeof(STORAGE_TEMPERATURE_DATA_DESCRIPTOR) || t->InfoCount < 1) return false;
    celsius = t->TemperatureInfo[0].Temperature;
    return celsius > 0 && celsius < 150;
}

// Returns false when the drive told us nothing.
bool driveHealth(const std::wstring& path, uint8_t idx, int number, std::vector<HealthItem>& out) {
    const std::string label = fmt("Disk %d health", number);
    bool told = false;
    for (int attempt = 0; attempt < 2 && !told; attempt++) {
        HANDLE h = CreateFileW(path.c_str(), attempt ? GENERIC_READ | GENERIC_WRITE : 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        // Never wake a drive that has spun down just to ask how it is.
        BOOL on = TRUE;
        if (GetDevicePowerState(h, &on) && !on) {
            CloseHandle(h);
            return true;
        }
        uint8_t log[512];
        if (nvmeHealth(h, log)) {
            const uint8_t critical = log[0], spare = log[3], spareMin = log[4], used = log[5];
            const int temp = (log[1] | (log[2] << 8)) - 273;
            uint64_t mediaErrors = 0;
            memcpy(&mediaErrors, log + 160, 8);
            std::string value = fmt("%u%% of rated life used%sspare %u%%", used, DOT, spare);
            if (temp > 0 && temp < 150) value += fmt("%s%d %s", DOT, temp, DEG);
            uint8_t level = proto::HL_FINE;
            std::string note;
            auto flag = [&](uint8_t l, const std::string& why) {
                level = std::max(level, l);
                note += (note.empty() ? "" : " ") + why;
            };
            if (critical & 0x04) flag(proto::HL_BAD, "The drive reports its reliability is degraded.");
            if (critical & 0x08) flag(proto::HL_BAD, "The drive has gone read-only.");
            if (critical & 0x01 || spare < spareMin) flag(proto::HL_WARN, fmt("Spare capacity is below the drive's threshold (%u%%).", spareMin));
            if (critical & 0x02) flag(proto::HL_WARN, "The drive is outside its temperature limits.");
            if (mediaErrors) flag(proto::HL_WARN, fmt("%llu unrecovered data errors logged over its life.", mediaErrors));
            if (used >= 90) flag(proto::HL_WARN, "Close to the end of its rated write life.");
            out.push_back(item(proto::HG_STORAGE, idx, level, label, value, note));
            told = true;
        } else {
            STORAGE_PREDICT_FAILURE pf{};
            DWORD ret = 0;
            if (DeviceIoControl(h, IOCTL_STORAGE_PREDICT_FAILURE, nullptr, 0, &pf, sizeof(pf), &ret, nullptr)) {
                std::string value = pf.PredictFailure ? "SMART predicts failure" : "SMART reports no problem";
                int temp = 0;
                if (driveTemperature(h, temp)) value += fmt("%s%d %s", DOT, temp, DEG);
                out.push_back(item(proto::HG_STORAGE, idx, pf.PredictFailure ? proto::HL_BAD : proto::HL_FINE, label, value,
                                   pf.PredictFailure ? "The drive expects to fail. Back it up and replace it." : ""));
                told = true;
            }
        }
        CloseHandle(h);
    }
    return told;
}

void storageItems(const health::Context& ctx, std::vector<HealthItem>& out) {
    std::unordered_map<int, DiskDev> devs = scanDisks();
    struct Row { HealthItem it; int number; bool link; };
    std::vector<Row> rows;
    int asked = 0, told = 0;
    for (size_t i = 0; i < ctx.disks.size() && i < 250; i++) {
        auto it = devs.find(ctx.disks[i]);
        if (it == devs.end()) continue;
        const uint8_t idx = static_cast<uint8_t>(i);
        const DiskDev& d = it->second;
        if (d.hasLink)
            rows.push_back({item(proto::HG_STORAGE, idx, d.link.level(), fmt("Disk %d link", ctx.disks[i]), d.link.text(),
                                 d.link.level() ? kLinkNote : ""), ctx.disks[i], true});
        asked++;
        std::vector<HealthItem> said;
        if (driveHealth(d.path, idx, ctx.disks[i], said)) told++;
        for (auto& s : said) rows.push_back({std::move(s), ctx.disks[i], false});
    }
    // Links first, then health, so the collapsed ranges below read in order.
    std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.link && !b.link; });
    // A shelf of drives all saying the same unremarkable thing becomes one line.
    std::vector<char> done(rows.size(), 0);
    for (size_t a = 0; a < rows.size(); a++) {
        if (done[a]) continue;
        std::vector<size_t> same;
        if (rows[a].it.level == proto::HL_FINE)
            for (size_t b = a; b < rows.size(); b++)
                if (!done[b] && rows[b].link == rows[a].link && rows[b].it.level == proto::HL_FINE &&
                    rows[b].it.value == rows[a].it.value)
                    same.push_back(b);
        if (same.size() < 3) {
            out.push_back(std::move(rows[a].it));
            done[a] = 1;
            continue;
        }
        bool run = true;
        for (size_t k = 0; k < same.size(); k++) run = run && rows[same[k]].number == rows[same[0]].number + static_cast<int>(k);
        std::string who = run ? fmt("Disks %d\xE2\x80\x93%d", rows[same.front()].number, rows[same.back()].number)
                              : fmt("%zu disks", same.size());
        out.push_back(item(proto::HG_STORAGE, proto::HEALTH_ALL, proto::HL_FINE, who + (rows[a].link ? " link" : " health"),
                           rows[a].it.value));
        for (size_t b : same) done[b] = 1;
    }
    if (asked && !told)
        out.push_back(item(proto::HG_STORAGE, proto::HEALTH_ALL, proto::HL_FINE, "Drive health",
                           elevated() ? "not reported by these drives or their controller" : "needs administrator rights"));
    // The controllers behind those drives, each once, with the driver it runs on.
    std::vector<std::string> controllers;
    for (size_t i = 0; i < ctx.disks.size(); i++) {
        auto it = devs.find(ctx.disks[i]);
        if (it == devs.end() || it->second.controller.empty()) continue;
        if (std::find(controllers.begin(), controllers.end(), it->second.controller) == controllers.end())
            controllers.push_back(it->second.controller);
    }
    for (auto& c : controllers) out.push_back(item(proto::HG_STORAGE, proto::HEALTH_ALL, proto::HL_FINE, "Driver", c));
}

// ---- the board and its firmware (SMBIOS) -----------------------------------------
void biosItem(std::vector<HealthItem>& out) {
    const DWORD rsmb = 0x52534D42;   // 'RSMB'
    DWORD n = GetSystemFirmwareTable(rsmb, 0, nullptr, 0);
    if (n < 12) return;
    std::vector<uint8_t> buf(n);
    if (GetSystemFirmwareTable(rsmb, 0, buf.data(), n) != n) return;
    const uint8_t* p = buf.data() + 8;
    const uint8_t* end = buf.data() + n;
    std::string version, date, boardMaker, board, maker, model;
    while (p + 4 <= end) {
        const uint8_t t = p[0], len = p[1];
        if (len < 4 || p + len > end) break;
        // A structure's text fields are numbers: the nth of the strings that follow it.
        auto str = [&](int offset) {
            if (offset >= len || !p[offset]) return std::string();
            const char* s = reinterpret_cast<const char*>(p + len);
            for (int k = 1; k < p[offset] && s < reinterpret_cast<const char*>(end) && *s; k++) s += strnlen(s, reinterpret_cast<const char*>(end) - s) + 1;
            if (s >= reinterpret_cast<const char*>(end)) return std::string();
            std::string v(s, strnlen(s, reinterpret_cast<const char*>(end) - s));
            while (!v.empty() && v.back() == ' ') v.pop_back();
            return v;
        };
        if (t == 0 && len >= 9) { version = str(5); date = str(8); }
        else if (t == 1 && len >= 6) { maker = str(4); model = str(5); }
        else if (t == 2 && len >= 6) { boardMaker = str(4); board = str(5); }
        if (t == 127) break;
        const uint8_t* s = p + len;
        while (s + 1 < end && (s[0] || s[1])) s++;
        p = s + 2;
    }
    if (version.empty()) return;
    // Boards sold on their own leave the "system" name as a placeholder; the board's own name is the useful one.
    auto real = [](const std::string& s) {
        return !s.empty() && s.find("O.E.M.") == std::string::npos && s.find("System Product") == std::string::npos &&
               s.find("System manufacturer") == std::string::npos && s.find("Default string") == std::string::npos &&
               s.find("To be filled") == std::string::npos && s.find("Not Applicable") == std::string::npos;
    };
    std::string value = version;
    unsigned mm = 0, dd = 0, yy = 0;
    if (sscanf_s(date.c_str(), "%u/%u/%u", &mm, &dd, &yy) == 3 && yy >= 1990) value += fmt("%s%04u-%02u-%02u", DOT, yy, mm, dd);
    const bool useBoard = real(board);
    const std::string& who = useBoard ? boardMaker : maker;
    const std::string& what = useBoard ? board : model;
    if (real(what)) value += DOT + (real(who) && what.find(who) == std::string::npos ? who + " " : std::string()) + what;
    out.push_back(item(proto::HG_SYSTEM, proto::HEALTH_ALL, proto::HL_FINE, "BIOS", value));
}

// ---- devices Windows could not get working -----------------------------------------
void deviceItems(std::vector<HealthItem>& out) {
    const ULONG flags = CM_GETIDLIST_FILTER_PRESENT;
    ULONG len = 0;
    if (CM_Get_Device_ID_List_SizeW(&len, nullptr, flags) != CR_SUCCESS || len < 2) return;
    std::vector<wchar_t> list(len + 1, 0);
    if (CM_Get_Device_ID_ListW(nullptr, list.data(), len, flags) != CR_SUCCESS) return;
    struct Bad { std::string name; ULONG code; };
    std::vector<Bad> bad;
    for (const wchar_t* p = list.data(); *p; p += wcslen(p) + 1) {
        DEVINST inst = 0;
        if (CM_Locate_DevNodeW(&inst, const_cast<DEVINSTID_W>(p), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) continue;
        ULONG status = 0, code = 0;
        if (CM_Get_DevNode_Status(&status, &code, inst, 0) != CR_SUCCESS || !(status & DN_HAS_PROBLEM)) continue;
        if (code == CM_PROB_DISABLED) continue;   // switched off on purpose in Device Manager
        std::string name = utf8(propText(inst, kDeviceName).c_str());
        bad.push_back({name.empty() ? std::string("Unnamed device") : name, code});
    }
    if (bad.empty()) {
        out.push_back(item(proto::HG_SYSTEM, proto::HEALTH_ALL, proto::HL_FINE, "Devices", "all working"));
        return;
    }
    auto why = [](ULONG code) -> const char* {
        switch (code) {
            case 1: return "is not set up correctly";
            case 3: return "has a damaged driver";
            case 10: return "cannot start";
            case 12: return "cannot find the resources it needs";
            case 14: return "needs a restart";
            case 18: return "needs its driver reinstalled";
            case 24: return "is not present or not working";
            case 28: return "has no driver installed";
            case 31: return "is not working properly";
            case 32: return "has its driver disabled";
            case 37: return "driver failed to start";
            case 39: return "driver is missing or damaged";
            case 43: return "stopped after reporting a problem";
            case 48: return "driver is blocked by Windows";
            case 52: return "driver signature could not be checked";
            default: return "has a problem";
        }
    };
    const size_t shown = std::min<size_t>(bad.size(), 4);
    for (size_t i = 0; i < shown; i++) {
        // No driver, or waiting for a restart, is common and often harmless; a device that failed is not.
        const bool mild = bad[i].code == 28 || bad[i].code == 14;
        out.push_back(item(proto::HG_SYSTEM, proto::HEALTH_ALL, mild ? proto::HL_NOTE : proto::HL_WARN, "Device",
                           fmt("%s %s (code %lu)", bad[i].name.c_str(), why(bad[i].code), bad[i].code),
                           i == 0 ? "Device Manager marks this device with a warning. Its Properties page says more." : ""));
    }
    if (bad.size() > shown)
        out.push_back(item(proto::HG_SYSTEM, proto::HEALTH_ALL, proto::HL_NOTE, "Devices",
                           fmt("%zu more with a problem", bad.size() - shown)));
}

// ---- memory modules (SMBIOS) ---------------------------------------------------
void memoryItems(std::vector<HealthItem>& out) {
    const DWORD rsmb = 0x52534D42;   // 'RSMB'
    DWORD n = GetSystemFirmwareTable(rsmb, 0, nullptr, 0);
    if (n < 12) return;
    std::vector<uint8_t> buf(n);
    if (GetSystemFirmwareTable(rsmb, 0, buf.data(), n) != n) return;
    auto rd16 = [](const uint8_t* p) { return static_cast<uint32_t>(p[0] | (p[1] << 8)); };
    auto rd32 = [](const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; };
    const uint8_t* p = buf.data() + 8;   // past the RawSMBIOSData header
    const uint8_t* end = buf.data() + n;
    int slots = 0, used = 0;
    uint64_t totalMb = 0;
    uint32_t rated = 0, configured = 0;
    uint8_t type = 0;
    while (p + 4 <= end) {
        const uint8_t t = p[0], len = p[1];
        if (len < 4 || p + len > end) break;
        if (t == 17 && len >= 0x15) {
            slots++;
            uint32_t size = rd16(p + 0x0C);
            if (size != 0 && size != 0xFFFF) {
                uint64_t mb = size == 0x7FFF && len >= 0x20 ? (rd32(p + 0x1C) & 0x7FFFFFFF)
                              : (size & 0x8000) ? (size & 0x7FFF) / 1024 : size;
                used++;
                totalMb += mb;
                type = p[0x12];
                uint32_t sp = len >= 0x17 ? rd16(p + 0x15) : 0;
                if (sp == 0xFFFF) sp = len >= 0x58 ? rd32(p + 0x54) : 0;
                uint32_t cf = len >= 0x22 ? rd16(p + 0x20) : 0;
                if (cf == 0xFFFF) cf = len >= 0x5C ? rd32(p + 0x58) : 0;
                rated = std::max(rated, sp);
                if (cf) configured = configured ? std::min(configured, cf) : cf;
            }
        }
        if (t == 127) break;
        const uint8_t* s = p + len;   // the strings that follow end with a double zero
        while (s + 1 < end && (s[0] || s[1])) s++;
        p = s + 2;
    }
    if (!used || !totalMb) return;
    const char* kind = type == 0x18 ? "DDR3 " : type == 0x1A ? "DDR4 " : type == 0x22 ? "DDR5 " : type == 0x1E ? "LPDDR4 "
                       : type == 0x23 ? "LPDDR5 " : "";
    std::string value = fmt("%.0f GB in %d of %d slots", totalMb / 1024.0, used, slots);
    const uint32_t speed = configured ? configured : rated;
    if (speed) value += fmt("%s%sat %u MT/s", DOT, kind, speed);
    else if (*kind) value += std::string(DOT) + kind;
    bool below = configured && rated && configured < rated;
    out.push_back(item(proto::HG_MEMORY, proto::HEALTH_ALL, below ? proto::HL_NOTE : proto::HL_FINE, "Modules", value,
                       below ? fmt("The modules report %u MT/s. The faster memory profile (XMP or EXPO) may be switched off "
                                   "in the BIOS.", rated) : ""));
}

// ---- processor -----------------------------------------------------------------
struct ProcessorPower {   // PROCESSOR_POWER_INFORMATION
    ULONG Number, MaxMhz, CurrentMhz, MhzLimit, MaxIdleState, CurrentIdleState;
};

void cpuItems(std::vector<HealthItem>& out) {
    DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (!n) return;
    std::vector<ProcessorPower> info(n);
    if (CallNtPowerInformation(ProcessorInformation, nullptr, 0, info.data(), static_cast<ULONG>(n * sizeof(ProcessorPower))) != 0)
        return;
    ULONG maxMhz = 0, limit = ~0u;
    for (auto& p : info) {
        if (!p.MaxMhz) continue;
        maxMhz = std::max(maxMhz, p.MaxMhz);
        limit = std::min(limit, p.MhzLimit);
    }
    if (!maxMhz) return;
    if (limit >= maxMhz - maxMhz / 100)
        out.push_back(item(proto::HG_CPU, proto::HEALTH_ALL, proto::HL_FINE, "Speed limit", fmt("none (rated %u MHz)", maxMhz)));
    else
        out.push_back(item(proto::HG_CPU, proto::HEALTH_ALL, proto::HL_NOTE, "Speed limit", fmt("held to %u of %u MHz", limit, maxMhz),
                           "Windows is being told to hold the processor back: a thermal or power limit from the firmware, "
                           "or a power plan that caps processor speed."));
}

// ---- Windows' own hardware error log, and settings ------------------------------
void wheaItem(std::vector<HealthItem>& out) {
    wchar_t query[256];
    swprintf_s(query, L"*[System[Provider[@Name='Microsoft-Windows-WHEA-Logger'] and TimeCreated[timediff(@SystemTime) <= %llu]]]",
               GetTickCount64());
    EVT_HANDLE q = EvtQuery(nullptr, L"System", query, EvtQueryChannelPath | EvtQueryReverseDirection);
    if (!q) return;
    EVT_HANDLE ctx = EvtCreateRenderContext(0, nullptr, EvtRenderContextSystem);
    unsigned corrected = 0, uncorrected = 0, total = 0;
    EVT_HANDLE ev[32];
    DWORD got = 0;
    while (ctx && total < 5000 && EvtNext(q, 32, ev, 2000, 0, &got) && got) {
        for (DWORD i = 0; i < got; i++) {
            alignas(8) uint8_t buf[4096];
            DWORD used = 0, props = 0;
            if (EvtRender(ctx, ev[i], EvtRenderEventValues, sizeof(buf), buf, &used, &props) && props > EvtSystemLevel) {
                const EVT_VARIANT* v = reinterpret_cast<const EVT_VARIANT*>(buf);
                BYTE level = v[EvtSystemLevel].Type == EvtVarTypeByte ? v[EvtSystemLevel].ByteVal : 4;
                if (level == 1 || level == 2) uncorrected++;
                else if (level == 3) corrected++;
            }
            EvtClose(ev[i]);
            total++;
        }
    }
    if (ctx) EvtClose(ctx);
    EvtClose(q);
    if (!ctx) return;
    if (!corrected && !uncorrected) {
        out.push_back(item(proto::HG_SYSTEM, proto::HEALTH_ALL, proto::HL_FINE, "Hardware errors", "none logged since boot"));
        return;
    }
    std::string value;
    if (uncorrected) value = fmt("%u uncorrected", uncorrected);
    if (corrected) value += fmt("%s%u corrected", value.empty() ? "" : ", ", corrected);
    out.push_back(item(proto::HG_SYSTEM, proto::HEALTH_ALL, uncorrected ? proto::HL_BAD : proto::HL_WARN, "Hardware errors",
                       value + " since boot",
                       "Windows logged processor, memory or PCIe errors reported by the hardware. Details: Event Viewer, "
                       "System log, source WHEA-Logger."));
}

bool keyExists(const wchar_t* path) {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path, 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) return false;
    RegCloseKey(k);
    return true;
}

void systemItems(std::vector<HealthItem>& out) {
    wheaItem(out);
    deviceItems(out);

    bool restart = keyExists(L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\WindowsUpdate\\Auto Update\\RebootRequired") ||
                   keyExists(L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Component Based Servicing\\RebootPending");
    out.push_back(item(proto::HG_SYSTEM, proto::HEALTH_ALL, restart ? proto::HL_NOTE : proto::HL_FINE, "Restart pending",
                       restart ? "yes" : "no", restart ? "Windows is waiting for a restart to finish installing updates." : ""));

    GUID* scheme = nullptr;
    if (PowerGetActiveScheme(nullptr, &scheme) == ERROR_SUCCESS && scheme) {
        wchar_t name[256] = {};
        DWORD size = sizeof(name) - sizeof(wchar_t);
        if (PowerReadFriendlyName(nullptr, scheme, nullptr, nullptr, reinterpret_cast<PUCHAR>(name), &size) == ERROR_SUCCESS && name[0]) {
            bool saver = IsEqualGUID(*scheme, kPowerSaver) != 0;
            out.push_back(item(proto::HG_SYSTEM, proto::HEALTH_ALL, saver ? proto::HL_NOTE : proto::HL_FINE, "Power plan", utf8(name),
                               saver ? "This plan trades speed for power." : ""));
        }
        LocalFree(scheme);
    }

    struct { ULONG Length, Options; } ci{sizeof(ci), 0};   // SYSTEM_CODEINTEGRITY_INFORMATION
    if (NtQuerySystemInformation(static_cast<SYSTEM_INFORMATION_CLASS>(103), &ci, sizeof(ci), nullptr) >= 0)
        out.push_back(item(proto::HG_SYSTEM, proto::HEALTH_ALL, proto::HL_FINE, "Memory integrity", (ci.Options & 0x400) ? "on" : "off"));

    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers", 0, KEY_READ | KEY_WOW64_64KEY, &k) ==
        ERROR_SUCCESS) {
        DWORD mode = 0, n = sizeof(mode);
        if (RegQueryValueExW(k, L"HwSchMode", nullptr, nullptr, reinterpret_cast<LPBYTE>(&mode), &n) == ERROR_SUCCESS && (mode == 1 || mode == 2))
            out.push_back(item(proto::HG_SYSTEM, proto::HEALTH_ALL, proto::HL_FINE, "GPU scheduling",
                               mode == 2 ? "hardware-accelerated" : "handled by Windows"));
        RegCloseKey(k);
    }
    biosItem(out);
}

// ---- AMD RAID (RAIDXpert2) ----------------------------------------------------
// Windows sees an AMD RAID array as one disk and cannot say anything about the
// drives behind it. Two things can: the PCI bus still shows each NVMe member
// (as an "AMD-RAID Bottom Device") with its link, and RAIDXpert2's own
// command-line tool, when it is installed, lists the arrays and their disks.
const DEVPROPKEY kDeviceService = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 6};

const char* driveMaker(uint32_t vendor) {
    switch (vendor) {
        case 0x144D: return "Samsung";
        case 0x15B7: case 0x1B96: return "WD";
        case 0x1C5C: return "SK hynix";
        case 0xC0A9: return "Crucial";
        case 0x1344: return "Micron";
        case 0x2646: return "Kingston";
        case 0x1E0F: case 0x1179: return "Kioxia";
        case 0x8086: return "Intel";
        case 0x025E: return "Solidigm";
        case 0x1BB1: return "Seagate";
        case 0x1CC1: return "ADATA";
        case 0x1D97: return "Lexar";
        case 0x1E49: return "YMTC";
        case 0x1F40: return "Netac";
        case 0x1B4B: return "Marvell";
        case 0x1987: return "Phison";
        case 0x126F: return "Silicon Motion";
        default: return "";
    }
}

void raidMemberItems(std::vector<HealthItem>& out) {
    const ULONG flags = CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT;
    ULONG len = 0;
    if (CM_Get_Device_ID_List_SizeW(&len, L"PCI", flags) != CR_SUCCESS || len < 2) return;
    std::vector<wchar_t> list(len + 1, 0);
    if (CM_Get_Device_ID_ListW(L"PCI", list.data(), len, flags) != CR_SUCCESS) return;
    int n = 0;
    for (const wchar_t* p = list.data(); *p; p += wcslen(p) + 1) {
        DEVINST inst = 0;
        if (CM_Locate_DevNodeW(&inst, const_cast<DEVINSTID_W>(p), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) continue;
        wchar_t service[64] = {};
        DEVPROPTYPE type = 0;
        ULONG size = sizeof(service) - sizeof(wchar_t);
        if (CM_Get_DevNode_PropertyW(inst, &kDeviceService, &type, reinterpret_cast<PBYTE>(service), &size, 0) != CR_SUCCESS) continue;
        if (_wcsicmp(service, L"rcbottom") != 0) continue;
        Link l;
        if (!readLink(inst, l)) continue;   // a SATA controller in RAID mode has no link of its own worth showing
        n++;
        const char* maker = driveMaker(hexAfter(p, L"SUBSYS_") & 0xFFFF);
        out.push_back(item(proto::HG_STORAGE, proto::HEALTH_ALL, l.level(), fmt("RAID member %d link", n),
                           l.text() + (maker[0] ? std::string(DOT) + maker : std::string()), l.level() ? kLinkNote : ""));
    }
}

// Is anything on this machine actually driven by AMD's RAID drivers? Having
// RAIDXpert2 installed is not enough: without an AMD RAID device there is
// nothing to report, and nothing about RAID should appear at all.
bool amdRaidInUse() {
    for (const wchar_t* service : {L"rcraid", L"rcbottom"}) {
        const ULONG flags = CM_GETIDLIST_FILTER_SERVICE | CM_GETIDLIST_FILTER_PRESENT;
        ULONG len = 0;
        if (CM_Get_Device_ID_List_SizeW(&len, service, flags) != CR_SUCCESS || len < 2) continue;
        std::vector<wchar_t> list(len + 1, 0);
        if (CM_Get_Device_ID_ListW(service, list.data(), len, flags) == CR_SUCCESS && list[0]) return true;
    }
    return false;
}

std::wstring rcadmPath() {
    for (const wchar_t* var : {L"ProgramFiles(x86)", L"ProgramFiles", L"ProgramW6432"}) {
        wchar_t dir[MAX_PATH] = {};
        DWORD n = GetEnvironmentVariableW(var, dir, MAX_PATH);
        if (!n || n >= MAX_PATH) continue;
        std::wstring path = std::wstring(dir) + L"\\RAIDXpert2\\rcadm.exe";
        if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return path;
    }
    return {};
}

// Run a program with no window and nothing but a pipe for its output, and
// return what it printed. Empty if it could not be started or took too long.
std::string runCapture(const std::wstring& exe, const std::wstring& args, DWORD timeoutMs) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return {};
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    std::string out;
    // Hand the child exactly these handles, not everything this process happens to hold.
    HANDLE pass[2] = {wr, nul};
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<uint8_t> attrBuf(attrSize);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    if (nul != INVALID_HANDLE_VALUE && InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize)) {
        if (UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, pass, sizeof(pass), nullptr, nullptr)) {
            STARTUPINFOEXW si{};
            si.StartupInfo.cb = sizeof(si);
            si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
            si.StartupInfo.hStdInput = nul;
            si.StartupInfo.hStdOutput = wr;
            si.StartupInfo.hStdError = wr;
            si.lpAttributeList = attrs;
            std::wstring cmd = L"\"" + exe + L"\" " + args;
            const std::wstring dir = exe.substr(0, exe.find_last_of(L'\\'));
            PROCESS_INFORMATION pi{};
            if (CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                               nullptr, dir.c_str(), &si.StartupInfo, &pi)) {
                CloseHandle(wr);
                wr = nullptr;
                const ULONGLONG deadline = GetTickCount64() + timeoutMs;
                for (;;) {
                    DWORD avail = 0;
                    if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr)) break;   // it has finished and closed its end
                    if (avail) {
                        char buf[4096];
                        DWORD got = 0;
                        if (!ReadFile(rd, buf, std::min<DWORD>(avail, sizeof(buf)), &got, nullptr) || !got) break;
                        out.append(buf, got);
                        if (out.size() > 512 * 1024) break;
                        continue;
                    }
                    if (GetTickCount64() > deadline) {
                        TerminateProcess(pi.hProcess, 1);
                        out.clear();
                        break;
                    }
                    Sleep(25);
                }
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }
        }
        DeleteProcThreadAttributeList(attrs);
    }
    if (wr) CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    CloseHandle(rd);
    return out;
}

std::vector<std::string> words(const std::string& line) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && isspace(static_cast<unsigned char>(line[i]))) i++;
        size_t j = i;
        while (j < line.size() && !isspace(static_cast<unsigned char>(line[j]))) j++;
        if (j > i) out.push_back(line.substr(i, j - i));
        i = j;
    }
    return out;
}

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}

bool oneOf(const std::string& w, std::initializer_list<const char*> set) {
    for (const char* s : set)
        if (w == s) return true;
    return false;
}

// A size as rcadm prints it, "3725GB" or "3.7 TB": the token at i, with the next one when the unit stands apart.
std::string sizeAt(const std::vector<std::string>& w, size_t i) {
    const std::string& t = w[i];
    size_t d = 0;
    while (d < t.size() && (isdigit(static_cast<unsigned char>(t[d])) || t[d] == '.' || t[d] == ',')) d++;
    if (!d) return {};
    const std::string unit = lower(d < t.size() ? t.substr(d) : i + 1 < w.size() ? w[i + 1] : std::string());
    if (!oneOf(unit, {"mb", "gb", "tb", "mib", "gib", "tib"})) return {};
    double v = atof(t.substr(0, d).c_str());
    const char u = unit[0];
    if (u == 'm') v /= 1000.0;
    if (u == 't') v *= 1000.0;
    return v >= 1000.0 ? fmt("%.1f TB", v / 1000.0) : fmt("%.0f GB", v);
}

}   // namespace

namespace health {

// What `rcadm -M -qa` printed, as health rows. The tool prints tables: a list
// of controllers, of disks and of arrays, each row starting with its number.
// Written against AMD's description of those tables (RAID User Guide 53987),
// so it looks for the words a row must contain rather than fixed columns, and
// says nothing about a row it does not recognise.
std::vector<HealthItem> raidReport(const std::string& text) {
    std::vector<HealthItem> out;
    struct DiskRow { int number; std::string state, port, size; };
    std::vector<DiskRow> disks;
    int section = 0;   // 1 the array table, 2 the disk table
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        const std::string line = text.substr(pos, end - pos);
        pos = end + 1;
        const std::string low = lower(line);
        const std::vector<std::string> w = words(low);
        if (w.empty()) continue;
        const bool numbered = isdigit(static_cast<unsigned char>(w[0][0])) != 0;
        if (!numbered) {
            // A title or a table's heading tells us which table the rows below belong to.
            auto in = [&](const char* s) { return low.find(s) != std::string::npos; };
            const bool has = in("state");
            if (in("controller")) section = 0;
            else if (in("array") && (in("list") || in("---") || w.size() <= 3)) section = 1;
            else if (in("disk") && !in("array") && (in("list") || in("---") || w.size() <= 3)) section = 2;
            else if (has && (in("task") || in("o.s.") || in("hide"))) section = 1;
            else if (has && (in("port") || in("model") || in("serial") || in("trim"))) section = 2;
            continue;
        }
        const int number = atoi(w[0].c_str());
        if (section == 1) {
            std::string state, type, task, pct, size;
            for (size_t i = 1; i < w.size(); i++) {
                const std::string& t = w[i];
                if (state.empty() && oneOf(t, {"normal", "critical", "offline", "degraded", "failed"})) state = t;
                else if (type.empty() && (t.rfind("raid", 0) == 0 || oneOf(t, {"volume", "linear", "jbod"}))) type = t;
                else if (task.empty() && oneOf(t, {"transform", "check", "check_bitmap", "create", "restore", "rebuild", "zero", "secure_erase"})) task = t;
                else if (pct.empty() && t.size() > 1 && t.back() == '%' && isdigit(static_cast<unsigned char>(t[0]))) pct = t;
                else if (size.empty()) size = sizeAt(w, i);
            }
            if (state.empty()) continue;   // not an array's own row (the disks listed under it, for one)
            for (auto& t : w)
                if (t == "completed") task.clear();   // a task that has finished is not news
            for (char& c : type) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
            state[0] = static_cast<char>(toupper(static_cast<unsigned char>(state[0])));
            std::string value = (type.empty() ? "" : type + DOT) + state + (size.empty() ? "" : DOT + size);
            uint8_t level = proto::HL_FINE;
            std::string note;
            if (state == "Critical" || state == "Degraded") {
                level = proto::HL_BAD;
                note = "The array is running without its redundancy: a member disk has failed or gone missing. Back up, "
                       "then see RAIDXpert2 for which disk.";
            } else if (state != "Normal") {
                level = proto::HL_BAD;
                note = "The array is not available. See RAIDXpert2.";
            }
            if (!task.empty()) {
                value += DOT + task + (pct.empty() ? "" : " " + pct);
                level = std::max<uint8_t>(level, proto::HL_NOTE);
                note += (note.empty() ? "" : " ") + std::string("A background task is running on the array. It is slower until that finishes.");
            }
            out.push_back(item(proto::HG_STORAGE, proto::HEALTH_ALL, level, fmt("RAID array %d", number), value, note));
        } else if (section == 2) {
            DiskRow d{number, {}, {}, {}};
            bool optical = false;
            for (size_t i = 1; i < w.size(); i++) {
                const std::string& t = w[i];
                if (d.state.empty() && oneOf(t, {"online", "failed", "unknown", "offline", "missing"})) d.state = t;
                else if (d.port.empty() && oneOf(t, {"nvme", "sata", "ssd", "sas"})) d.port = t;
                else if (t == "atapi") optical = true;
                else if (d.size.empty()) d.size = sizeAt(w, i);
            }
            if (!d.state.empty() && !optical) disks.push_back(std::move(d));
        }
    }
    size_t healthy = 0;
    for (auto& d : disks) healthy += d.state == "online";
    for (auto& d : disks) {
        if (d.state == "online") continue;
        const bool failed = d.state == "failed";
        d.state[0] = static_cast<char>(toupper(static_cast<unsigned char>(d.state[0])));
        out.push_back(item(proto::HG_STORAGE, proto::HEALTH_ALL, failed ? proto::HL_BAD : proto::HL_WARN, fmt("RAID disk %d", d.number),
                           d.state + (d.size.empty() ? "" : DOT + d.size),
                           failed ? "RAIDXpert2 reports this disk as failed. Replace it and rebuild the array."
                                  : "RAIDXpert2 does not report this disk as online."));
    }
    if (healthy) {
        std::string kinds;
        for (auto& d : disks)
            if (d.state == "online" && !d.port.empty() && kinds.find(d.port) == std::string::npos) kinds += (kinds.empty() ? "" : ", ") + d.port;
        for (const char* k : {"nvme", "sata", "ssd", "sas"}) {
            size_t at = kinds.find(k);
            if (at != std::string::npos) kinds.replace(at, strlen(k), k[1] == 'v' ? "NVMe" : k[1] == 'a' && k[2] == 't' ? "SATA" : k[1] == 's' ? "SSD" : "SAS");
        }
        out.push_back(item(proto::HG_STORAGE, proto::HEALTH_ALL, proto::HL_FINE, "RAID disks",
                           fmt("%zu online", healthy) + (kinds.empty() ? "" : DOT + kinds)));
    }
    return out;
}

struct NicState {
    bool primed = false, up = false;
    uint64_t inErr = 0, outErr = 0, inDrop = 0, outDrop = 0;
    uint64_t bestSpeed = 0;
    unsigned drops = 0;             // times the link went away while we watched
    double lastDrop = -1e9, lastError = -1e9, lastDiscard = -1e9;
    uint64_t recentErrors = 0;
    std::string name;
    bool wifi = false;
};

struct TcpPoint { double t; uint64_t out, again; };

struct Probe::Impl {
    std::vector<HealthItem> slow;      // everything but the network, redone once a minute
    double slowAt = -1e9;
    std::vector<PciDev> pci;
    std::unordered_map<uint64_t, NicState> nics;
    std::deque<TcpPoint> tcp;          // the last half minute
    std::string retransmitter;
    double retransmitterAt = -1e9;

    // AMD RAID: the tool is slow to answer, so it is asked on a thread of its own.
    std::wstring raidTool;
    bool raidLooked = false;
    std::thread raidWorker;
    std::atomic<bool> raidBusy{false};
    std::mutex raidMu;
    std::vector<HealthItem> raid;      // its last answer
    double raidAt = -1e9;

    void network(const Context& ctx, std::vector<HealthItem>& out);
    void askRaid();
};

Probe::Probe() : d(new Impl) {}
Probe::~Probe() {
    if (d->raidWorker.joinable()) d->raidWorker.join();
}

void Probe::Impl::askRaid() {
    if (!raidLooked) {
        raidLooked = true;
        raidTool = rcadmPath();
    }
    if (raidTool.empty() || !amdRaidInUse()) {
        // No AMD RAID device here (or no tool to ask): say nothing about RAID.
        std::lock_guard<std::mutex> lk(raidMu);
        raid.clear();
        return;
    }
    const double now = seconds();
    if (!elevated()) {
        std::lock_guard<std::mutex> lk(raidMu);
        raid.clear();
        raid.push_back(item(proto::HG_STORAGE, proto::HEALTH_ALL, proto::HL_FINE, "RAID arrays", "needs administrator rights",
                            "RAIDXpert2 only answers an administrator."));
        return;
    }
    if (raidBusy || now - raidAt < 120) return;
    if (raidWorker.joinable()) raidWorker.join();
    raidAt = now;
    raidBusy = true;
    raidWorker = std::thread([this] {
        const std::string said = runCapture(raidTool, L"-M -qa", 20000);
        std::vector<HealthItem> rows = raidReport(said);
        if (rows.empty())
            rows.push_back(item(proto::HG_STORAGE, proto::HEALTH_ALL, proto::HL_FINE, "RAID arrays",
                                said.empty() ? "RAIDXpert2 did not answer" : "RAIDXpert2 answered, but not in a form Farsight reads"));
        {
            std::lock_guard<std::mutex> lk(raidMu);
            raid = std::move(rows);
        }
        raidBusy = false;
    });
}

void Probe::Impl::network(const Context& ctx, std::vector<HealthItem>& out) {
    const double now = seconds();
    PMIB_IF_TABLE2 tbl = nullptr;
    if (GetIfTable2(&tbl) != NO_ERROR || !tbl) return;

    struct Seen { const MIB_IF_ROW2* row; NicState* st; };
    std::vector<Seen> upNow;
    for (ULONG i = 0; i < tbl->NumEntries; i++) {
        const MIB_IF_ROW2& r = tbl->Table[i];
        if (!r.InterfaceAndOperStatusFlags.HardwareInterface || r.InterfaceAndOperStatusFlags.FilterInterface) continue;
        if (r.Type != IF_TYPE_ETHERNET_CSMACD && r.Type != IF_TYPE_IEEE80211) continue;
        const bool up = r.OperStatus == IfOperStatusUp;
        auto it = nics.find(r.InterfaceLuid.Value);
        if (it == nics.end()) {
            if (!up) continue;   // only adapters that have been connected while we watched
            it = nics.emplace(r.InterfaceLuid.Value, NicState{}).first;
            it->second.name = utf8(r.Description);
            it->second.wifi = r.Type == IF_TYPE_IEEE80211;
        }
        NicState& st = it->second;
        if (st.primed && st.up && !up) { st.drops++; st.lastDrop = now; }
        st.up = up;
        if (!up) {
            out.push_back(item(proto::HG_NETWORK, proto::HEALTH_ALL, proto::HL_WARN, "Link", "down" + std::string(DOT) + st.name,
                               "This adapter was connected earlier in this session."));
            st.primed = true;
            continue;
        }
        if (st.primed) {
            uint64_t e = (r.InErrors - st.inErr) + (r.OutErrors - st.outErr);
            if (r.InErrors >= st.inErr && r.OutErrors >= st.outErr && e) {
                if (now - st.lastError > 60) st.recentErrors = 0;
                st.recentErrors += e;
                st.lastError = now;
            }
            if (r.InDiscards > st.inDrop || r.OutDiscards > st.outDrop) st.lastDiscard = now;
        }
        st.inErr = r.InErrors; st.outErr = r.OutErrors; st.inDrop = r.InDiscards; st.outDrop = r.OutDiscards;
        st.primed = true;
        upNow.push_back({&r, &st});
    }

    // Busiest adapter first: its link is what the network panel's header shows.
    std::sort(upNow.begin(), upNow.end(), [](const Seen& a, const Seen& b) {
        return a.row->InOctets + a.row->OutOctets > b.row->InOctets + b.row->OutOctets;
    });
    const bool several = upNow.size() > 1;
    for (size_t k = 0; k < upNow.size(); k++) {
        const MIB_IF_ROW2& r = *upNow[k].row;
        NicState& st = *upNow[k].st;
        const std::string who = several ? utf8(r.Alias) + ": " : "";
        const uint64_t speed = std::min(r.ReceiveLinkSpeed, r.TransmitLinkSpeed);

        HealthItem link = item(proto::HG_NETWORK, proto::HEALTH_ALL, proto::HL_FINE, who + "Link",
                               (st.wifi ? "Wi-Fi " : "") + speedText(speed) + DOT + st.name);
        link.headline = k == 0;
        if (speed && speed < st.bestSpeed) {
            link.level = proto::HL_WARN;
            link.note = "It was " + speedText(st.bestSpeed) + " earlier in this session: the link renegotiated at a lower "
                        "speed, which usually means a failing cable or port.";
        } else if (!st.wifi && speed && speed < 1000000000ull) {
            link.level = proto::HL_WARN;
            link.note = "Wired links normally run at 1 Gbps or more. A lower speed usually means a damaged cable, a bad "
                        "port, or an old switch.";
        } else if (!st.wifi && speed) {
            // Windows does not say what an adapter is capable of, but its name often does.
            static const struct { const char* tag; uint64_t bps; } kinds[] = {
                {"100G", 100000000000ull}, {"40G", 40000000000ull}, {"25G", 25000000000ull}, {"10G", 10000000000ull},
                {"2.5G", 2500000000ull},   {"5G", 5000000000ull}};
            for (auto& k : kinds) {
                size_t at = st.name.find(k.tag);
                if (at == std::string::npos || (at > 0 && (isdigit(static_cast<unsigned char>(st.name[at - 1])) || st.name[at - 1] == '.')))
                    continue;
                if (speed < k.bps) {
                    link.level = proto::HL_NOTE;
                    link.note = "The adapter is a " + speedText(k.bps) + " model. The switch or router port it is plugged "
                                "into, or the cable, is holding it to " + speedText(speed) + ".";
                }
                break;
            }
        }
        st.bestSpeed = std::max(st.bestSpeed, speed);
        out.push_back(std::move(link));

        const bool erring = now - st.lastError < 60;
        std::string errors;
        if (r.InErrors || r.OutErrors || r.InDiscards || r.OutDiscards)
            errors = fmt("%llu received, %llu sent%sdiscards %llu in, %llu out (since boot)", r.InErrors, r.OutErrors, DOT,
                         r.InDiscards, r.OutDiscards);
        else
            errors = "none";
        HealthItem err = item(proto::HG_NETWORK, proto::HEALTH_ALL, proto::HL_FINE, who + "Errors", errors);
        if (erring) {
            err.level = proto::HL_WARN;
            err.note = fmt("%llu new in the last minute. Damaged frames usually mean a cable, connector or port problem.",
                           st.recentErrors);
        } else if (now - st.lastDiscard < 60) {
            err.level = proto::HL_NOTE;
            err.note = "Packets are being dropped for lack of buffer space. Short bursts under heavy load are normal.";
        }
        out.push_back(std::move(err));

        if (st.drops)
            out.push_back(item(proto::HG_NETWORK, proto::HEALTH_ALL, now - st.lastDrop < 600 ? proto::HL_WARN : proto::HL_NOTE,
                               who + "Link drops", fmt("%u while watching", st.drops),
                               "The connection went away and came back. Repeated drops point at the cable, the port or "
                               "the adapter's power saving."));

        wchar_t guid[64] = {};
        const GUID& ig = r.InterfaceGuid;
        swprintf_s(guid, L"{%08lX-%04hX-%04hX-%02X%02X-%02X%02X%02X%02X%02X%02X}", ig.Data1, ig.Data2, ig.Data3, ig.Data4[0],
                   ig.Data4[1], ig.Data4[2], ig.Data4[3], ig.Data4[4], ig.Data4[5], ig.Data4[6], ig.Data4[7]);
        for (const PciDev& dev : pci) {
            if (dev.cls != L"Net" || _wcsicmp(dev.netGuid.c_str(), guid) != 0) continue;
            if (dev.hasLink)
                out.push_back(item(proto::HG_NETWORK, proto::HEALTH_ALL, dev.link.level(), who + "PCIe link", dev.link.text(),
                                   dev.link.level() ? kLinkNote : ""));
            if (!dev.driver.empty()) out.push_back(item(proto::HG_NETWORK, proto::HEALTH_ALL, proto::HL_FINE, who + "Driver", dev.driver));
        }
    }
    FreeMibTable(tbl);

    // TCP retransmissions, over the last half minute so a single burst does not flicker.
    MIB_TCPSTATS v4{}, v6{};
    bool ok4 = GetTcpStatisticsEx(&v4, AF_INET) == NO_ERROR, ok6 = GetTcpStatisticsEx(&v6, AF_INET6) == NO_ERROR;
    if (ok4 || ok6) {
        TcpPoint cur{now, uint64_t(v4.dwOutSegs) + v6.dwOutSegs, uint64_t(v4.dwRetransSegs) + v6.dwRetransSegs};
        while (tcp.size() > 1 && now - tcp[1].t >= 30) tcp.pop_front();
        if (!tcp.empty() && (cur.out < tcp.front().out || cur.again < tcp.front().again)) tcp.clear();   // counters wrapped
        tcp.push_back(cur);
        if (!ctx.topRetransmitter.empty() && ctx.topRetransmits >= 3) {
            retransmitter = ctx.topRetransmitter;
            retransmitterAt = now;
        }
        const TcpPoint& old = tcp.front();
        const double span = cur.t - old.t;
        if (span >= 4) {
            const uint64_t sent = cur.out - old.out, again = cur.again - old.again;
            const double pct = sent ? again * 100.0 / sent : 0.0;
            HealthItem t = item(proto::HG_NETWORK, proto::HEALTH_ALL, proto::HL_FINE, "TCP retransmits",
                                sent < 100 ? std::string("quiet") : fmt("%.1f%% of segments sent (%.0f/s)", pct, again / span));
            // A machine that is barely talking reaches a percent or two from a few connection
            // attempts to hosts that are not there, so this needs real traffic before it speaks.
            const bool busy = sent >= 1000 && again >= 30;
            if (busy && pct >= 5.0) t.level = proto::HL_WARN;
            else if (busy && pct >= 2.0) t.level = proto::HL_NOTE;
            if (t.level) {
                t.note = "Data is having to be sent again: packet loss somewhere between this machine and what it is talking to.";
                if (now - retransmitterAt < 30) t.note += " Most are from " + retransmitter + ".";
            }
            out.push_back(std::move(t));
        }
    }
}

void Probe::sample(const Context& ctx, proto::Health& out) {
    Impl& s = *d;
    const double now = seconds();
    if (now - s.slowAt >= 60) {
        s.slowAt = now;
        s.slow.clear();
        s.pci = scanPci();
        cpuItems(s.slow);
        memoryItems(s.slow);
        gpuItems(ctx, s.pci, s.slow);
        storageItems(ctx, s.slow);
        raidMemberItems(s.slow);
        systemItems(s.slow);
        s.askRaid();
    }
    out.items = s.slow;
    {
        // What RAIDXpert2 last said goes with the rest of the storage lines.
        std::lock_guard<std::mutex> lk(s.raidMu);
        if (!s.raid.empty()) {
            size_t at = out.items.size();
            for (size_t i = out.items.size(); i-- > 0;)
                if (out.items[i].group == proto::HG_STORAGE) { at = i + 1; break; }
            out.items.insert(out.items.begin() + at, s.raid.begin(), s.raid.end());
        }
    }
    s.network(ctx, out.items);
}

}   // namespace health
