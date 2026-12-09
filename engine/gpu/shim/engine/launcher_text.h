// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <string_view>

namespace BbEngine::LauncherText {
struct Entry {
    std::string_view english;
    std::string_view text;
};

struct Language {
    std::string_view code;
    const Entry* entries;
    std::size_t count;
};

#include "launcher_text.inc"

inline std::string_view T(std::string_view language, std::string_view english) {
    for (const Language& l : kLanguages) {
        if (l.code != language) continue;
        for (std::size_t i = 0; i < l.count; ++i)
            if (l.entries[i].english == english) return l.entries[i].text;
        return english;
    }
    return english;
}
}
