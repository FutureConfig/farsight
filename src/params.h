// Values from farsight.params, which the build packs into the viewer as
// resource 102. Configuration lives there, not in the code: the Aptabase key,
// the privacy link, where updates come from. A name that is missing, or has
// nothing after the "=", gives an empty string.
#pragma once

#include <windows.h>

#include <string>

inline std::string param(const char* name) {
    static const std::string file = [] {
        HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(102), RT_RCDATA);
        HGLOBAL mem = res ? LoadResource(nullptr, res) : nullptr;
        const char* p = mem ? static_cast<const char*>(LockResource(mem)) : nullptr;
        return p ? std::string(p, SizeofResource(nullptr, res)) : std::string();
    }();
    auto trim = [](std::string s) {
        const char* blank = " \t\r";
        const size_t a = s.find_first_not_of(blank);
        if (a == std::string::npos) return std::string();
        return s.substr(a, s.find_last_not_of(blank) - a + 1);
    };
    for (size_t at = 0; at < file.size();) {
        size_t nl = file.find('\n', at);
        if (nl == std::string::npos) nl = file.size();
        const std::string line = trim(file.substr(at, nl - at));
        at = nl + 1;
        const size_t eq = line.find('=');
        if (line.empty() || line[0] == '#' || eq == std::string::npos) continue;
        if (trim(line.substr(0, eq)) == name) return trim(line.substr(eq + 1));
    }
    return {};
}
