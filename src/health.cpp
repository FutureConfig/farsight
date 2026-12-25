// See health.h. Each check stands alone: if a machine does not answer one, that
// line is simply absent.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2ipdef.h>
#include <windows.h>
#include <winternl.h>
#include <winioctl.h>
#include <usbioctl.h>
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
#include <functional>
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

// ---- USB -------------------------------------------------------------------------
// How each device is linked and what went wrong, from the hub drivers' own records:
// the same requests USBView makes, answered without administrator rights. The one
// request that reaches a device itself, for its configuration descriptor (the power
// it asks for), can wake it from sleep, so it is made once per device and remembered.
// What current a port actually delivers, Windows cannot know: PC ports have no meter,
// only a cut-out, which shows up here as an overcurrent fault.
const GUID kUsbHubInterface = {0xf18a0e88, 0xc30c, 0x11d0, {0x88, 0x15, 0x00, 0xa0, 0xc9, 0x06, 0xbe, 0xd8}};
const DEVPROPKEY kDriverKey = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 11};
const DEVPROPKEY kBusReportedName = {{0x540b947e, 0x8b40, 0x45bc, {0xa8, 0xa2, 0x6a, 0x0b, 0x89, 0x4c, 0xbd, 0xa2}}, 4};
const DEVPROPKEY kLocationInfo = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 15};
const DEVPROPKEY kBusNumber = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 23};
const DEVPROPKEY kAddress = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 30};
// The physical thing a device is part of. Both halves of a USB 3 hub report the same one, which is how
// Windows pairs them; everything built into the computer shares the computer's own.
const DEVPROPKEY kContainerId = {{0x8c7ed206, 0x3f8a, 0x4827, {0xb3, 0xab, 0xae, 0x9e, 0x1f, 0xae, 0xfc, 0x6c}}, 2};
const GUID kThisComputer = {0x00000000, 0x0000, 0x0000, {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff}};

bool propGuid(DEVINST inst, const DEVPROPKEY& key, GUID& out) {
    DEVPROPTYPE type = 0;
    ULONG size = sizeof(out);
    return CM_Get_DevNode_PropertyW(inst, &key, &type, reinterpret_cast<PBYTE>(&out), &size, 0) == CR_SUCCESS &&
           type == DEVPROP_TYPE_GUID;
}

enum UsbSpeed : uint8_t { US_LOW, US_FULL, US_HIGH, US_SUPER, US_SUPERPLUS };

struct UsbAsk {   // what a device's configuration descriptor says about power
    int ma = -1;  // the most current it may draw from the port, -1 when it did not say
    bool selfPowered = false;
};

struct UsbPort {
    int hub = -1, number = 0;
    int status = NoDeviceConnected;
    bool isHub = false, typeC = false, usb3 = false;   // usb3: the port itself carries USB 3
    uint8_t speed = US_HIGH;
    uint64_t bps = 0;                                  // the exact rate, when the hub reports one
    bool canSuper = false, canSuperPlus = false;       // what the device says it can do
    std::wstring companionHub;                         // the other half of the same connector
    int companionPort = 0;
    std::wstring childHub;                             // for a hub: its key
    GUID container{};                                  // the physical thing it is part of, unless that is the computer
    bool hasContainer = false;
    DEVINST inst = 0;
    std::string name;
    uint16_t vid = 0, pid = 0;
    UsbAsk ask;
    double reserved = 0;                               // bytes/s held for its periodic streams
    std::string place;                                 // where it is plugged in, as the USB trace names it: "17.0.0/6.1.4"
    int depth = 0;                                     // hubs between it and the computer
    // Its own finding about the link, if any, and the hub above it that holds it back, if one does.
    uint8_t level = proto::HL_FINE;
    std::string why;
    int limitedBy = -1;
};

struct UsbHub {
    std::wstring key;
    DEVINST inst = 0;
    std::string name;    // for a root hub, its controller's
    std::string where;   // for a root hub, where its controller sits ("PCI bus 16, device 0, function 3")
    std::string pci;     // ... and the same as the USB trace gives it ("16.0.3")
    bool root = false, busPowered = false;
    int upPort = -1;     // the port it is plugged into; -1 for a root hub
    std::vector<int> ports;
};

struct UsbScan {
    std::vector<UsbHub> hubs;
    std::vector<UsbPort> ports;
    std::unordered_map<DEVINST, int> byInst;

    const UsbPort* at(const std::wstring& hubKey, int number) const {
        for (const UsbHub& h : hubs)
            if (h.key == hubKey)
                for (int p : h.ports)
                    if (ports[p].number == number) return &ports[p];
        return nullptr;
    }
    // The port a device sits on, found from the device or anything below it (a drive's volume, say).
    int portOf(DEVINST inst) const {
        for (int up = 0; up < 8 && inst; up++) {
            auto it = byInst.find(inst);
            if (it != byInst.end()) return it->second;
            DEVINST parent = 0;
            if (CM_Get_Parent(&parent, inst, 0) != CR_SUCCESS) break;
            inst = parent;
        }
        return -1;
    }
};

std::wstring usbKey(std::wstring p) {   // a hub's interface name, however it was spelled
    if (p.rfind(L"\\\\?\\", 0) == 0 || p.rfind(L"\\\\.\\", 0) == 0) p.erase(0, 4);
    for (auto& c : p) c = towupper(c);
    return p;
}

std::string trimmed(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t a = s.find_first_not_of(' ');
    return a == std::string::npos ? std::string() : s.substr(a);
}

// A device's driver key or a child hub's name: both requests answer in the same shape.
std::wstring hubNodeName(HANDLE hub, int port, DWORD code) {
    alignas(8) uint8_t buf[2048] = {};
    auto* n = reinterpret_cast<USB_NODE_CONNECTION_NAME*>(buf);
    n->ConnectionIndex = port;
    DWORD got = 0;
    if (!DeviceIoControl(hub, code, n, sizeof(buf) - 4, n, sizeof(buf) - 4, &got, nullptr)) return {};
    return n->NodeName;
}

