// Local metrics collection. Used in-process by the viewer for "this PC" and by
// the agent on remote machines. sampleFast() and sampleSlow() keep independent
// state, so each may be driven from its own thread.
#pragma once
#include "proto.h"

#include <memory>

class Collector {
public:
    Collector();
    ~Collector();
    Collector(const Collector&) = delete;
    Collector& operator=(const Collector&) = delete;

    proto::Hello hello() const;
    void sampleFast(proto::Fast& out);   // cheap: safe at 20+ Hz
    void sampleSlow(proto::Slow& out);   // process list etc: ~1 Hz
    void sampleHealth(proto::Health& out);   // link speeds, error counters, drive health: every few seconds, own thread
    void sampleNet(proto::Net& out);     // connections and listening ports: every couple of seconds, on the slow thread

    static bool killProcess(uint32_t pid);

    // Empties the standby list: cached file data is dropped (nothing is lost;
    // it is read from disk again when next needed). Administrators only.
    static bool canPurgeStandby();
    static bool purgeStandby();

    // Diagnostics for --dump: per-core utilisation from the tick-based kernel
    // counters, to compare against the cycle-accurate numbers in Fast::cores.
    const std::vector<float>& tickCores() const;
    bool usingCycles() const;
    const double* timings() const;   // cumulative seconds after cpu, mem, gpu, disk, net

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};
