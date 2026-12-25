// Per-process network traffic, which files the disks are busy with, and what
// each USB device moves. Windows only exposes this through an event trace, which needs an
// administrator token: remote sessions for an administrator account have one,
// a normally started viewer does not. Without it status() says so and
// everything else in Farsight carries on as before.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct IoProc {
    uint64_t netSent = 0, netReceived = 0;   // bytes, TCP and UDP
    uint32_t retransmits = 0;                // TCP segments sent again
};

// What one process moved to or from one file on one disk; or, without a path,
// what it moved there besides the files that are listed.
struct IoFile {
    static constexpr uint32_t Several = 0xFFFFFFFF;
    uint32_t pid = 0;                 // the process whose thread asked for the transfer; Several for the sum of a number of them
    int disk = -1;                    // as in \\.\PhysicalDriveN, -1 when the trace does not say
    uint32_t more = 0;                // without a path: how many files, 0 = transfers that belong to none
    uint64_t read = 0, written = 0;   // bytes that actually went to or from the disk
    double busy = 0;                  // how many of these transfers were under way, on average
    std::string path;
};

// One conversation: a TCP connection, or the datagrams between a local UDP
// port and one remote address. Addresses are as Windows logs them, in network
// order (an IPv4 address in the first four bytes); ports are in host order.
struct IoConn {
    uint8_t udp = 0, v6 = 0;
    uint16_t localPort = 0, remotePort = 0;
    uint8_t local[16] = {}, remote[16] = {};
    uint32_t pid = 0;
    uint64_t sent = 0, received = 0;   // bytes
};

// What one USB device has moved. Sizes only: the trace never asks for what the
// transfers carry.
struct IoUsb {
    uint64_t in = 0, out = 0;   // bytes, device to computer and computer to device
};

// Totals over one stretch of time (about a second).
struct IoWindow {
    uint64_t seq = 0;       // 0 = nothing measured yet
    double seconds = 1;
    std::unordered_map<uint32_t, IoProc> procs;
    std::vector<IoFile> files;   // busiest first, capped; then, without a path, what that leaves out
    std::vector<IoConn> conns;   // every conversation that carried anything, capped
};

class IoTrace {
public:
    enum Status : uint8_t { Running = 0, NeedsAdmin = 1, Unavailable = 2 };

    IoTrace();
    ~IoTrace();
    IoTrace(const IoTrace&) = delete;
    IoTrace& operator=(const IoTrace&) = delete;

    Status status() const;
    // The most recent complete window. Returns false (and an empty window)
    // when tracing is off or nothing has arrived for a while.
    bool latest(IoWindow& out);

    // Bytes each USB device has moved since tracing began, by where it is plugged
    // in: "<PCI bus>.<device>.<function>/<root port>.<hub port>...". False when
    // USB transfers are not being traced.
    bool usbTotals(std::unordered_map<std::string, IoUsb>& out);

    // Stop this process's trace session. A session outlives its process unless
    // it is stopped, so every exit path calls this.
    static void shutdown();

    // Diagnostics for --iodump.
    struct Counters {
        uint64_t events = 0, disk = 0, names = 0, net = 0, threads = 0, unnamedDisk = 0, unknownThread = 0, lost = 0;
        uint64_t usb = 0, usbUnplaced = 0, usbUnread = 0;   // USB transfers counted, from a device not yet placed, not laid out as expected
        uint32_t usbEnable = ~0u;                           // what enabling the USB provider returned
        size_t nameMap = 0, threadMap = 0;
        bool tdh = false;
    };
    Counters counters() const;

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};