UsbAsk askOf(HANDLE hub, int port, bool superSpeed) {
    UsbAsk a;
    alignas(8) uint8_t buf[sizeof(USB_DESCRIPTOR_REQUEST) + sizeof(USB_CONFIGURATION_DESCRIPTOR)] = {};
    auto* r = reinterpret_cast<USB_DESCRIPTOR_REQUEST*>(buf);
    r->ConnectionIndex = port;
    r->SetupPacket.wValue = USB_CONFIGURATION_DESCRIPTOR_TYPE << 8;
    r->SetupPacket.wLength = sizeof(USB_CONFIGURATION_DESCRIPTOR);
    DWORD got = 0;
    if (!DeviceIoControl(hub, IOCTL_USB_GET_DESCRIPTOR_FROM_NODE_CONNECTION, buf, sizeof(buf), buf, sizeof(buf), &got, nullptr) ||
        got < sizeof(buf))
        return a;
    const auto* cd = reinterpret_cast<const USB_CONFIGURATION_DESCRIPTOR*>(r->Data);
    if (cd->bDescriptorType != USB_CONFIGURATION_DESCRIPTOR_TYPE) return a;
    a.ma = cd->MaxPower * (superSpeed ? 8 : 2);   // counted in 8 mA steps at USB 3 speeds, 2 mA below
    a.selfPowered = (cd->bmAttributes & 0x40) != 0;
    return a;
}

