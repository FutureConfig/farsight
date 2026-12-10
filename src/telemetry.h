// Anonymous usage statistics for the viewer, sent to Aptabase (aptabase.com).
//
// Two tiers. The install count is on by default: one event when Farsight
// starts and one a day while it runs, carrying the version, the Windows
// version and a random install id. Detailed usage is asked for once and off
// until agreed to: which features get used, how many machines are watched and
// over which transport, the settings chosen. Nothing in either tier names a
// machine, a user, a process, a file or an address; every value comes from a
// fixed list in the code, never from anything typed or read from a machine.
//
// The agent on a watched PC never includes this file and sends nothing.
#pragma once

#include <string>

namespace telemetry {

// The properties of one event: the inside of a JSON object.
struct Props {
    std::string json;
    Props& s(const char* key, const std::string& value);
    Props& n(const char* key, double value);
    Props& b(const char* key, bool value);
};

// Features counted at most once per session (detailed tier only).
enum class Use {
    FilesView, HealthView, ConnectionsView, HeatMap, PaneMoved, PaneResized, PaneHidden, LayoutReset, Settings, EndProcess, ClearStandby,
    MachineAdded, MachineRemoved, SetupSsh, SetupWinRm, Elevate, SshSession, WinRmSession, Count
};

// automatedRun: a test run (FARSIGHT_BACKGROUND / FARSIGHT_PROBE). Those send
// nothing unless FARSIGHT_TELEMETRY_URL points them at a local stand-in, or
// FARSIGHT_TELEMETRY_DEBUG marks what they send as coming from a test build.
void init(const std::wstring& dataDir, const char* appVersion, bool automatedRun);
void shutdown(const Props& sessionEnd);   // waits a few seconds for what is queued to go out

bool available();    // false when farsight.params gives no Aptabase key: nothing is ever sent
bool basic();        // the install count is on
bool detailed();     // detailed usage is on
bool undecided();    // detailed usage has not been answered yet

void setBasic(bool on);
// launchExtras: what a detailed app_started carries, sent again when detailed usage is switched on.
void setDetailed(bool on, const char* source, const Props& launchExtras);

void launched(const char* kind, const Props& detailedExtras);   // once per process
void tick(const Props& summary);                                // every minute or so: daily ping, daily summary
void used(Use what);                                            // cheap enough to call every frame
void track(const char* name, const Props& props = {});          // detailed tier

std::wstring logFile();      // every event sent, one JSON line each
std::wstring privacyUrl();   // the page that says what is collected; empty if farsight.params names none

}   // namespace telemetry
