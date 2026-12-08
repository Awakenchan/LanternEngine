// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef LANTERN_PIPELINE_MANIFEST_MUTANTS
namespace Vulkan::PipelineManifest {
inline int g_mutant = 0;
}
#define LANTERN_MANIFEST_PICK(n, wrong, right) (::Vulkan::PipelineManifest::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_MANIFEST_PICK(n, wrong, right) (right)
#endif

namespace Vulkan::PipelineManifest {

inline constexpr int kMutants = 12;
inline constexpr std::uint32_t kIdleRuns = 16;
inline constexpr std::size_t kMaxEntries = 16384;
inline constexpr std::string_view kHeader = "lantern-pipeline-manifest 2";
inline constexpr std::string_view kHeaderV1 = "lantern-pipeline-manifest 1";
inline constexpr std::uint32_t kNoOrder = std::numeric_limits<std::uint32_t>::max();
inline constexpr std::size_t kNameChars = 20;

struct Entry {
    std::uint32_t uses = 0;
    std::uint32_t last_run = 0;
    std::uint32_t order = kNoOrder;
};

struct Book {
    std::uint32_t run = 0;
    std::uint32_t next_order = 0;
    std::map<std::string, Entry, std::less<>> entries;
};

struct Plan {
    std::set<std::string, std::less<>> drop;
    std::uint32_t run = 0;
    std::size_t kept = 0;
    std::size_t adopted = 0;
    std::size_t idle = 0;
    std::size_t over_cap = 0;
};

inline bool ValidName(std::string_view name) {
    if (name.size() != kNameChars || (name[0] != 'g' && name[0] != 'c') || name.substr(1, 3) != "_0x") {
        return false;
    }
    return std::all_of(name.begin() + 4, name.end(),
                       [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

inline std::string Write(const Book& book) {
    std::string out{kHeader};
    out += "\nrun " + std::to_string(book.run) + "\n";
    for (const auto& [name, entry] : book.entries) {
        out += name;
        out += ' ';
        out += std::to_string(entry.uses);
        out += ' ';
        out += std::to_string(entry.last_run);
        out += ' ';
        out += std::to_string(entry.order);
        out += '\n';
    }
    return out;
}

inline bool ParseNumber(std::string_view text, std::uint32_t& out) {
    if (text.empty()) {
        return false;
    }
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out);
    return error == std::errc{} && end == text.data() + text.size();
}

inline std::vector<std::string_view> Fields(std::string_view line) {
    std::vector<std::string_view> fields;
    std::size_t at = 0;
    while (at <= line.size()) {
        const std::size_t space = line.find(' ', at);
        const std::size_t end = space == std::string_view::npos ? line.size() : space;
        fields.push_back(line.substr(at, end - at));
        if (space == std::string_view::npos) {
            break;
        }
        at = space + 1;
    }
    return fields;
}

inline bool Read(std::string_view text, Book& out) {
    Book book;
    std::size_t at = 0;
    std::size_t line_no = 0;
    bool ordered = true;
    while (at < text.size()) {
        std::size_t end = text.find('\n', at);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        std::string_view line = text.substr(at, end - at);
        at = end + 1;
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (line_no++ == 0) {
            if (line != kHeader && line != kHeaderV1) {
                return false;
            }
            ordered = line == kHeader;
            continue;
        }
        const auto fields = Fields(line);
        if (line_no == 2) {
            if (fields.size() != 2 || fields[0] != "run" || !ParseNumber(fields[1], book.run)) {
                return false;
            }
            continue;
        }
        if (line.empty()) {
            continue;
        }
        Entry entry;
        if (fields.size() != (ordered ? 4u : 3u) || !ValidName(fields[0]) || !ParseNumber(fields[1], entry.uses) ||
            !ParseNumber(fields[2], entry.last_run) || LANTERN_MANIFEST_PICK(1, false, entry.last_run > book.run)) {
            return false;
        }
        if (ordered && !ParseNumber(fields[3], entry.order)) {
            return false;
        }
        if (!book.entries.emplace(std::string(fields[0]), entry).second) {
            return false;
        }
    }
    if (line_no < LANTERN_MANIFEST_PICK(2, 1u, 2u)) {
        return false;
    }
    out = std::move(book);
    return true;
}

inline Plan MakePlan(Book& book, const std::vector<std::string>& names) {
    Plan plan;
    plan.run = book.run + LANTERN_MANIFEST_PICK(3, 0u, 1u);
    std::vector<std::pair<std::string, Entry>> kept;
    for (const auto& name : names) {
        if (!ValidName(name)) {
            continue;
        }
        Entry entry;
        if (const auto it = book.entries.find(name); it != book.entries.end()) {
            entry = it->second;
        } else {
            entry.last_run = LANTERN_MANIFEST_PICK(4, 0u, book.run);
            entry.order = kNoOrder;
            ++plan.adopted;
        }
        if (plan.run - entry.last_run > LANTERN_MANIFEST_PICK(5, kIdleRuns - 1, kIdleRuns)) {
            plan.drop.insert(name);
            ++plan.idle;
        } else {
            kept.emplace_back(name, entry);
        }
    }
    if (kept.size() > LANTERN_MANIFEST_PICK(6, kMaxEntries + 2, kMaxEntries)) {
        std::stable_sort(kept.begin(), kept.end(), [](const auto& a, const auto& b) {
            if (a.second.last_run != b.second.last_run) {
                return LANTERN_MANIFEST_PICK(7, a.second.last_run < b.second.last_run,
                                             a.second.last_run > b.second.last_run);
            }
            return a.second.uses > b.second.uses;
        });
        for (std::size_t i = kMaxEntries; i < kept.size(); ++i) {
            plan.drop.insert(kept[i].first);
            ++plan.over_cap;
        }
        kept.resize(kMaxEntries);
    }
    book.entries.clear();
    for (auto& [name, entry] : kept) {
        book.entries.emplace(std::move(name), entry);
    }
    book.run = plan.run;
    book.next_order = 0;
    plan.kept = book.entries.size();
    return plan;
}

inline bool Take(Book& book, std::string_view name) {
    if (!ValidName(name)) {
        return false;
    }
    auto it = book.entries.find(name);
    const bool fresh = it == book.entries.end();
    if (fresh) {
        it = book.entries.emplace(std::string(name), Entry{}).first;
    }
    if (LANTERN_MANIFEST_PICK(8, true, it->second.last_run != book.run || fresh)) {
        ++it->second.uses;
        it->second.last_run = book.run;
        it->second.order = LANTERN_MANIFEST_PICK(9, 0u, book.next_order++);
    }
    return fresh;
}

using Rank = std::pair<std::uint32_t, std::uint32_t>;

inline Rank RankOf(const Book& book, std::string_view name) {
    const auto it = book.entries.find(name);
    if (it == book.entries.end()) {
        return {0, kNoOrder};
    }
    return {LANTERN_MANIFEST_PICK(10, 0u, it->second.last_run), it->second.order};
}

inline bool Before(const Rank& a, const Rank& b) {
    if (a.first != b.first) {
        return LANTERN_MANIFEST_PICK(11, a.first < b.first, a.first > b.first);
    }
    return LANTERN_MANIFEST_PICK(12, a.second > b.second, a.second < b.second);
}

inline void Order(const Book& book, std::vector<std::string>& names) {
    std::stable_sort(names.begin(), names.end(), [&book](const std::string& a, const std::string& b) {
        return Before(RankOf(book, a), RankOf(book, b));
    });
}

}
