// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef LANTERN_SAVED_META_MEMO_MUTANTS
namespace BbEngine::SavedMetaMemo {
inline int g_mutant = 0;
}
#define LANTERN_META_MEMO_PICK(n, wrong, right) (::BbEngine::SavedMetaMemo::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_META_MEMO_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::SavedMetaMemo {

inline constexpr int kMutants = 6;
inline constexpr std::string_view kExtension = ".meta";
inline constexpr std::uint64_t kWindowNs = 1'000'000'000ull;

enum class Answer { Held, Missing, Disk };

struct Counts {
    std::uint64_t held = 0;
    std::uint64_t missing = 0;
    std::uint64_t disk = 0;
    std::uint64_t disk_ns = 0;
    std::uint64_t longest_disk_ns = 0;
    [[nodiscard]] bool Any() const {
        return held + missing + disk != 0;
    }
};

class Memo {
public:
    template <typename Files>
    void Seed(const Files& files, bool complete) {
        blobs.clear();
        for (const auto& [file, bytes] : files) {
            const std::string_view name{file};
            if (name.size() > kExtension.size() && name.substr(name.size() - kExtension.size()) == kExtension) {
                blobs.insert_or_assign(std::string{name.substr(0, name.size() - kExtension.size())}, bytes);
            }
        }
        seeded = true;
        this->complete = LANTERN_META_MEMO_PICK(1, true, complete);
    }

    void Cleared() {
        blobs.clear();
        seeded = true;
        complete = true;
    }

    void Hold(const std::string& name, const std::uint8_t* data, std::size_t size) {
        if (!LANTERN_META_MEMO_PICK(2, true, seeded)) {
            return;
        }
        blobs.insert_or_assign(name, std::vector<std::uint8_t>(data, data + size));
    }

    void Drop(const std::string& name) {
        if (LANTERN_META_MEMO_PICK(3, false, true)) {
            blobs.erase(name);
        }
    }

    [[nodiscard]] Answer Find(const std::string& name, std::vector<std::uint8_t>& out) const {
        if (!seeded || !LANTERN_META_MEMO_PICK(4, true, complete)) {
            return Answer::Disk;
        }
        const auto found = blobs.find(name);
        if (found == blobs.end()) {
            out.clear();
            return Answer::Missing;
        }
        out = found->second;
        return Answer::Held;
    }

    [[nodiscard]] bool Seeded() const {
        return seeded;
    }
    [[nodiscard]] bool Complete() const {
        return seeded && complete;
    }
    [[nodiscard]] std::size_t Size() const {
        return blobs.size();
    }
    [[nodiscard]] std::size_t Bytes() const {
        std::size_t total = 0;
        for (const auto& [name, bytes] : blobs) {
            total += bytes.size();
        }
        return total;
    }

private:
    bool seeded = false;
    bool complete = false;
    std::unordered_map<std::string, std::vector<std::uint8_t>> blobs;
};

struct Window {
    bool open = false;
    std::uint64_t start_ns = 0;
    Counts counts;
};

inline bool Roll(Window& window, std::uint64_t now_ns, Counts& done, double& seconds) {
    if (!window.open || now_ns - window.start_ns < LANTERN_META_MEMO_PICK(5, 0ull, kWindowNs)) {
        return false;
    }
    done = window.counts;
    seconds = double(now_ns - window.start_ns) / 1e9;
    window = {};
    return done.Any();
}

inline void Note(Window& window, std::uint64_t now_ns, Answer answer, std::uint64_t disk_ns) {
    if (!window.open) {
        window.open = true;
        window.start_ns = now_ns;
    }
    switch (answer) {
    case Answer::Held:
        ++window.counts.held;
        break;
    case Answer::Missing:
        ++window.counts.missing;
        break;
    case Answer::Disk:
        ++window.counts.disk;
        window.counts.disk_ns += disk_ns;
        if (disk_ns > window.counts.longest_disk_ns) {
            window.counts.longest_disk_ns = LANTERN_META_MEMO_PICK(6, window.counts.longest_disk_ns, disk_ns);
        }
        break;
    }
}

inline std::string Line(const Counts& counts, double seconds, bool on) {
    char text[384];
    std::snprintf(text, sizeof text,
                  "GPU cache reads in play (%.1f s): %llu saved shader variant records from memory, %llu known "
                  "missing, %llu files read from disk in %.1f ms (longest %.1f ms) (LANTERN_CACHE_META_MEMORY=%d)\n",
                  seconds, static_cast<unsigned long long>(counts.held), static_cast<unsigned long long>(counts.missing),
                  static_cast<unsigned long long>(counts.disk), double(counts.disk_ns) / 1e6,
                  double(counts.longest_disk_ns) / 1e6, on ? 1 : 0);
    return text;
}

bool On();
void Seed(const std::unordered_map<std::string, std::vector<std::uint8_t>>& files, bool complete);
void Cleared();
void Hold(bool meta, const std::string& name, const std::uint8_t* data, std::size_t size);
void Drop(bool meta, const std::string& name);
bool Find(bool meta, const std::string& name, std::vector<std::uint8_t>& out);
void PlayStarts();
std::uint64_t NowNs();
void NoteDisk(std::uint64_t start_ns);
void Flush();

class DiskTimer {
public:
    DiskTimer() : start_ns{NowNs()} {}
    ~DiskTimer() {
        NoteDisk(start_ns);
    }
    DiskTimer(const DiskTimer&) = delete;
    DiskTimer& operator=(const DiskTimer&) = delete;

private:
    std::uint64_t start_ns;
};

}
