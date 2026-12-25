// Hardware health: the things that should be boring. Negotiated link speeds,
// error counters, drive wear, settings that hold a machine back. Everything
// here is read-only and comes from documented Windows interfaces; what a
// machine does not report is left out rather than guessed.
#pragma once
#include "iotrace.h"
#include "proto.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace health {

struct GpuRef {   // how DXGI describes an adapter, to find the same card on the PCI bus
    uint32_t vendor = 0, device = 0, subsys = 0, revision = 0;
    uint64_t dedicated = 0;
    bool busy = false;   // doing real work right now (cards drop their link speed while idle)
};

struct Context {
    std::vector<GpuRef> gpus;       // in Hello order
    std::vector<int> disks;         // physical drive numbers, in Hello order
    std::string topRetransmitter;   // the process behind most TCP retransmits since the last sample, when known
    uint64_t topRetransmits = 0;
    bool usbTraced = false;                            // an administrator's trace is counting USB transfers,
    std::unordered_map<std::string, IoUsb> usbBytes;   // and this is what each device has moved, by where it is plugged in
};

// What each of these disks (physical drive numbers) is attached to. Disks that share a controller share what it can carry.
struct Controllers {
    std::vector<proto::ControllerInfo> list;
    std::unordered_map<int, int> of;   // physical drive number -> place in the list
};
Controllers controllersOf(const std::vector<int>& disks);

// The output of AMD RAIDXpert2's `rcadm -M -qa` as health rows: one for each
// array, and the state of the disks behind them.
std::vector<proto::HealthItem> raidReport(const std::string& rcadmOutput);

class Probe {
public:
    Probe();
    ~Probe();
    Probe(const Probe&) = delete;
    Probe& operator=(const Probe&) = delete;

    // Network figures are fresh on every call (call it every few seconds: they
    // are rates). The slower checks are redone about once a minute.
    void sample(const Context& ctx, proto::Health& out);

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

}   // namespace health
