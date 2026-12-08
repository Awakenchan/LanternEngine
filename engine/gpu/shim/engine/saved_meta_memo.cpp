// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/saved_meta_memo.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>

#include "lantern_switches.h"

namespace BbEngine::SavedMetaMemo {
namespace {

std::mutex g_mutex;
Memo g_memo;
Window g_window;
std::atomic<bool> g_play{false};

void PrintRolled(std::uint64_t now_ns) {
    Counts done;
    double seconds = 0.0;
    if (Roll(g_window, now_ns, done, seconds)) {
        std::fputs(Line(done, seconds, On()).c_str(), stdout);
        std::fflush(stdout);
    }
}

void Count(Answer answer, std::uint64_t now_ns, std::uint64_t disk_ns) {
    if (!g_play.load(std::memory_order_relaxed)) {
        return;
    }
    PrintRolled(now_ns);
    Note(g_window, now_ns, answer, disk_ns);
}

}

bool On() {
    return Lantern::Switches::Get().cache_meta_memory;
}

std::uint64_t NowNs() {
    return std::uint64_t(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

void Seed(const std::unordered_map<std::string, std::vector<std::uint8_t>>& files, bool complete) {
    if (!On()) {
        return;
    }
    std::scoped_lock lock{g_mutex};
    g_memo.Seed(files, complete);
    std::printf("GPU cache: %zu saved shader variant records kept in memory for play (%.1f MiB%s; "
                "LANTERN_CACHE_META_MEMORY=1)\n",
                g_memo.Size(), double(g_memo.Bytes()) / (1024.0 * 1024.0),
                complete ? "" : ", not every file was read: play reads them from disk");
    std::fflush(stdout);
}

void Cleared() {
    if (!On()) {
        return;
    }
    std::scoped_lock lock{g_mutex};
    g_memo.Cleared();
}

void Hold(bool meta, const std::string& name, const std::uint8_t* data, std::size_t size) {
    if (!meta || !On()) {
        return;
    }
    std::scoped_lock lock{g_mutex};
    g_memo.Hold(name, data, size);
}

void Drop(bool meta, const std::string& name) {
    if (!meta || !On()) {
        return;
    }
    std::scoped_lock lock{g_mutex};
    g_memo.Drop(name);
}

bool Find(bool meta, const std::string& name, std::vector<std::uint8_t>& out) {
    if (!meta || !On()) {
        return false;
    }
    std::scoped_lock lock{g_mutex};
    const Answer answer = g_memo.Find(name, out);
    if (answer == Answer::Disk) {
        return false;
    }
    Count(answer, NowNs(), 0);
    return true;
}

void PlayStarts() {
    g_play.store(true, std::memory_order_relaxed);
}

void NoteDisk(std::uint64_t start_ns) {
    if (!g_play.load(std::memory_order_relaxed)) {
        return;
    }
    const std::uint64_t now_ns = NowNs();
    std::scoped_lock lock{g_mutex};
    Count(Answer::Disk, now_ns, now_ns - start_ns);
}

void Flush() {
    std::scoped_lock lock{g_mutex};
    PrintRolled(std::max(NowNs(), g_window.start_ns + kWindowNs));
}

}
