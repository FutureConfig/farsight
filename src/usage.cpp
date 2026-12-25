// What people do with Farsight: see usage.h, and docs/STATISTICS.md for every
// event and word below.
//
// Everything is a number in one flat table, so that the render thread, the
// window thread and the connections can all add to it without waiting for one
// another, and so that a run can be written down and picked up by the next one.
#include "usage.h"

#include "version.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace usage {
namespace {

using telemetry::Props;
using telemetry::Word;

template <class E> constexpr int count() { return static_cast<int>(E::Count); }

// ------------------------------------------------------------ the words ----
constexpr Word kView[] = {"machines", "cpu", "processors", "memory", "gpu", "disks", "network",
                          "processes", "files", "connections", "listening", "health"};
constexpr Word kDid[] = {"switch_machine", "switch_machine_by_key", "machine_menu", "reconnect", "remove_machine",
                         "copy_ssh_setup", "copy_winrm_setup", "create_ssh_key", "trust_winrm", "sign_in_winrm", "forget_sign_in",
                         "process_menu", "health_chip", "pane_menu", "resize_pane",
                         "settings", "settings_folder", "usage_dialog", "sent_log", "privacy_details",
                         "updates_dialog", "check_for_updates", "install_update", "update_not_now", "whats_new", "release_page", "all_releases",
                         "tried_typing", "tried_find", "tried_copy"};
constexpr Word kWhy[] = {"not_tried", "name_not_found", "timed_out", "refused", "unreachable", "key_not_accepted", "host_key_changed",
                         "dropped", "no_ssh_on_this_pc", "not_trusted", "access_denied", "sign_in_unreadable", "cannot_connect",
                         "no_powershell", "copy_failed", "agent_did_not_start", "other"};
constexpr Word kSetting[] = {"time_window", "sample_rate", "hdr", "processors", "health_chips", "frame_time", "connect_using", "update_check"};
static_assert(std::size(kView) == count<View>() && std::size(kDid) == count<Did>() && std::size(kWhy) == count<Why>() &&
              std::size(kSetting) == count<Setting>());

constexpr Word kTimeWindow[] = {"30_s", "1_min", "5_min"}, kSampleRate[] = {"2_hz", "5_hz", "10_hz", "20_hz"},
               kHdr[] = {"off", "subtle", "vivid", "max"}, kProcessors[] = {"graphs", "heat_map"},
               kHealthChips[] = {"off", "warnings", "notes_too"}, kFrameTime[] = {"hidden", "shown"},
               kConnectUsing[] = {"automatic", "ssh", "winrm"}, kUpdateCheck[] = {"off", "on"};
struct Values { const Word* words; int n; };
constexpr Values kValues[] = {{kTimeWindow, 3}, {kSampleRate, 4}, {kHdr, 4}, {kProcessors, 2},
                              {kHealthChips, 3}, {kFrameTime, 2}, {kConnectUsing, 3}, {kUpdateCheck, 2}};
static_assert(std::size(kValues) == count<Setting>());

// What each list is sorted by, as its view numbers the columns. The last one is the list's own order.
constexpr int kLists = 4, kColumns = 9, kUsual = kColumns - 1;
constexpr Word kNone = "none";
constexpr Word kSortedBy[kLists][kColumns] = {
    {"processes_by_name", "processes_by_pid", "processes_by_cpu", "processes_by_memory", "processes_by_gpu", "processes_by_disk_io",
     "processes_by_network", "processes_by_video_memory", kNone},
    {"files_by_name", "files_by_process", "files_by_read", "files_by_write", "files_by_rate", "files_by_disk", "files_by_controller", kNone,
     "files_as_listed"},
    {"connections_by_process", "connections_by_address", "connections_by_local_port", "connections_by_rate", kNone, kNone, kNone, kNone,
     "connections_as_listed"},
    {"listening_by_process", "listening_by_protocol", "listening_by_port", "listening_by_reach", kNone, kNone, kNone, kNone,
     "listening_as_listed"}};
constexpr bool isList(int v) { return v >= static_cast<int>(View::Processes); }
constexpr int listOf(int v) { return isList(v) && v < static_cast<int>(View::Health) ? v - static_cast<int>(View::Processes) : -1; }
constexpr int columnOf(int sortedBy) { return sortedBy >= 0 && sortedBy < kUsual ? sortedBy : kUsual; }

// ---------------------------------------------------------- the numbers ----
enum { V_OPEN, V_FRONT, V_ACTIVE, V_OTHER_PC, V_OPENED, V_READ, V_SORTS, V_SCROLLS, V_DEAD, V_COUNT };
enum {
    N_LAST,                                    // when Farsight could last be seen, in seconds since 1970
    N_RUNNING, N_OPEN, N_FRONT, N_ACTIVE,      // milliseconds: at all, visible, in front, in use
    N_OTHER_PC,                                // of the time it was visible, with another PC on show
    N_MACHINES, N_ONLINE, N_SSH, N_WINRM,      // machines: listed now, and the most there were at once
    N_VIEWED, N_LOST, N_ADDED, N_SETUP, N_ENDED, N_CLEARED,
    N_ELEVATED,
    N_FILES_BLOCKED, N_FILES_BLOCKED_BY,       // milliseconds the files view had nothing to show for want of rights, and why
    N_VIEW,
    N_SORTED = N_VIEW + count<View>() * V_COUNT,   // per list: milliseconds on show, by column
    N_DID = N_SORTED + kLists * kColumns,
    N_COUNT = N_DID + count<Did>()
};
std::atomic<uint64_t> g_n[N_COUNT];
std::atomic<bool> g_counting{false};   // detailed usage has been agreed to, and start() has been called

uint64_t get(int i) { return g_n[i].load(std::memory_order_relaxed); }
uint64_t get(int view, int field) { return get(N_VIEW + view * V_COUNT + field); }
void add(int i, uint64_t by = 1) { g_n[i].fetch_add(by, std::memory_order_relaxed); }
void add(View v, int field, uint64_t by = 1) { add(N_VIEW + static_cast<int>(v) * V_COUNT + field, by); }
void most(int i, uint64_t v) { if (v > get(i)) g_n[i] = v; }
bool counting(View v) { return g_counting && v != View::Count; }

struct {
    // The render thread's.
    bool started = false, demo = false, elevated = false;
    uint64_t lastMs = 0, savedMs = 0;
    int day = 0;
    std::vector<int> viewed;                 // the machines that have been on show
    double scrolledAt[count<View>()] = {};

