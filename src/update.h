// The viewer keeps itself up to date from the project's GitHub releases.
//
// When Farsight starts, and once a day while it runs, it asks GitHub for the
// latest release, unless that is switched off or this is a test run. A newer
// version is only offered: nothing is downloaded until the user chooses to
// install it. Installing asks GitHub again, so it gets the latest release as it
// stands then, and that release's farsight.exe has to match the size GitHub
// lists, start like a Windows program, hash to the SHA-256 published beside it
// as farsight.exe.sha256, and carry the release's version in its own version
// resource. Windows will not overwrite a running exe but does let it be
// renamed, so this copy becomes <exe>.old, the download takes its name, and
// once this run has saved its settings the new version is started with the
// same arguments plus --updated=<old version>. That run deletes the .old file.
//
// Where updates come from is configuration: update_url and releases_url in
// farsight.params. The agent on a watched PC contains none of this.
#pragma once

#include <cstdint>
#include <string>

namespace update {

enum class Phase {
    Off,          // nothing is asked: farsight.params names nowhere, or a test run (note says which)
    Idle,         // not asked yet this run
    Checking,
    Latest,       // this is the newest version
    CheckFailed,  // the last check got no usable answer (note)
    Available,    // a newer version: canInstall, or note says why this copy cannot replace itself
    Downloading,  // progress
    Installing,   // checking the download and putting it in place
    Restarting,   // in place: the new version starts once this run has saved its settings
    Failed,       // could not be installed (note); this copy is unchanged
};

struct Status {
    Phase phase = Phase::Off;
    std::wstring current;     // this copy's version
    std::wstring latest;      // the newer version, while there is one
    std::wstring published;   // its release date, as this PC writes dates
    std::wstring notesUrl;    // its release page
    std::wstring note;        // what went wrong, or why this copy cannot replace itself
    bool canInstall = false;
    double progress = 0;      // 0..1 while downloading
    int64_t checkedAt = 0;    // seconds since 1970: the last check that got an answer
    uint32_t seq = 0;         // changes whenever anything above does
};

// automatedRun: a test run, which asks nobody unless FARSIGHT_UPDATE_URL points
// it at a stand-in on this PC. demo: no check unless asked for, and the switch
// is not saved. ready: called on a worker thread once a new version is in
// place, so the app can close and call restart().
void init(const std::wstring& settingsIni, bool automatedRun, bool demo, void (*ready)());
void shutdown();

bool automatic();                    // the check at start-up and once a day is on
void setAutomatic(bool on);
void check();                        // now, because the user asked
void install();                      // the latest release: download, check, put in place, then ready()
bool restart();                      // start the version install() put in place; false if it did not start
Status status();
uint32_t seq();                      // cheap: has anything in status() changed?

std::wstring releasesUrl();                      // every release; empty when farsight.params names none
std::wstring notesUrl(const std::wstring& ver);  // one version's release page
std::wstring updatedFrom();                      // --updated=<version>: the older version this run replaced

// farsight.exe --selftest-update <file>: ask once, as the daily check does, and
// describe what came back. Call instead of init(); nothing is saved or installed.
std::wstring selftest();

}   // namespace update
