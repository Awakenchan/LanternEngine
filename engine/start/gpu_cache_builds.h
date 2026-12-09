// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#ifdef LANTERN_GPU_CACHE_BUILDS_MUTANTS
namespace GpuCacheBuilds {
inline int g_mutant = 0;
}
#define LANTERN_GPU_CACHE_BUILDS_PICK(n, wrong, right) (::GpuCacheBuilds::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_GPU_CACHE_BUILDS_PICK(n, wrong, right) (right)
#endif

namespace GpuCacheBuilds {
namespace fs = std::filesystem;

inline constexpr int kMutants = 10;
inline constexpr const char* kParked = "builds";
inline constexpr const char* kOrder = "order.txt";
inline constexpr std::size_t kDefaultKeep = 0;

inline std::function<bool(const fs::path&, const fs::path&)> g_move = [](const fs::path& from, const fs::path& to) {
    std::error_code error;
    fs::rename(from, to, error);
    return !error;
};

inline std::string FolderName(const std::string& identity) {
    const std::string id = LANTERN_GPU_CACHE_BUILDS_PICK(10, identity, identity.rfind("gpu ", 0) == 0 ? identity.substr(4) : identity);
    std::string out;
    for (const char c : id) {
        const bool plain = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_';
        out.push_back(plain ? c : '_');
    }
    if (out.size() > 64) out.resize(64);
    return out;
}

inline std::vector<fs::path> Titles(const fs::path& folder) {
    std::vector<fs::path> out;
    std::error_code error;
    for (const auto& entry : fs::directory_iterator(folder, error)) {
        std::error_code e;
        if (!entry.is_directory(e) || entry.is_symlink(e)) continue;
        if (LANTERN_GPU_CACHE_BUILDS_PICK(8, false, entry.path().filename() == kParked)) continue;
        out.push_back(entry.path());
    }
    std::sort(out.begin(), out.end());
    return out;
}

inline std::vector<std::string> ReadOrder(const fs::path& parked) {
    std::vector<std::string> out;
    std::ifstream in(parked / kOrder);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty() && line == FolderName(line) && std::find(out.begin(), out.end(), line) == out.end()) out.push_back(line);
    }
    return out;
}

inline void WriteOrder(const fs::path& parked, const std::vector<std::string>& order) {
    const fs::path file = parked / kOrder, temporary = parked / "order.txt.tmp";
    {
        std::ofstream out(temporary, std::ios::trunc);
        for (const auto& id : order) out << id << '\n';
        if (!out) return;
    }
    std::error_code error;
    fs::rename(temporary, file, error);
}

inline std::vector<std::string> Known(const fs::path& parked) {
    std::vector<std::string> order = ReadOrder(parked);
    std::vector<std::string> extra;
    std::error_code error;
    for (const auto& entry : fs::directory_iterator(parked, error)) {
        std::error_code e;
        if (!entry.is_directory(e)) continue;
        const std::string id = entry.path().filename().string();
        if (std::find(order.begin(), order.end(), id) == order.end()) extra.push_back(id);
    }
    std::sort(extra.begin(), extra.end());
    order.insert(order.end(), extra.begin(), extra.end());
    std::vector<std::string> present;
    for (const auto& id : order) {
        std::error_code e;
        if (fs::is_directory(parked / id, e)) present.push_back(id);
    }
    return present;
}

inline void Touch(const fs::path& parked, const std::string& id) {
    std::vector<std::string> order = Known(parked);
    order.erase(std::remove(order.begin(), order.end(), id), order.end());
    if (LANTERN_GPU_CACHE_BUILDS_PICK(4, true, false)) order.push_back(id);
    else order.insert(order.begin(), id);
    WriteOrder(parked, order);
}

inline int Prune(const fs::path& parked, std::size_t keep, const std::vector<std::string>& protect) {
    if (keep == 0) return 0;
    const std::vector<std::string> order = Known(parked);
    std::vector<std::string> kept;
    int removed = 0;
    std::size_t count = 0;
    for (const auto& id : order) {
        const bool guarded =
            LANTERN_GPU_CACHE_BUILDS_PICK(3, false, std::find(protect.begin(), protect.end(), id) != protect.end());
        if (guarded || count < keep) {
            kept.push_back(id);
            ++count;
            continue;
        }
        std::error_code error;
        fs::remove_all(parked / id, error);
        if (error) kept.push_back(id);
        else ++removed;
    }
    WriteOrder(parked, kept);
    return removed;
}

struct Outcome {
    bool legacy = false;
    int parked = 0;
    int restored = 0;
    int recompiled = 0;
    int failed = 0;
    int pruned = 0;
    std::string from;
    std::string to;
};

inline Outcome Switch(const fs::path& cache, const std::string& stamped, const std::string& identity, std::size_t keep,
                      const std::function<bool(const fs::path&)>& recompile) {
    Outcome o;
    o.from = FolderName(stamped);
    o.to = FolderName(identity);
    if (LANTERN_GPU_CACHE_BUILDS_PICK(9, o.to.empty(), o.from.empty() || o.to.empty()) || o.from == o.to) {
        o.legacy = true;
        return o;
    }
    const fs::path parked = cache / kParked;
    std::error_code error;
    const std::vector<fs::path> live = Titles(cache);
    std::vector<fs::path> moved;
    if (!live.empty()) {
        fs::create_directories(parked / o.from, error);
        if (error) {
            o.legacy = true;
            return o;
        }
        for (const auto& title : live) {
            const fs::path target = parked / o.from / title.filename();
            std::error_code e;
            if (LANTERN_GPU_CACHE_BUILDS_PICK(6, false, fs::exists(target, e))) fs::remove_all(target, e);
            if (!g_move(title, target)) {
                if (LANTERN_GPU_CACHE_BUILDS_PICK(5, false, true)) {
                    for (auto it = moved.rbegin(); it != moved.rend(); ++it) g_move(parked / o.from / it->filename(), *it);
                }
                o.legacy = true;
                return o;
            }
            moved.push_back(title);
        }
        o.parked = static_cast<int>(moved.size());
        Touch(parked, o.from);
    }
    const fs::path mine = parked / o.to;
    if (LANTERN_GPU_CACHE_BUILDS_PICK(1, false, fs::is_directory(mine, error))) {
        for (const auto& title : Titles(mine)) {
            std::error_code e;
            const fs::path target = cache / title.filename();
            if (fs::exists(target, e)) continue;
            if (g_move(title, target)) ++o.restored;
        }
        std::error_code e;
        if (Titles(mine).empty()) fs::remove_all(mine, e);
    }
    for (const auto& title : moved) {
        const fs::path target = cache / title.filename();
        std::error_code e;
        if (LANTERN_GPU_CACHE_BUILDS_PICK(7, o.restored > 0, fs::exists(target, e))) continue;
        const fs::path source = parked / o.from / title.filename();
        fs::copy(source, target, fs::copy_options::recursive, e);
        const fs::path compiled = LANTERN_GPU_CACHE_BUILDS_PICK(2, source, target);
        if (!e && recompile(compiled)) {
            ++o.recompiled;
            continue;
        }
        ++o.failed;
        std::error_code r;
        fs::remove_all(target, r);
    }
    std::vector<std::string> keep_ids = {o.from};
    std::error_code e;
    if (fs::is_directory(mine, e)) keep_ids.push_back(o.to);
    o.pruned = Prune(parked, keep, keep_ids);
    return o;
}
}
