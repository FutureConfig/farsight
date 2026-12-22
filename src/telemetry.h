// Anonymous usage statistics for the viewer, sent to Aptabase (aptabase.com).
//
// Two tiers. The install count is on by default: one event when Farsight
// starts and one a day while it runs, carrying the version, the Windows
// version and a random install id. Detailed usage is asked for once and off
// until agreed to: what people do with Farsight, worked out in usage.cpp.
//
// Nothing in either tier names a machine, a user, a process, a file or an
// address, and the compiler sees to it: an event carries numbers, yes or no,
// and Words, and only text written in the source can become a Word. The few
// values that are put together while Farsight runs (the install id, version
// numbers, the screen's size, the week) are made in telemetry.cpp alone.
//
// The agent on a watched PC never includes this file and sends nothing.
#pragma once

#include <cstdint>
#include <string>

namespace telemetry {

// A name or a value that goes out with an event. The constructor only runs in
// the compiler, so handing it anything typed, read from a machine or built
// while Farsight runs does not compile.
class Word {
public:
    consteval Word(const char* literal) : s_(literal) {
        int n = 0;
        for (const char* c = literal; *c; c++, n++)
            if (*c < 33 || *c > 126 || *c == '"' || *c == '\\') throw "a Word is plain text without spaces or quotes";
        if (n < 1 || n > 40) throw "a Word has 1 to 40 characters";   // Aptabase takes no longer a name
    }
    constexpr const char* str() const { return s_; }

private:
    const char* s_;
};

// The properties of one event.
class Props {
public:
    Props& s(Word key, Word value);
    Props& n(Word key, double value);
    Props& b(Word key, bool value);
    Props& version(Word key, const std::string& value);   // digits and dots; anything else goes out as "unknown"
    Props& add(const Props& more);

private:
    friend struct Inside;   // telemetry.cpp
    std::string json_;      // the inside of a JSON object
};

// automatedRun: a test run (FARSIGHT_BACKGROUND / FARSIGHT_PROBE). Those send
// nothing unless FARSIGHT_TELEMETRY_URL points them at a local stand-in, or
// FARSIGHT_TELEMETRY_DEBUG marks what they send as coming from a test build.
void init(const std::wstring& dataDir, const char* appVersion, bool automatedRun);
void shutdown();     // waits a few seconds for what is queued to go out

bool available();    // false when farsight.params gives no Aptabase key: nothing is ever sent
bool basic();        // the install count is on
bool detailed();     // detailed usage is on
bool undecided();    // detailed usage has not been answered yet, or
bool askAgain();     // was agreed to when it covered less than it does now

void setBasic(bool on);
// launchExtras: what a detailed app_started carries, sent again when detailed usage is switched on.
void setDetailed(bool on, Word source, const Props& launchExtras);

// Once per process. updatedInApp: this run replaced an older version by itself.
void launched(Word kind, const Props& detailedExtras, bool updatedInApp);
void tick();         // every minute or so: the daily ping

// Detailed tier. track() is for things as they happen, a dozen of each kind a
// day at most; report() is for summing up, at a moment that may lie in the past
// (milliseconds since 1970; 0 is now).
void track(Word name, const Props& props = {});
void report(Word name, const Props& props, uint64_t at = 0);
int leftOut();       // how many events the daily limits have kept back since the last call

void aboutInstall(Props& p);   // how long this install has been around, and its random id

void stillInUse();             // the window can be seen, so this is still the same session

// Running totals that have not been reported yet. They are kept in telemetry.ini
// so that a run that never gets to close (Windows shutting down, a crash) can
// still be reported by the next one. Empty clears them.
void keep(const std::string& totals, bool now = false);
std::string kept();

std::wstring logFile();      // every event sent, one JSON line each
std::wstring privacyUrl();   // the page that says what is collected; empty if farsight.params names none

}   // namespace telemetry
