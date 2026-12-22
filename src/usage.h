// What people do with Farsight: the detailed usage statistics (telemetry.h has
// the consent, the limits and the sending). The app says what is on screen, what
// was used and how it turned out; this keeps count, and sums a run up when it
// ends, or once a day while it goes on. docs/STATISTICS.md lists every event.
//
// It only ever deals in counts, minutes and the words listed in usage.cpp.
// Nothing here can take a name, an address, a reading or anything typed, and
// nothing is counted at all until detailed usage has been agreed to.
#pragma once

#include "telemetry.h"

namespace usage {

// The parts of the window. The last five are the list views.
enum class View { Machines, Cpu, Processors, Memory, Gpu, Disks, Network, Processes, Files, Connections, Listening, Health, Count };

// Things that are only counted: how often, never with what.
enum class Did {
    SwitchMachine, SwitchMachineByKey, MachineMenu, Reconnect, RemoveMachine,
    CopySshSetup, CopyWinRmSetup, CreateSshKey, TrustWinRm, SignInWinRm, ForgetSignIn,
    ProcessMenu, HealthChip, PaneMenu, ResizePane,
    Settings, SettingsFolder, UsageDialog, SentLog, PrivacyDetails,
    UpdatesDialog, CheckForUpdates, InstallUpdate, UpdateNotNow, WhatsNew, ReleasePage, AllReleases,
    TriedTyping, TriedFind, TriedCopy,   // with no dialog open, where none of these does anything
    Count
};

// Choices, reported once they have settled. Each has its own list of words, in the order the app numbers them.
enum class Setting { TimeWindow, SampleRate, HdrLevel, Processors, HealthChips, FrameTime, ConnectUsing, UpdateCheck, Count };

// Why a machine could not be reached.
enum class Why {
    NotTried, NameNotFound, TimedOut, Refused, Unreachable, KeyNotAccepted, HostKeyChanged, Dropped, NoSshHere,   // SSH
    NotTrusted, AccessDenied, SignInUnreadable, CannotConnect, NoPowerShell,                                      // WinRM
    CopyFailed, AgentDidNotStart, Other, Count
};

void start(bool demo, bool elevated);   // after telemetry::launched(); also reports a run that never got to close
void finish();                          // the window has closed
void save();                            // Windows is shutting down, and this run will not get to finish()

// What is on screen, told a few times a second.
struct Look {
    bool visible = false;         // not minimised or behind other windows, the PC unlocked and its screen on
    bool front = false;           // Farsight is the program being worked in
    double lastInput = -1e9;      // when the mouse or the keyboard was last used in its window
    uint32_t views = 0;           // the views on show, one bit each
    View at = View::Count;        // the one last pointed at
    int sortedBy[4] = {-1, -1, -1, -1};   // processes, files, connections, listening: the column; -1 is the usual order
    int filesBlocked = 0;         // 1: that view can only say that it needs administrator rights, 2: that it is not available
    int machine = 0;              // which one is on show (only ever counted)
    bool otherPc = false;         // it is not this PC
};
void look(const Look& l, double now);
void tick(int machines, int online, int ssh, int winrm);   // every few seconds

void did(Did what);
void opened(View v);              // brought up: a tab, or the switch inside one
void read(View v);                // the pointer came to rest on something that shows its details
void sorted(View v);
void scrolled(View v);
void deadClick(View v);           // a click on something that does nothing
void changed(Setting s, int value, telemetry::Word from);
void layoutChanged(telemetry::Word change, View pane);

// Things people set out to do, and how they turned out.
void processEnded(telemetry::Word result, View from, int sortedBy, bool otherPc);
void standbyCleared(telemetry::Word result, bool otherPc);
void restartAsAdmin(telemetry::Word result, telemetry::Word from);
void addDialogClosed(telemetry::Word result, int connectUsing, bool sshCopied, bool winrmCopied, bool refused, double minutes);
void firstConnection(bool winrm, Why ssh, Why winrmBefore, int tries, double minutes);
bool connectFailed(bool addedNow, Why ssh, Why winrm);   // false: nothing is being counted yet, so it is still to be told
void connectionLost();

telemetry::Word word(Setting s, int value);
telemetry::Word howMany(int n);   // a count as a range, so that a dashboard can chart it

}   // namespace usage