UsbScan scanUsb(std::unordered_map<std::wstring, UsbAsk>& asked) {
    UsbScan s;
    // Every USB device by its driver key, which is how a hub names what is on its ports.
    struct Known { DEVINST inst; std::string name; };
    std::unordered_map<std::wstring, Known> known;
    {
        const ULONG flags = CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT;
        ULONG len = 0;
        if (CM_Get_Device_ID_List_SizeW(&len, L"USB", flags) == CR_SUCCESS && len > 1) {
            std::vector<wchar_t> list(len + 1, 0);
            if (CM_Get_Device_ID_ListW(L"USB", list.data(), len, flags) == CR_SUCCESS)
                for (const wchar_t* p = list.data(); *p; p += wcslen(p) + 1) {
                    DEVINST inst = 0;
                    if (CM_Locate_DevNodeW(&inst, const_cast<DEVINSTID_W>(p), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) continue;
                    const std::wstring key = propText(inst, kDriverKey);
                    if (key.empty()) continue;
                    // What the device calls itself ("iPhone") says more than its driver's name ("Apple Mobile Device USB Composite Device").
                    std::string name = trimmed(utf8(propText(inst, kBusReportedName).c_str()));
                    if (name.empty()) name = trimmed(utf8(propText(inst, kDeviceName).c_str()));
                    known[key] = {inst, name};
                }
        }
    }
    ULONG len = 0;
    GUID cls = kUsbHubInterface;
    if (CM_Get_Device_Interface_List_SizeW(&len, &cls, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || len < 2) return s;
    std::vector<wchar_t> list(len + 1, 0);
    if (CM_Get_Device_Interface_ListW(&cls, nullptr, list.data(), len, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS) return s;
    for (const wchar_t* path = list.data(); *path; path += wcslen(path) + 1) {
        HANDLE h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) h = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        UsbHub hub;
        hub.key = usbKey(path);
        wchar_t id[512] = {};
        DEVPROPTYPE type = 0;
        ULONG size = sizeof(id) - sizeof(wchar_t);
        if (CM_Get_Device_Interface_PropertyW(path, &kInstanceId, &type, reinterpret_cast<PBYTE>(id), &size, 0) == CR_SUCCESS)
            CM_Locate_DevNodeW(&hub.inst, id, CM_LOCATE_DEVNODE_NORMAL);
        DWORD got = 0;
        int count = 0;
        USB_NODE_INFORMATION ni{};
        if (DeviceIoControl(h, IOCTL_USB_GET_NODE_INFORMATION, &ni, sizeof(ni), &ni, sizeof(ni), &got, nullptr)) {
            count = ni.u.HubInformation.HubDescriptor.bNumberOfPorts;
            hub.busPowered = ni.u.HubInformation.HubIsBusPowered != 0;
        }
        USB_HUB_INFORMATION_EX hx{};
        if (DeviceIoControl(h, IOCTL_USB_GET_HUB_INFORMATION_EX, &hx, sizeof(hx), &hx, sizeof(hx), &got, nullptr)) {
            hub.root = hx.HubType == UsbRootHub;
            count = hx.HighestPortNumber;
        }
        if (hub.root) {
            // A root hub is its controller: "AMD USB 3.20 eXtensible Host Controller - 1.10 (Microsoft)", less the driver's part.
            DEVINST ctl = 0;
            if (hub.inst && CM_Get_Parent(&ctl, hub.inst, 0) == CR_SUCCESS) {
                hub.name = utf8(propText(ctl, kDeviceName).c_str());
                hub.where = utf8(propText(ctl, kLocationInfo).c_str());
                uint32_t bus = 0, address = 0;   // a PCI address is the device number above the function number
                if (propU32(ctl, kBusNumber, bus) && propU32(ctl, kAddress, address))
                    hub.pci = fmt("%u.%u.%u", bus, address >> 16, address & 0xFFFF);
            }
            hub.busPowered = false;
            const size_t dash = hub.name.find(" - ");
            if (dash != std::string::npos) hub.name.resize(dash);
            if (hub.name.empty()) hub.name = "USB controller";
        } else if (hub.inst) {
            hub.name = trimmed(utf8(propText(hub.inst, kBusReportedName).c_str()));
            if (hub.name.empty()) hub.name = utf8(propText(hub.inst, kDeviceName).c_str());
        }
        const int hubIndex = static_cast<int>(s.hubs.size());
        for (int n = 1; n <= count && n < 128; n++) {
            alignas(8) uint8_t buf[sizeof(USB_NODE_CONNECTION_INFORMATION_EX) + 64 * sizeof(USB_PIPE_INFO)] = {};
            auto* ci = reinterpret_cast<USB_NODE_CONNECTION_INFORMATION_EX*>(buf);
            ci->ConnectionIndex = n;
            if (!DeviceIoControl(h, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX, ci, sizeof(buf), ci, sizeof(buf), &got, nullptr)) continue;
            UsbPort p;
            p.hub = hubIndex;
            p.number = n;
            p.status = ci->ConnectionStatus;
            USB_NODE_CONNECTION_INFORMATION_EX_V2 v2{};
            v2.ConnectionIndex = n;
            v2.Length = sizeof(v2);
            v2.SupportedUsbProtocols.ul = 0x7;
            const bool haveV2 = DeviceIoControl(h, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX_V2, &v2, sizeof(v2), &v2, sizeof(v2), &got, nullptr) != 0;
            if (haveV2) p.usb3 = v2.SupportedUsbProtocols.Usb300;
            alignas(8) uint8_t cb[1024] = {};
            auto* pc = reinterpret_cast<USB_PORT_CONNECTOR_PROPERTIES*>(cb);
            pc->ConnectionIndex = n;
            if (DeviceIoControl(h, IOCTL_USB_GET_PORT_CONNECTOR_PROPERTIES, pc, sizeof(cb) - 4, pc, sizeof(cb) - 4, &got, nullptr)) {
                p.typeC = pc->UsbPortProperties.PortConnectorIsTypeC;
                p.companionPort = pc->CompanionPortNumber;
                if (p.companionPort && pc->CompanionHubSymbolicLinkName[0]) p.companionHub = usbKey(pc->CompanionHubSymbolicLinkName);
            }
            if (p.status != NoDeviceConnected) {
                p.isHub = ci->DeviceIsHub != 0;
                p.vid = ci->DeviceDescriptor.idVendor;
                p.pid = ci->DeviceDescriptor.idProduct;
                // The old speed field says "high" for anything faster; the newer flags tell them apart.
                p.speed = ci->Speed == UsbLowSpeed ? US_LOW : ci->Speed == UsbFullSpeed ? US_FULL : US_HIGH;
                if (haveV2 && v2.Flags.DeviceIsOperatingAtSuperSpeedPlusOrHigher) p.speed = US_SUPERPLUS;
                else if ((haveV2 && v2.Flags.DeviceIsOperatingAtSuperSpeedOrHigher) || ci->Speed >= UsbSuperSpeed) p.speed = US_SUPER;
                if (haveV2) {
                    p.canSuper = v2.Flags.DeviceIsSuperSpeedCapableOrHigher;
                    p.canSuperPlus = v2.Flags.DeviceIsSuperSpeedPlusCapableOrHigher;
                }
                if (p.speed == US_SUPERPLUS) {
                    USB_NODE_CONNECTION_SUPERSPEEDPLUS_INFORMATION sp{};
                    sp.ConnectionIndex = n;
                    sp.Length = sizeof(sp);
                    if (DeviceIoControl(h, IOCTL_USB_GET_NODE_CONNECTION_SUPERSPEEDPLUS_INFORMATION, &sp, sizeof(sp), &sp, sizeof(sp), &got, nullptr)) {
                        ULONG raw = 0;
                        memcpy(&raw, &sp.RxSuperSpeedPlus, sizeof(raw));
                        const uint64_t mantissa = raw >> 16, exponent = (raw >> 4) & 3;
                        const uint64_t unit = exponent == 3 ? 1000000000ull : exponent == 2 ? 1000000ull : exponent == 1 ? 1000ull : 1ull;
                        p.bps = mantissa * unit * (sp.RxLaneCount + 1);   // the field counts lanes beyond the first
                    }
                }
                if (p.isHub) p.childHub = usbKey(hubNodeName(h, n, IOCTL_USB_GET_NODE_CONNECTION_NAME));
                const std::wstring driverKey = hubNodeName(h, n, IOCTL_USB_GET_NODE_CONNECTION_DRIVERKEY_NAME);
                auto k = known.find(driverKey);
                if (k != known.end()) {
                    p.inst = k->second.inst;
                    p.name = k->second.name;
                    GUID g{};
                    if (propGuid(p.inst, kContainerId, g) && !IsEqualGUID(g, GUID{}) && !IsEqualGUID(g, kThisComputer)) {
                        p.container = g;
                        p.hasContainer = true;
                    }
                }
                if (p.name.empty()) p.name = fmt("USB device %04x:%04x", p.vid, p.pid);
                if (p.status == DeviceConnected && !driverKey.empty()) {
                    const std::wstring cacheKey = driverKey + L"|" + std::to_wstring(p.vid) + L":" + std::to_wstring(p.pid);
                    auto c = asked.find(cacheKey);
                    if (c == asked.end()) c = asked.emplace(cacheKey, askOf(h, n, p.speed >= US_SUPER)).first;
                    p.ask = c->second;
                }
                // Time held on the bus for streams that cannot wait: audio, video, input. Worked out from the
                // endpoints in use now, as XP's controller "Bandwidth" tab did; a lower bound at USB 3 speeds,
                // where bursts are described elsewhere.
                for (ULONG i = 0; i < ci->NumberOfOpenPipes && i < 64; i++) {
                    const USB_ENDPOINT_DESCRIPTOR& ep = ci->PipeList[i].EndpointDescriptor;
                    const int kind = ep.bmAttributes & 3;   // 1 isochronous, 3 interrupt
                    if (kind != 1 && kind != 3) continue;
                    double bytes = ep.wMaxPacketSize & 0x7FF;
                    const int interval = std::max<int>(ep.bInterval, 1);
                    double perSecond;
                    if (p.speed >= US_HIGH) {
                        if (p.speed == US_HIGH) bytes *= 1 + ((ep.wMaxPacketSize >> 11) & 3);
                        perSecond = 8000.0 / (1 << std::min(interval - 1, 15));
                    } else {
                        perSecond = kind == 1 ? 1000.0 / (1 << std::min(interval - 1, 15)) : 1000.0 / interval;
                    }
                    p.reserved += bytes * perSecond;
                }
            }
            hub.ports.push_back(static_cast<int>(s.ports.size()));
            s.ports.push_back(std::move(p));
        }
        CloseHandle(h);
        s.hubs.push_back(std::move(hub));
    }
    for (int i = 0; i < static_cast<int>(s.ports.size()); i++) {
        UsbPort& p = s.ports[i];
        if (p.inst) s.byInst[p.inst] = i;
        if (!p.isHub || p.childHub.empty()) continue;
        for (UsbHub& h : s.hubs)
            if (h.key == p.childHub) h.upPort = i;
    }
    // Each port's place, as the USB trace names it: the controller, then the port number at each hub on the way.
    std::function<void(const UsbHub&, const std::string&, int)> place = [&](const UsbHub& hub, const std::string& prefix, int depth) {
        for (int i : hub.ports) {
            UsbPort& p = s.ports[i];
            p.place = prefix + std::to_string(p.number);
            p.depth = depth;
            if (p.childHub.empty() || depth >= 6) continue;
            for (const UsbHub& c : s.hubs)
                if (c.key == p.childHub) place(c, p.place + ".", depth + 1);
        }
    };
    for (const UsbHub& h : s.hubs)
        if (h.root && !h.pci.empty()) place(h, h.pci + "/", 0);
    // Links running below what the device can do. Each is told once, where it starts: a dock
    // held to USB 2 is the finding, not every hub and device inside it.
    auto upOf = [&](const UsbPort& p) { return s.hubs[p.hub].upPort >= 0 ? &s.ports[s.hubs[p.hub].upPort] : nullptr; };
    auto rootOf = [&](const UsbPort& p) {   // the controller's root hub it hangs from
        int h = p.hub;
        for (int guard = 0; guard < 8 && s.hubs[h].upPort >= 0; guard++) h = s.ports[s.hubs[h].upPort].hub;
        return h;
    };
    auto held = [&](const UsbPort& p) {
        if (p.status != DeviceConnected) return false;
        if (p.canSuperPlus && p.speed == US_SUPER) return true;
        if (!p.canSuper || p.speed > US_HIGH) return false;
        // The USB 2 half of a USB 3 hub, with its USB 3 half on the connector's other port, is how a hub is built.
        const UsbPort* other = p.companionHub.empty() ? nullptr : s.at(p.companionHub, p.companionPort);
        if (other && other->status == DeviceConnected && other->speed >= US_SUPER) return false;
        // Inside a dock its USB 2 and USB 3 hubs can be separate chips that number their ports differently, so the
        // other half sits on another port. Both halves report the same container, and hang from the same controller.
        if (p.isHub && p.hasContainer)
            for (const UsbPort& q : s.ports)
                if (q.isHub && q.status == DeviceConnected && q.speed >= US_SUPER && q.hasContainer &&
                    IsEqualGUID(q.container, p.container) && rootOf(q) == rootOf(p))
                    return false;
        return true;
    };
    for (UsbPort& p : s.ports) {
        if (!held(p)) continue;
        const UsbPort* up = upOf(p);
        if (up && held(*up)) continue;   // the hub above is held back too, and is the one to fix
        if (p.speed == US_SUPER) {
            p.level = proto::HL_NOTE;
            p.why = "The port, or a hub or cable in between, tops out at 5 Gbps. A 10 Gbps port would be faster.";
        } else if (!p.companionHub.empty() || p.usb3 || (up && up->canSuper)) {
            p.level = proto::HL_WARN;
            p.why = "The port and the device both do USB 3, but their USB 3 link is not up. Usually a cable that only "
                    "carries USB 2 (charging cables and some Thunderbolt 3 cables), or a plug not fully in; turning a "
                    "USB-C plug over is worth a try.";
        } else if (!up) {
            p.level = proto::HL_NOTE;
            p.why = "It is in a USB 2 port. Any USB 3 port would be faster.";
        } else {
            p.level = proto::HL_NOTE;
            p.why = "A USB 2 hub between it and the computer holds it to 480 Mbps.";
        }
    }
    // Everything below a held-back hub shares its limit.
    for (UsbPort& p : s.ports) {
        if (p.status == NoDeviceConnected) continue;
        for (int up = s.hubs[p.hub].upPort, guard = 0; up >= 0 && guard < 8; up = s.hubs[s.ports[up].hub].upPort, guard++)
            if (s.ports[up].level > proto::HL_FINE && s.ports[up].isHub) p.limitedBy = up;
    }
    return s;
}

std::string usbSpeedText(const UsbPort& p) {
    switch (p.speed) {
        case US_LOW: return "1.5 Mbps";
        case US_FULL: return "12 Mbps";
        case US_HIGH: return "480 Mbps";
        case US_SUPER: return "5 Gbps";
        default: return p.bps ? speedText(p.bps) : "10 Gbps";
    }
}

std::string usbCanText(const UsbPort& p) {
    return p.canSuperPlus && p.speed < US_SUPERPLUS ? "can do 10 Gbps or more" : "can do USB 3";
}

std::string rateText(double bytesPerSecond) {
    return bytesPerSecond >= 1e6 ? fmt("%.1f MB/s", bytesPerSecond / 1e6) : fmt("%.0f KB/s", bytesPerSecond / 1e3);
}

// How many devices hang below a hub, hubs inside them not counted.
int usbBelow(const UsbScan& s, const UsbPort& hubPort) {
    int n = 0;
    for (const UsbHub& h : s.hubs) {
        if (h.key != hubPort.childHub) continue;
        for (int i : h.ports) {
            const UsbPort& p = s.ports[i];
            if (p.status == NoDeviceConnected) continue;
            n += p.isHub ? usbBelow(s, p) : 1;
        }
    }
    return n;
}

// The bus time everything below a hub holds, all of which crosses the hub's own link.
double usbReservedBelow(const UsbScan& s, const UsbPort& hubPort) {
    double sum = 0;
    for (const UsbHub& h : s.hubs) {
        if (h.key != hubPort.childHub) continue;
        for (int i : h.ports) {
            const UsbPort& p = s.ports[i];
            if (p.status == NoDeviceConnected) continue;
            sum += p.reserved + (p.isHub ? usbReservedBelow(s, p) : 0);
        }
    }
    return sum;
}

double usbLinkBytes(const UsbPort& p) {   // the link's raw rate, in bytes a second
    switch (p.speed) {
        case US_LOW: return 1.5e6 / 8;
        case US_FULL: return 12e6 / 8;
        case US_HIGH: return 480e6 / 8;
        case US_SUPER: return 5e9 / 8;
        default: return (p.bps ? static_cast<double>(p.bps) : 10e9) / 8;
    }
}

// What a link carries in practice, in bytes a second, once the protocol has taken its share: USB 2 splits
// it between both directions, USB 3 has it each way.
double usbUsable(const UsbPort& p) {
    switch (p.speed) {
        case US_LOW: return 150e3;
        case US_FULL: return 1e6;
        case US_HIGH: return 40e6;
        case US_SUPER: return 450e6;
        default: return (p.bps ? static_cast<double>(p.bps) : 10e9) / 10;   // 10 Gbps: about 1 GB/s
    }
}

struct UsbLoad {
    double in = 0, out = 0;   // bytes a second: device to computer, and back
};

// What crosses each USB link, from the administrator's trace of transfers.
struct UsbTraffic {
    bool traced = false;            // transfers are being counted
    bool ready = false;             // and there was an earlier count to measure from
    double seconds = 0;             // the stretch measured
    double span = 0;                // how far back the peaks go: up to a minute
    std::vector<UsbLoad> through;   // per port: what crosses its link (for a hub, everything below it)
    std::vector<double> peak;       // per port: the most that crossed it, in bytes a second, over the last minute
    std::vector<double> peakBusy;   // ... and the most of its link that took
};

double usbBusy(const UsbPort& p, const UsbLoad& l) {
    return (p.speed >= US_SUPER ? std::max(l.in, l.out) : l.in + l.out) / usbUsable(p);
}

std::string loadText(const UsbLoad& l) {
    const double all = l.in + l.out;
    if (l.out < all * 0.05) return rateText(l.in) + " in";
    if (l.in < all * 0.05) return rateText(l.out) + " out";
    return rateText(l.in) + " in, " + rateText(l.out) + " out";
}

std::string busyText(double busy) { return busy >= 0.95 ? std::string("full") : fmt("%.0f%% busy", busy * 100); }

std::string lately(const UsbTraffic& t) {   // "the last minute", or as long as there has been
    return t.span >= 55 ? std::string("the last minute") : fmt("the last %.0f seconds", std::max(t.span, t.seconds));
}

void usbItems(const UsbScan& s, const UsbTraffic& t, std::vector<HealthItem>& all) {
    if (s.hubs.empty()) return;
    std::vector<HealthItem> out;   // the findings, which follow the line that sums up
    int devices = 0, hubs = 0;
    for (const UsbPort& p : s.ports) {
        if (p.status == NoDeviceConnected) continue;
        (p.isHub ? hubs : devices)++;
        const UsbHub& hub = s.hubs[p.hub];
        const std::string where = fmt("Port %d of %s", p.number, hub.name.c_str()) + (p.typeC ? " (USB-C)" : "");
        // Faults the hub driver reports for the port.
        switch (p.status) {
            case DeviceFailedEnumeration:
            case DeviceGeneralFailure:
                out.push_back(item(proto::HG_USB, proto::HEALTH_ALL, proto::HL_WARN, "USB port", where + ": a device that would not start",
                                   "Windows sees something plugged in but cannot talk to it. Usually a faulty cable or device, a "
                                   "plug not fully in, or too little power."));
                break;
            case DeviceCausedOvercurrent:
                out.push_back(item(proto::HG_USB, proto::HEALTH_ALL, proto::HL_BAD, "USB power", where + ": switched off, drawing too much current",
                                   "The device or its cable tried to draw more current than the port can give, and the port cut it "
                                   "off. Unplug it: a damaged cable or device does this, and the port may stay off until a restart."));
                break;
            case DeviceNotEnoughPower: {
                std::string why = p.ask.ma > 0 ? fmt("It asks for %d mA. ", p.ask.ma) : std::string();
                why += hub.busPowered ? "The hub it is on has no power supply of its own, so each of its ports gives 100 mA. Plug it "
                                        "into the computer, or give the hub a power supply."
                                      : "A USB 2 port gives 500 mA and a USB 3 port 900 mA. Plug it into a hub with its own power "
                                        "supply, or give the device its own.";
                out.push_back(item(proto::HG_USB, proto::HEALTH_ALL, proto::HL_WARN, "USB power", p.name + " needs more power than its port gives", why));
                break;
            }
            case DeviceNotEnoughBandwidth:
                out.push_back(item(proto::HG_USB, proto::HEALTH_ALL, proto::HL_WARN, "USB bandwidth", p.name + " could not get the bandwidth it needs",
                                   "The audio, video and input devices on this controller already hold its time. Move it to a port "
                                   "on another controller, or unplug a camera or audio device."));
                break;
            case DeviceHubNestedTooDeeply:
                out.push_back(item(proto::HG_USB, proto::HEALTH_ALL, proto::HL_WARN, "USB port", p.name + " is too many hubs deep",
                                   "USB allows five hubs in a row. Plug it in closer to the computer."));
                break;
            case DeviceInLegacyHub:
                out.push_back(item(proto::HG_USB, proto::HEALTH_ALL, proto::HL_NOTE, "USB port", p.name + " is behind a hub that limits it",
                                   "Windows reports it is connected through an older hub."));
                break;
            default:
                break;
        }
        if (p.level > proto::HL_FINE) {
            std::string why = p.why;
            if (p.isHub) {
                const int n = usbBelow(s, p);
                why = fmt("Everything on it%s is limited to %s. ", n ? fmt(" (%d device%s)", n, n == 1 ? "" : "s").c_str() : "",
                          usbSpeedText(p).c_str()) + why;
            }
            // Whether the limit is costing anything: what the link has had to carry lately.
            const size_t i = static_cast<size_t>(&p - s.ports.data());
            if (t.ready && t.peak[i] >= 1e6)
                why += " Over " + lately(t) + " it carried up to " + rateText(t.peak[i]) + ", " +
                       (t.peakBusy[i] >= 0.95 ? std::string("all") : fmt("about %.0f%%", t.peakBusy[i] * 100)) + " of what a " +
                       usbSpeedText(p) + " link carries.";
            else if (t.ready && t.peak[i] >= 10e3)
                why += " Over " + lately(t) + " it carried at most " + rateText(t.peak[i]) + ".";
            else if (t.ready)
                why += " Nothing much has crossed it over " + lately(t) + ".";
            out.push_back(item(proto::HG_USB, proto::HEALTH_ALL, p.level, "USB link",
                               p.name + " at " + usbSpeedText(p) + DOT + usbCanText(p), why));
        }
        // A hub whose devices' streams fill most of its link: USB lets them hold at most 80% of it (90% at USB 3 speeds).
        if (p.isHub && p.status == DeviceConnected) {
            auto shareOf = [&](const UsbPort& h) { return usbReservedBelow(s, h) / usbLinkBytes(h); };
            const double share = shareOf(p);
            const int up = hub.upPort;   // a dock's inner hubs carry the same streams: told once, at the outermost
            if (share >= 0.6 && !(up >= 0 && shareOf(s.ports[up]) >= 0.6))
                out.push_back(item(proto::HG_USB, proto::HEALTH_ALL, proto::HL_NOTE, "USB bandwidth",
                                   fmt("Devices on %s hold %.0f%% of its link", p.name.c_str(), share * 100),
                                   "Audio, video and input streams may hold at most 80% of a USB link, so another camera or audio "
                                   "device on this hub may not start. Moving one to a port of its own spreads the load."));
        }
    }
    // Every device, the way XP's hub "Power" and controller "Bandwidth" tabs listed them: the power each
    // asks for and the share of the bus it holds. Both are what the device declares, not a measurement.
    std::vector<std::string> lines;
    std::function<void(const UsbHub&, int)> walk = [&](const UsbHub& hub, int depth) {
        for (int i : hub.ports) {
            const UsbPort& p = s.ports[i];
            if (p.status == NoDeviceConnected) continue;
            const bool fault = p.status != DeviceConnected && p.status != DeviceEnumerating && p.status != DeviceReset;
            std::string line = p.level > proto::HL_FINE || fault ? "!" : "";
            line += std::string(2 * depth, ' ') + p.name + DOT + usbSpeedText(p);
            if (p.level > proto::HL_FINE) line += " (" + usbCanText(p) + ")";
            if (p.ask.ma > 0) line += fmt("%sasks for %d mA", DOT, p.ask.ma);
            else if (p.ask.selfPowered) line += DOT + std::string("own power");
            if (p.reserved >= 10e3) line += DOT + std::string("reserves ") + (p.speed >= US_SUPER ? "at least " : "") + rateText(p.reserved);
            const UsbHub* child = nullptr;
            if (p.isHub)
                for (const UsbHub& c : s.hubs)
                    if (c.key == p.childHub) child = &c;
            if (child && child->busPowered) line += DOT + std::string("no power supply: 100 mA a port");
            if (child && depth == 0) {   // what its devices hold of the one link they all share
                const double below = usbReservedBelow(s, p);
                if (below >= 10e3) {
                    const double pct = 100 * below / usbLinkBytes(p);
                    line += DOT + std::string("devices on it reserve ") + rateText(below) +
                            (pct < 1 ? std::string(", under 1% of its link") : fmt(", %.0f%% of its link", pct));
                }
            }
            if (t.ready && t.through[i].in + t.through[i].out >= 10e3) {   // what crosses its link now
                line += DOT + loadText(t.through[i]) + " now";
                const double busy = usbBusy(p, t.through[i]);
                if (busy >= 0.05) line += ", link " + busyText(busy);
            }
            lines.push_back(std::move(line));
            if (child) walk(*child, depth + 1);
        }
    };
    for (const UsbHub& hub : s.hubs) {
        if (!hub.root) continue;
        auto used = [&](const UsbHub& h) {
            for (int i : h.ports)
                if (s.ports[i].status != NoDeviceConnected) return true;
            return false;
        };
        if (!used(hub)) continue;
        // Machines often have several controllers by the same name; where each sits tells them apart.
        bool twin = false;
        for (const UsbHub& other : s.hubs) twin = twin || (&other != &hub && other.root && other.name == hub.name && used(other));
        lines.push_back("#" + hub.name + (twin && !hub.where.empty() ? DOT + hub.where : std::string()));
        walk(hub, 0);
    }
    const size_t shown = std::min<size_t>(lines.size(), 40);
    std::string detail;
    for (size_t i = 0; i < shown; i++) detail += (i ? "\n" : "") + lines[i];
    if (lines.size() > shown) detail += fmt("\n#and %zu more", lines.size() - shown);
    const char* kBusyNote = "\n#Busy: the share of what the link carries in practice, about 40 MB/s at 480 Mbps"
                            "\n#(both ways together), 450 MB/s at 5 Gbps and 1 GB/s at 10 Gbps (each way).";
    if (!detail.empty()) {
        detail += "\n#mA: the most each device says it will draw. Nothing on a PC port measures it."
                  "\n#Reserves: bus time held for the device's audio, video and input streams.";
        if (t.ready) detail += fmt("\n#Now: what moved over the last %.0f seconds. In is to the computer, out to the device.", t.seconds) + kBusyNote;
        else if (!t.traced) detail += "\n#What each device moves shows when Farsight runs as administrator.";
    }
    HealthItem sum = item(proto::HG_USB, proto::HEALTH_ALL, proto::HL_FINE, "Connected",
                          devices + hubs == 0 ? std::string("nothing")
                                              : fmt("%d device%s", devices, devices == 1 ? "" : "s") +
                                                    (hubs ? fmt("%s%d hub%s", DOT, hubs, hubs == 1 ? "" : "s") : std::string()));
    sum.detail = std::move(detail);
    all.push_back(std::move(sum));

    // What is moving now: in all, the busiest link, and each of the computer's own ports in use.
    if (t.ready && devices + hubs > 0) {
        double total = 0;
        int top = -1;
        for (const UsbHub& h : s.hubs)
            if (h.root)
                for (int i : h.ports) total += t.through[i].in + t.through[i].out;
        for (int i = 0; i < static_cast<int>(s.ports.size()); i++) {
            if (s.ports[i].status != DeviceConnected) continue;
            const double busy = usbBusy(s.ports[i], t.through[i]);
            // A dock's inner hubs carry the same traffic: the outermost link is the one named.
            if (top < 0 || busy > usbBusy(s.ports[top], t.through[top]) + 0.01 ||
                (busy >= usbBusy(s.ports[top], t.through[top]) - 0.01 && s.ports[i].depth < s.ports[top].depth))
                top = i;
        }
        std::string value = total < 10e3 ? std::string("under 10 KB/s") : rateText(total);
        if (top >= 0 && usbBusy(s.ports[top], t.through[top]) >= 0.2)
            value += DOT + s.ports[top].name + " link " + busyText(usbBusy(s.ports[top], t.through[top]));
        std::vector<std::string> rows;
        for (const UsbHub& h : s.hubs) {
            if (!h.root) continue;
            double here = 0;
            std::vector<std::pair<double, std::string>> links;
            for (int i : h.ports) {
                const UsbPort& p = s.ports[i];
                const double now = t.through[i].in + t.through[i].out;
                here += now;
                if (p.status != DeviceConnected || (now < 10e3 && t.peak[i] < 1e6)) continue;
                std::string line = "  " + p.name + DOT + usbSpeedText(p) + DOT + (now < 10e3 ? std::string("idle") : loadText(t.through[i]));
                const double busy = usbBusy(p, t.through[i]);
                if (busy >= 0.05) line += ", link " + busyText(busy);
                if (t.peak[i] >= 1e6) line += DOT + std::string("up to ") + rateText(t.peak[i]);
                links.emplace_back(now, std::move(line));
            }
            if (links.empty()) continue;
            std::sort(links.begin(), links.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            bool twin = false;
            for (const UsbHub& other : s.hubs) twin = twin || (&other != &h && other.root && other.name == h.name);
            rows.push_back("#" + h.name + (twin && !h.where.empty() ? DOT + h.where : std::string()) + DOT + rateText(here));
            for (auto& l : links) rows.push_back(std::move(l.second));
        }
        std::string tip;
        for (size_t i = 0; i < rows.size() && i < 40; i++) tip += (i ? "\n" : "") + rows[i];
        if (tip.empty()) tip = "#Nothing has moved more than 10 KB/s over " + lately(t) + ".";
        tip += fmt("\n#Now: the last %.0f seconds. Up to: the most over ", t.seconds) + lately(t) + "." + kBusyNote;
        HealthItem traffic = item(proto::HG_USB, proto::HEALTH_ALL, proto::HL_FINE, "Traffic", value);
        traffic.detail = std::move(tip);
        all.push_back(std::move(traffic));
    }
    for (auto& i : out) all.push_back(std::move(i));
}

// ---- drives ------------------------------------------------------------------
struct DiskDev {
    std::wstring path;
    DEVINST inst = 0;         // its device node
    Link link;
    bool hasLink = false;
    std::string controller;   // the storage controller it hangs off, and that controller's driver
    DEVINST usbInst = 0;      // a drive on USB: its device node, to find the port it is on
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
        bool onPci = false, onUsb = false;
        STORAGE_PROPERTY_QUERY pq{};
        pq.PropertyId = StorageDeviceProperty;
        pq.QueryType = PropertyStandardQuery;
        uint8_t desc[1024] = {};
        if (ok && DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &pq, sizeof(pq), desc, sizeof(desc), &ret, nullptr)) {
            switch (reinterpret_cast<STORAGE_DEVICE_DESCRIPTOR*>(desc)->BusType) {
                case BusTypeNvme: case BusTypeSata: case BusTypeAta: case BusTypeSas: case BusTypeRAID: case BusTypeScsi:
                    onPci = true;
                    break;
                case BusTypeUsb:
                    onUsb = true;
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
        if (CM_Get_Device_Interface_PropertyW(p, &kInstanceId, &type, reinterpret_cast<PBYTE>(id), &size, 0) != CR_SUCCESS ||
            CM_Locate_DevNodeW(&d.inst, id, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
            d.inst = 0;
        if (onUsb) d.usbInst = d.inst;
        if (onPci && d.inst) {
            DEVINST inst = d.inst;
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

std::wstring instanceId(DEVINST inst) {
    wchar_t id[MAX_DEVICE_ID_LEN + 1] = {};
    if (CM_Get_Device_IDW(inst, id, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS) return {};
    CharUpperBuffW(id, static_cast<DWORD>(wcslen(id)));
    return id;
}

// The device a disk is attached to: the nearest storage controller above it. For a drive on USB that is
// only its own bridge chip, so there it is the USB controller, which every drive on its ports shares.
DEVINST controllerOf(DEVINST disk) {
    DEVINST nearest = 0, onBus = 0, at = disk;
    for (int up = 0; up < 24; up++) {
        DEVINST parent = 0;
        if (!at || CM_Get_Parent(&parent, at, 0) != CR_SUCCESS) break;
        if (instanceId(at).rfind(L"USB\\ROOT_HUB", 0) == 0) return parent;
        const std::wstring cls = propText(parent, kDeviceClass), id = instanceId(parent);
        // (A channel of an old IDE controller is of the same class as the controller above it.)
        if (!nearest && (cls == L"SCSIAdapter" || cls == L"HDC" || cls == L"SDHost") && id.rfind(L"PCIIDE\\", 0) != 0) nearest = parent;
        if (!onBus && id.rfind(L"PCI\\", 0) == 0) onBus = parent;   // a card reader, say
        at = parent;
    }
    return nearest ? nearest : onBus;
}

// What a controller's PCIe link carries in practice, in bytes a second: its lanes' rate once the encoding is taken
// off, less about 6% for the packets' headers. 0 when the link says nothing: whatever is built into an AMD processor
// or chipset, and what virtual machines are given, answers with a made-up one ("gen1 x1", "gen4 x16").
double linkCarries(const std::wstring& id, const Link& l) {
    static const double lane[] = {0, 250e6, 500e6, 985e6, 1969e6, 3938e6, 7563e6};
    const bool madeUp = hexAfter(id, L"VEN_") == 0x1022 || (l.maxSpeed <= 1 && l.maxWidth <= 1) || l.width > 16;
    return madeUp || l.speed >= sizeof(lane) / sizeof(lane[0]) ? 0 : lane[l.speed] * l.width * 0.94;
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

void storageItems(const health::Context& ctx, const UsbScan& usb, std::vector<HealthItem>& out) {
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
        // A drive on USB: the link of the USB device it is, and whether a hub above holds it back.
        const int port = d.usbInst ? usb.portOf(d.usbInst) : -1;
        if (port >= 0) {
            const UsbPort& p = usb.ports[port];
            HealthItem row = item(proto::HG_STORAGE, idx, p.level, fmt("Disk %d link", ctx.disks[i]), "USB " + usbSpeedText(p), p.why);
            if (p.level > proto::HL_FINE) {
                row.value += DOT + usbCanText(p);
            } else if (p.limitedBy >= 0 && p.canSuper) {   // only news for a drive that could go faster
                const UsbPort& hub = usb.ports[p.limitedBy];
                row.level = proto::HL_NOTE;
                row.note = "It is behind " + hub.name + ", which is held to " + usbSpeedText(hub) + " (see USB).";
            }
            rows.push_back({std::move(row), ctx.disks[i], true});
        }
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
    UsbScan usb;                                        // the USB tree, looked at with the rest once a minute
    std::unordered_map<std::wstring, UsbAsk> usbAsks;   // each USB device's power request, read once
    std::unordered_map<std::string, IoUsb> usbBefore;   // what each USB device had moved at the last call
    double usbBeforeAt = -1, usbSince = -1;
    struct UsbPoint {
        double at, bytes, busy;
    };
    std::unordered_map<std::string, std::deque<UsbPoint>> usbSeen;   // what crossed each link over the last minute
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
    UsbTraffic usbTraffic(const Context& ctx, double now);
};

// What crossed each USB link since the last call, from the trace's running totals.
UsbTraffic Probe::Impl::usbTraffic(const Context& ctx, double now) {
    UsbTraffic t;
    t.traced = ctx.usbTraced;
    if (!ctx.usbTraced) {
        usbBefore.clear();
        usbSeen.clear();
        usbBeforeAt = usbSince = -1;
        return t;
    }
    const double dt = now - usbBeforeAt;
    if (usbBeforeAt >= 0 && dt >= 1) {
        const size_t n = usb.ports.size();
        std::vector<UsbLoad> own(n);
        for (size_t i = 0; i < n; i++) {
            const UsbPort& p = usb.ports[i];
            if (p.place.empty() || p.status == NoDeviceConnected) continue;
            auto a = ctx.usbBytes.find(p.place);
            if (a == ctx.usbBytes.end()) continue;
            auto b = usbBefore.find(p.place);
            const IoUsb was = b != usbBefore.end() ? b->second : IoUsb{};   // new since: all of it is
            own[i].in = a->second.in > was.in ? (a->second.in - was.in) / dt : 0;
            own[i].out = a->second.out > was.out ? (a->second.out - was.out) / dt : 0;
        }
        // A hub's link carries everything below it.
        t.through = own;
        std::function<UsbLoad(int, int)> sum = [&](int i, int depth) {
            UsbLoad l = own[i];
            const UsbPort& p = usb.ports[i];
            if (!p.childHub.empty() && depth < 7)
                for (const auto& h : usb.hubs)   // (the SDK has an enumerator named UsbHub too)
                    if (h.key == p.childHub)
                        for (int c : h.ports) {
                            const UsbLoad x = sum(c, depth + 1);
                            l.in += x.in;
                            l.out += x.out;
                        }
            return t.through[i] = l;
        };
        for (const auto& h : usb.hubs)
            if (h.root)
                for (int i : h.ports) sum(i, 0);
        if (usbSince < 0) usbSince = usbBeforeAt;
        t.ready = true;
        t.seconds = dt;
        t.span = std::min(60.0, now - usbSince);
        t.peak.assign(n, 0);
        t.peakBusy.assign(n, 0);
        for (size_t i = 0; i < n; i++) {
            const UsbPort& p = usb.ports[i];
            if (p.place.empty() || p.status != DeviceConnected) continue;
            std::deque<UsbPoint>& seen = usbSeen[p.place];
            seen.push_back({now, t.through[i].in + t.through[i].out, usbBusy(p, t.through[i])});
            while (now - seen.front().at > 60.5) seen.pop_front();
            for (const UsbPoint& pt : seen) {
                t.peak[i] = std::max(t.peak[i], pt.bytes);
                t.peakBusy[i] = std::max(t.peakBusy[i], pt.busy);
            }
        }
        for (auto it = usbSeen.begin(); it != usbSeen.end();)   // links unplugged a while ago
            it = now - it->second.back().at > 61 ? usbSeen.erase(it) : std::next(it);
    }
    usbBefore = ctx.usbBytes;
    usbBeforeAt = now;
    return t;
}

Controllers controllersOf(const std::vector<int>& disks) {
    Controllers out;
    const std::unordered_map<int, DiskDev> devs = scanDisks();
    std::unordered_map<DEVINST, int> known;
    for (int n : disks) {
        auto dev = devs.find(n);
        const DEVINST ctl = dev == devs.end() ? 0 : controllerOf(dev->second.inst);
        if (!ctl) continue;
        auto [it, added] = known.emplace(ctl, static_cast<int>(out.list.size()));
        out.of[n] = it->second;
        if (!added) continue;
        proto::ControllerInfo c;
        c.name = utf8(propText(ctl, kDeviceName).c_str());
        const std::wstring id = instanceId(ctl), cls = propText(ctl, kDeviceClass);
        if (id.rfind(L"PCI\\", 0) == 0) c.where = utf8(propText(ctl, kLocationInfo).c_str());
        if (cls == L"USB") {   // "AMD USB 3.20 eXtensible Host Controller - 1.10 (Microsoft)": the rest is its driver's version
            const size_t dash = c.name.find(" - ");
            if (dash != std::string::npos) c.name.resize(dash);
        } else if (Link l; readLink(ctl, l)) {
            c.linkBps = static_cast<float>(linkCarries(id, l));
            if (c.linkBps > 0) c.link = l.text();
        }
        if (c.name.empty()) c.name = "Controller";
        out.list.push_back(std::move(c));
    }
    return out;
}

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
        s.usb = scanUsb(s.usbAsks);
        cpuItems(s.slow);
        memoryItems(s.slow);
        gpuItems(ctx, s.pci, s.slow);
        storageItems(ctx, s.usb, s.slow);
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
    // USB on every call: the tree from the last look, the traffic from this moment.
    usbItems(s.usb, s.usbTraffic(ctx, now), out.items);
    s.network(ctx, out.items);
}

}   // namespace health
