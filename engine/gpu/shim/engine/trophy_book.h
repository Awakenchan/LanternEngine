// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace BbEngine::TrophyBook {
#ifdef LANTERN_TROPHY_BOOK_MUTANTS
enum class Mutant : int { None = 0, DlcCountsForPlatinum, LatestTimeKept, PlatinumAtFirst, RecordTwice, SaveAnnounced, kCount };
inline int g_mutant = 0;
inline bool Is(Mutant m) { return g_mutant == int(m); }
#define LANTERN_TB_MUTANT(name) (::BbEngine::TrophyBook::Is(::BbEngine::TrophyBook::Mutant::name))
#else
#define LANTERN_TB_MUTANT(name) false
#endif

enum class Grade : int { Platinum, Gold, Silver, Bronze };

struct Trophy {
    int id;
    std::string_view name;
    Grade grade;
    bool dlc;
};

inline constexpr Trophy kTrophies[] = {
    {0, "Bloodborne", Grade::Platinum, false},
    {1, "Yharnam Sunrise", Grade::Gold, false},
    {2, "Honoring Wishes", Grade::Gold, false},
    {3, "Childhood's Beginning", Grade::Gold, false},
    {4, "Yharnam, Pthumerian Queen", Grade::Gold, false},
    {5, "Hunter's Essence", Grade::Gold, false},
    {6, "Hunter's Craft", Grade::Gold, false},
    {7, "Weapon Master", Grade::Silver, false},
    {8, "Blood Gem Master", Grade::Silver, false},
    {9, "Rune Master", Grade::Silver, false},
    {10, "Cainhurst", Grade::Silver, false},
    {11, "The Choir", Grade::Silver, false},
    {12, "The Source of the Dream", Grade::Silver, false},
    {13, "Nightmare Lecture Building", Grade::Silver, false},
    {14, "Father Gascoigne", Grade::Bronze, false},
    {15, "Vicar Amelia", Grade::Bronze, false},
    {16, "Shadow of Yharnam", Grade::Bronze, false},
    {17, "Rom, the Vacuous Spider", Grade::Bronze, false},
    {18, "The One Reborn", Grade::Bronze, false},
    {19, "Micolash, Host of the Nightmare", Grade::Bronze, false},
    {20, "Mergo's Wet Nurse", Grade::Bronze, false},
    {21, "Cleric Beast", Grade::Bronze, false},
    {22, "Blood-starved Beast", Grade::Bronze, false},
    {23, "The Witch of Hemwick", Grade::Bronze, false},
    {24, "Darkbeast Paarl", Grade::Bronze, false},
    {25, "Amygdala", Grade::Bronze, false},
    {26, "Martyr Logarius", Grade::Bronze, false},
    {27, "Celestial Emissary", Grade::Bronze, false},
    {28, "Ebrietas, Daughter of the Cosmos", Grade::Bronze, false},
    {29, "Blood Gem Contact", Grade::Bronze, false},
    {30, "Rune Contact", Grade::Bronze, false},
    {31, "Chalice of Pthumeru", Grade::Bronze, false},
    {32, "Chalice of Ailing Loran", Grade::Bronze, false},
    {33, "Chalice of Isz", Grade::Bronze, false},
    {34, "Old Hunter's Essence", Grade::Gold, true},
    {35, "Orphan of Kos", Grade::Silver, true},
    {36, "Ludwig, the Holy Blade", Grade::Bronze, true},
    {37, "Lady Maria of the Astral Clocktower", Grade::Bronze, true},
    {38, "Living Failures", Grade::Bronze, true},
    {39, "Laurence, the First Vicar", Grade::Bronze, true},
};
inline constexpr int kTrophyCount = int(sizeof(kTrophies) / sizeof(kTrophies[0]));
inline constexpr int kPlatinumId = 0;
inline constexpr std::string_view kLogName = "trophies.log";
inline constexpr std::string_view kSourceUnlocked = "unlocked";
inline constexpr std::string_view kSourceOwnSave = "own-save";
static_assert(kTrophyCount == 40);

inline const Trophy* Find(int id) {
    for (const Trophy& t : kTrophies)
        if (t.id == id) return &t;
    return nullptr;
}

enum class Kind { Unlocked, OwnSave };

inline std::string_view SourceOf(Kind kind) {
    return kind == Kind::Unlocked ? kSourceUnlocked : kSourceOwnSave;
}

inline std::string Line(int id, std::int64_t when, std::string_view source, std::string_view role) {
    std::string out = std::to_string(id) + " " + std::to_string(when);
    if (!source.empty()) {
        out += " ";
        out += source;
        if (!role.empty()) {
            out += " ";
            out += role;
        }
    }
    return out;
}