    // Shared.
    std::mutex mu;
    struct { int value = -1; Word from = "settings"; uint64_t at = 0; } settling[count<Setting>()];
    std::vector<std::pair<Why, Why>> toldWhy;   // for machines that were already in the list
} F;

constexpr uint64_t kMinute = 60'000;
constexpr uint64_t kSaveEvery = 5 * kMinute;
constexpr double kInUse = 15;     // seconds after the last movement, click or key that still count as being used

int today() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    return st.wYear * 10000 + st.wMonth * 100 + st.wDay;
}
uint64_t unixSeconds() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return ((static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) / 10'000'000 - 11'644'473'600ull;
}

void clear() {
    for (auto& n : g_n) n = 0;
    F.viewed.clear();
    std::lock_guard<std::mutex> lk(F.mu);
    for (auto& s : F.settling) s.value = -1;
    F.toldWhy.clear();
}

// ------------------------------------------- a run that never got to close ----
// The table as text: Farsight's version, the process that wrote it, then every number that is not zero.
std::string packed() {
    std::string s = std::string(FARSIGHT_VERSION " ") + std::to_string(GetCurrentProcessId()) + ' ' + std::to_string(N_COUNT);
    for (int i = 0; i < N_COUNT; i++)
        if (const uint64_t v = get(i)) s += ' ' + std::to_string(i) + ':' + std::to_string(v);
    return s;
}

// Is the process that wrote them still there? Then the numbers are its own to report.
bool stillRunning(const std::string& left) {
    unsigned long pid = 0;
    if (sscanf_s(left.c_str(), "%*s %lu", &pid) != 1 || pid == GetCurrentProcessId()) return false;
    wchar_t self[MAX_PATH] = L"";
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const wchar_t* name = wcsrchr(self, L'\\');
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (!name || snap == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    PROCESSENTRY32W pe{sizeof(pe)};
    for (BOOL ok = Process32FirstW(snap, &pe); ok && !found; ok = Process32NextW(snap, &pe))
        found = pe.th32ProcessID == pid && !_wcsicmp(pe.szExeFile, name + 1);
    CloseHandle(snap);
    return found;
}

bool unpack(const std::string& s) {
    char version[32] = "";
    int size = 0, used = 0;
    if (sscanf_s(s.c_str(), "%31s %*u %d%n", version, static_cast<unsigned>(sizeof(version)), &size, &used) != 2) return false;
    if (strcmp(version, FARSIGHT_VERSION) != 0 || size != N_COUNT) return false;   // another version may number things differently
    bool any = false;
    for (const char* c = s.c_str() + used; *c;) {
        char* end = nullptr;
        const long i = strtol(c, &end, 10);
        if (end == c || *end != ':' || i < 0 || i >= N_COUNT) break;
        c = end + 1;
        const uint64_t v = strtoull(c, &end, 10);
        if (end == c) break;
        g_n[i] = v;
        any = any || v;
        c = end;
    }
    return any;
}

// -------------------------------------------------------- summing it up ----
double minutes(uint64_t ms) { return std::round(ms / 6000.0) / 10.0; }

// How much a view was worked with: the time it was in use, ten seconds for every look at something in it and twenty for
// sorting it or bringing it up. Any movement counts as use for kInUse seconds, which is why topView() asks for thirty: the
// mouse crossing a view, even with one stop on the way, does not say what a run was for. One click on a heading does.
uint64_t interest(int v) {
    return get(v, V_ACTIVE) + 10'000 * (get(v, V_READ) + get(v, V_SCROLLS)) + 20'000 * (get(v, V_SORTS) + get(v, V_OPENED));
}
uint64_t handled(int v) { return get(v, V_READ) + get(v, V_SORTS) + get(v, V_OPENED) + get(v, V_SCROLLS); }

int topView() {
    int top = -1;
    for (int v = 0; v < count<View>(); v++)
        if (interest(v) >= 30'000 && (top < 0 || interest(v) > interest(top))) top = v;
    return top;
}

// What the run was for, as far as it shows. Something done counts for more than
// something looked at, and that for more than having the window open.
Word usedFor(int top) {
    if (F.demo) return "trying_the_demo";
    if (get(N_ENDED)) return "ending_a_process";
    if (get(N_CLEARED)) return "freeing_memory";
    if (get(N_ADDED) || get(N_SETUP)) return "setting_up_a_machine";
    const uint64_t switches = get(N_DID + static_cast<int>(Did::SwitchMachine)) + get(N_DID + static_cast<int>(Did::SwitchMachineByKey));
    if (get(N_VIEWED) >= 2 && switches >= 2 && (top < 0 || !isList(top))) return "checking_on_machines";
    switch (top < 0 ? View::Count : static_cast<View>(top)) {
        case View::Processes: return "finding_a_busy_process";
        case View::Files: return "tracing_disk_activity";
        case View::Connections:
        case View::Listening: return "tracing_connections";
        case View::Health: return "checking_hardware";
        case View::Machines:
        case View::Count: break;
        default: return "reading_the_graphs";
    }
    const uint64_t open = get(N_OPEN);
    return open >= 10 * kMinute ? Word("keeping_watch") : open >= 5'000 ? Word("quick_look") : Word("not_looked_at");
}

// How the window was used, whatever for.
Word pattern() {
    const uint64_t running = get(N_RUNNING), open = get(N_OPEN), front = get(N_FRONT);
    if (running >= 10 * kMinute && open * 10 < running) return "mostly_out_of_sight";
    if (open < 3 * kMinute) return "brief";
    return front * 2 >= open ? Word("worked_in") : Word("left_open");
}

Word watched() {
    if (F.demo) return "demo";
    const uint64_t all = get(N_OPEN), other = get(N_OTHER_PC);
    if (!all) return "nothing";
    return other * 20 < all ? Word("this_pc") : other * 20 > all * 19 ? Word("other_pcs") : Word("both");
}

// Changes of a setting go out once it has been left alone for a while, so that
// clicking through the choices counts as the one it ends on.
void sendSettled(bool all) {
    const uint64_t now = GetTickCount64();
    for (int s = 0; s < count<Setting>(); s++) {
        int value = -1;
        Word from = "settings";
        {
            std::lock_guard<std::mutex> lk(F.mu);
            auto& c = F.settling[s];
            if (c.value < 0 || (!all && now - c.at < 10'000)) continue;
            value = std::exchange(c.value, -1);
            from = c.from;
        }
        // The new value goes under the setting's own name, so that a dashboard can chart each setting by itself.
        if (!F.demo)
            telemetry::track("setting_changed", Props().s("setting", kSetting[s]).s(kSetting[s], word(static_cast<Setting>(s), value)).s("from", from));
    }
}

// The run so far, or the day so far, in a handful of events; then the count starts again.
void sumUp(Word period) {
    sendSettled(true);
    const uint64_t at = get(N_LAST) * 1000;
    const int top = topView();
    Props p;
    p.s("used_for", usedFor(top))
        .s("pattern", pattern())
        .s("top_view", top < 0 ? kNone : kView[top])
        .s("watched", watched())
        .s("other_pcs", F.demo ? Word("demo") : howMany(static_cast<int>(get(N_MACHINES))))
        .s("period", period)
        .b("elevated", get(N_ELEVATED) != 0);
    telemetry::aboutInstall(p);
    uint64_t readings = 0, sorts = 0, switches = 0;
    for (int v = 0; v < count<View>(); v++) {
        readings += get(v, V_READ);
        sorts += get(v, V_SORTS);
    }
    for (Did d : {Did::SwitchMachine, Did::SwitchMachineByKey}) switches += get(N_DID + static_cast<int>(d));
    auto n = [](uint64_t v) { return static_cast<double>(v); };
    p.n("minutes_running", minutes(get(N_RUNNING)))
        .n("minutes_visible", minutes(get(N_OPEN)))
        .n("minutes_front", minutes(get(N_FRONT)))
        .n("minutes_active", minutes(get(N_ACTIVE)))
        .n("minutes_other_pc", minutes(get(N_OTHER_PC)))
        .n("machines", n(get(N_MACHINES)))
        .n("machines_online", n(get(N_ONLINE)))
        .n("machines_viewed", n(get(N_VIEWED)))
        .n("ssh_sessions", n(get(N_SSH)))
        .n("winrm_sessions", n(get(N_WINRM)))
        .n("connections_lost", n(get(N_LOST)))
        .n("switches", n(switches))
        .n("details_read", n(readings))
        .n("sorts", n(sorts))
        .n("processes_ended", n(get(N_ENDED)));
    if (const int left = telemetry::leftOut()) p.n("events_left_out", left);
    telemetry::report("usage_summary", p, at);
    if (!F.demo) {
        // The views. A list counts once it has been on show for a while; the graphs always are, so they have to have been used.
        for (int v = 0; v < count<View>(); v++) {
            const uint64_t open = get(v, V_OPEN), front = get(v, V_FRONT), active = get(v, V_ACTIVE);
            if (!handled(v) && !get(v, V_DEAD) && active < 5'000 && !(isList(v) && (front >= 5'000 || open >= kMinute))) continue;
            Props e;
            e.s("view", kView[v]);
            if (const int list = listOf(v); list >= 0) {
                int by = kUsual;
                for (int c = 0; c < kColumns; c++)
                    if (get(N_SORTED + list * kColumns + c) > get(N_SORTED + list * kColumns + by)) by = c;
                if (get(N_SORTED + list * kColumns + by)) e.s("sorted_by", kSortedBy[list][by]);
            }
            if (v == static_cast<int>(View::Files) && get(N_FILES_BLOCKED) * 2 > open)
                e.s("blocked", get(N_FILES_BLOCKED_BY) == 1 ? Word("needs_admin") : Word("not_available"));
            e.n("minutes_visible", minutes(open))
                .n("minutes_front", minutes(front))
                .n("minutes_active", minutes(active))
                .n("minutes_other_pc", minutes(get(v, V_OTHER_PC)))
                .n("opened", n(get(v, V_OPENED)))
                .n("details_read", n(get(v, V_READ)))
                .n("sorts", n(get(v, V_SORTS)))
                .n("scrolls", n(get(v, V_SCROLLS)))
                .n("dead_clicks", n(get(v, V_DEAD)));
            telemetry::report("view_used", e, at);
        }
        for (int d = 0; d < count<Did>(); d++)
            if (const uint64_t times = get(N_DID + d)) telemetry::report("feature_used", Props().s("feature", kDid[d]).n("times", n(times)), at);
    }
    clear();
}

Word pc(bool otherPc) { return otherPc ? Word("other_pc") : Word("this_pc"); }
Word why(Why w) { return kWhy[static_cast<int>(w)]; }
bool same(Word a, Word b) { return !strcmp(a.str(), b.str()); }

}   // namespace

// ----------------------------------------------------------------- API ----
Word word(Setting s, int value) {
    const Values& v = kValues[static_cast<int>(s)];
    return v.words[std::clamp(value, 0, v.n - 1)];
}

Word howMany(int n) {
    return n <= 0 ? Word("none") : n == 1 ? Word("1") : n <= 5 ? Word("2_to_5") : n <= 10 ? Word("6_to_10") : n <= 25 ? Word("11_to_25") : Word("over_25");
}

void start(bool demo, bool elevated) {
    F.demo = demo;
    F.elevated = elevated;
    F.day = today();
    F.started = true;
    const std::string left = telemetry::kept();
    if (left.empty() || stillRunning(left)) return;
    if (telemetry::detailed() && unpack(left)) {
        const bool now = std::exchange(F.demo, false);   // a demo is not written down, so this was not one
        sumUp("cut_short");
        F.demo = now;
    }
    clear();
    telemetry::keep({});
}

void finish() {
    if (!F.started) return;
    F.started = false;
    if (!g_counting.exchange(false)) return;
    sumUp("run");
    telemetry::keep({}, true);
}

void save() {
    if (g_counting && !F.demo) telemetry::keep(packed(), true);
}

void look(const Look& l, double now) {
    if (!F.started) return;
    if (const bool on = telemetry::detailed(); on != g_counting) {   // just agreed to, or just switched off
        clear();
        F.day = today();
        F.savedMs = 0;
        g_counting = on;
    }
    const uint64_t ms = static_cast<uint64_t>(now * 1000);
    const uint64_t past = ms - std::exchange(F.lastMs, ms);
    if (!g_counting || past > 2000) return;   // the first look, or the PC was asleep
    if (!F.savedMs) F.savedMs = ms;
    g_n[N_ELEVATED] = F.elevated;
    add(N_RUNNING, past);
    if (!l.visible) return;

    telemetry::stillInUse();
    g_n[N_LAST] = unixSeconds();
    add(N_OPEN, past);
    if (l.otherPc) add(N_OTHER_PC, past);
    if (l.front) add(N_FRONT, past);
    const bool active = now - l.lastInput < kInUse;
    if (active) add(N_ACTIVE, past);
    if (l.machine && std::find(F.viewed.begin(), F.viewed.end(), l.machine) == F.viewed.end()) {
        F.viewed.push_back(l.machine);
        g_n[N_VIEWED] = F.viewed.size();
    }
    for (int v = 0; v < count<View>(); v++) {
        if (!((l.views >> v) & 1)) continue;
        const View view = static_cast<View>(v);
        add(view, V_OPEN, past);
        if (l.front) add(view, V_FRONT, past);
        if (active && l.at == view) add(view, V_ACTIVE, past);
        if (l.otherPc) add(view, V_OTHER_PC, past);
        if (view == View::Files && l.filesBlocked) {
            add(N_FILES_BLOCKED, past);
            g_n[N_FILES_BLOCKED_BY] = l.filesBlocked;
        } else if (const int list = listOf(v); list >= 0) {
            add(N_SORTED + list * kColumns + columnOf(l.sortedBy[list]), past);
        }
    }
}

void tick(int machines, int online, int ssh, int winrm) {
    if (!F.started) return;
    if (g_counting) {
        g_n[N_MACHINES] = machines;
        most(N_ONLINE, online);
        most(N_SSH, ssh);
        most(N_WINRM, winrm);
        sendSettled(false);
        if (const int day = today(); day != F.day) {
            F.day = day;
            SYSTEMTIME st;   // noticed a few seconds into the new day, but it is the old one's
            GetLocalTime(&st);
            const uint64_t midnight = unixSeconds() - (st.wHour * 3600 + st.wMinute * 60 + st.wSecond);
            if (get(N_LAST) >= midnight) g_n[N_LAST] = midnight - 1;
            sumUp("day");
            telemetry::keep({});
            F.savedMs = F.lastMs;
        } else if (F.lastMs - F.savedMs >= kSaveEvery && !F.demo) {
            F.savedMs = F.lastMs;
            telemetry::keep(packed());
        }
    }
}

void did(Did what) {
    if (!g_counting) return;
    add(N_DID + static_cast<int>(what));
    switch (what) {
        case Did::CopySshSetup:
        case Did::CopyWinRmSetup:
        case Did::TrustWinRm:
        case Did::SignInWinRm: add(N_SETUP); break;
        default: break;
    }
}

void opened(View v) { if (counting(v)) add(v, V_OPENED); }
void read(View v) { if (counting(v)) add(v, V_READ); }
void sorted(View v) { if (counting(v)) add(v, V_SORTS); }
void deadClick(View v) { if (counting(v)) add(v, V_DEAD); }
void scrolled(View v) {   // the wheel comes in many small steps: one go at it counts once
    if (!counting(v)) return;
    const double now = static_cast<double>(GetTickCount64());
    if (now - std::exchange(F.scrolledAt[static_cast<int>(v)], now) > 1500) add(v, V_SCROLLS);
}

void changed(Setting s, int value, Word from) {
    if (!g_counting) return;
    std::lock_guard<std::mutex> lk(F.mu);
    auto& c = F.settling[static_cast<int>(s)];
    c.value = value;
    c.from = from;
    c.at = GetTickCount64();
}

void layoutChanged(Word change, View pane) {
    if (!g_counting || F.demo) return;
    Props p;
    p.s("change", change);
    if (pane != View::Count) p.s(change, kView[static_cast<int>(pane)]);   // hidden: files
    telemetry::track("layout_changed", p);
}

void processEnded(Word result, View from, int sortedBy, bool otherPc) {
    if (!g_counting) return;
    if (!same(result, "cancelled")) add(N_ENDED);
    if (F.demo) return;
    const int list = listOf(static_cast<int>(from));
    telemetry::track("process_ended", Props().s("result", result)
                                          .s("sorted_by", list < 0 ? kNone : kSortedBy[list][columnOf(sortedBy)])
                                          .s("machine", pc(otherPc)));
}

void standbyCleared(Word result, bool otherPc) {
    if (!g_counting || F.demo) return;
    if (!same(result, "cancelled") && !same(result, "needs_admin")) add(N_CLEARED);
    telemetry::track("standby_cleared", Props().s("result", result).s("machine", pc(otherPc)));
}

void restartAsAdmin(Word result, Word from) {
    if (!g_counting || F.demo) return;
    telemetry::track("restart_as_admin", Props().s("result", result).s("from", from));
}

void addDialogClosed(Word result, int connectUsing, bool sshCopied, bool winrmCopied, bool refused, double minutes) {
    if (!g_counting) return;
    if (same(result, "added")) add(N_ADDED);
    if (F.demo) return;
    telemetry::track("add_machine", Props().s("result", result)
                                        .s("connect_using", word(Setting::ConnectUsing, connectUsing))
                                        .s("setup_command", sshCopied && winrmCopied ? Word("both") : sshCopied ? Word("ssh") : winrmCopied ? Word("winrm") : kNone)
                                        .b("name_refused", refused)
                                        .n("minutes", std::round(minutes * 10) / 10));
}

void firstConnection(bool winrm, Why ssh, Why winrmBefore, int tries, double minutes) {
    if (!g_counting || F.demo) return;
    telemetry::track("first_connection", Props().s("over", winrm ? Word("winrm") : Word("ssh"))
                                             .s("ssh_before", why(ssh))
                                             .s("winrm_before", why(winrmBefore))
                                             .n("failed_tries", tries)
                                             .n("minutes", std::round(minutes * 10) / 10));
}

bool connectFailed(bool addedNow, Why ssh, Why winrm) {
    if (!g_counting || F.demo) return false;
    if (!addedNow) {   // a machine that is switched off fails the same way every few seconds, and so may ten others
        std::lock_guard<std::mutex> lk(F.mu);
        const std::pair<Why, Why> both{ssh, winrm};
        if (std::find(F.toldWhy.begin(), F.toldWhy.end(), both) != F.toldWhy.end()) return true;
        F.toldWhy.push_back(both);
    }
    telemetry::track(addedNow ? Word("first_connection_failed") : Word("connect_failed"), Props().s("ssh", why(ssh)).s("winrm", why(winrm)));
    return true;
}

void connectionLost() {
    if (g_counting) add(N_LOST);
}

}   // namespace usage