inline bool IsWhite(char c) {
    return c == ' ' || (c >= '\t' && c <= '\r');
}

template <typename T> bool ParseInteger(std::string_view text, T* out) {
    while (!text.empty() && IsWhite(text.front())) text.remove_prefix(1);
    while (!text.empty() && IsWhite(text.back())) text.remove_suffix(1);
    bool negative = false;
    if (!text.empty() && (text.front() == '+' || text.front() == '-')) {
        negative = text.front() == '-';
        text.remove_prefix(1);
    }
    if (text.empty()) return false;
    const std::uint64_t most = negative ? std::uint64_t(std::numeric_limits<T>::max()) + 1u
                                        : std::uint64_t(std::numeric_limits<T>::max());
    std::uint64_t magnitude = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        const std::uint64_t digit = std::uint64_t(c - '0');
        if (magnitude > (most - digit) / 10) return false;
        magnitude = magnitude * 10 + digit;
    }
    *out = negative ? T(0 - magnitude) : T(magnitude);
    return true;
}

inline std::vector<std::string_view> Lines(std::string_view text) {
    std::vector<std::string_view> lines;
    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t end = text.find_first_of("\r\n", start);
        if (end == std::string_view::npos) {
            lines.push_back(text.substr(start));
            break;
        }
        lines.push_back(text.substr(start, end - start));
        start = end + (text[end] == '\r' && end + 1 < text.size() && text[end + 1] == '\n' ? 2 : 1);
    }
    return lines;
}

inline std::map<int, std::int64_t> Read(std::string_view text) {
    if (text.substr(0, 3) == "\xEF\xBB\xBF") text.remove_prefix(3);
    std::map<int, std::int64_t> read;
    for (std::string_view line : Lines(text)) {
        std::vector<std::string_view> parts;
        std::size_t at = 0;
        while (at <= line.size()) {
            const std::size_t space = line.find(' ', at);
            const std::string_view part = line.substr(at, space == std::string_view::npos ? std::string_view::npos : space - at);
            if (!part.empty()) parts.push_back(part);
            if (space == std::string_view::npos) break;
            at = space + 1;
        }
        std::int32_t id = 0;
        std::int64_t when = 0;
        if (parts.size() < 2 || !ParseInteger<std::int32_t>(parts[0], &id) ||
            !ParseInteger<std::int64_t>(parts[1], &when))
            continue;
        const auto seen = read.find(id);
        if (seen == read.end() || (LANTERN_TB_MUTANT(LatestTimeKept) ? when > seen->second : when < seen->second)) read[id] = when;
    }
    return read;
}

struct Outcome {
    std::vector<std::string> appended;
    std::vector<int> announced;
};

class Book {
public:
    const std::map<int, std::int64_t>& Unlocked() const { return unlocked_; }

    std::vector<int> Refresh(std::string_view file_text) {
        std::vector<std::pair<std::int64_t, int>> order;
        for (const auto& [id, when] : Read(file_text)) order.emplace_back(when, id);
        std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        std::vector<int> found;
        for (const auto& [when, id] : order) {
            const auto seen = unlocked_.find(id);
            if (seen == unlocked_.end()) found.push_back(id);
            if (seen == unlocked_.end() || when < seen->second) unlocked_[id] = when;
        }
        return found;
    }

    Outcome Record(int id, std::int64_t when, Kind kind, std::string_view role) {
        Outcome out;
        if (!unlocked_.count(id) || LANTERN_TB_MUTANT(RecordTwice)) {
            unlocked_[id] = when;
            out.appended.push_back(Line(id, when, SourceOf(kind), role));
            if (kind == Kind::Unlocked || LANTERN_TB_MUTANT(SaveAnnounced)) out.announced.push_back(id);
        }
        AwardPlatinum(out);
        return out;
    }

private:
    void AwardPlatinum(Outcome& out) {
        if (unlocked_.count(kPlatinumId)) return;
        std::int64_t when = 0;
        bool first = true;
        for (const Trophy& t : kTrophies) {
            if (t.id == kPlatinumId || (t.dlc && !LANTERN_TB_MUTANT(DlcCountsForPlatinum))) continue;
            const auto seen = unlocked_.find(t.id);
            if (seen == unlocked_.end()) return;
            if (first || (LANTERN_TB_MUTANT(PlatinumAtFirst) ? seen->second < when : seen->second > when)) when = seen->second;
            first = false;
        }
        unlocked_[kPlatinumId] = when;
        out.appended.push_back(Line(kPlatinumId, when, "", ""));
        out.announced.push_back(kPlatinumId);
    }

    std::map<int, std::int64_t> unlocked_;
};
}
