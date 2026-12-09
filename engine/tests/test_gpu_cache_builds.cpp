// SPDX-License-Identifier: GPL-3.0-or-later
#include "start/gpu_cache_builds.h"
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#ifdef _WIN32
#include <process.h>
#define LANTERN_TEST_PID _getpid()
#else
#include <unistd.h>
#define LANTERN_TEST_PID getpid()
#endif

namespace B = GpuCacheBuilds;
namespace fs = std::filesystem;

namespace {
int g_failed = 0;
bool g_quiet = false;
fs::path g_root;
int g_case = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        if (!g_quiet) std::printf("FAILED: %s\n", what);
        ++g_failed;
    }
}

std::string Read(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return "<missing>";
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

void Write(const fs::path& file, const std::string& text) {
    std::error_code error;
    fs::create_directories(file.parent_path(), error);
    std::ofstream(file, std::ios::binary | std::ios::trunc) << text;
}

fs::path Fresh() {
    const fs::path cache = g_root / ("case-" + std::to_string(++g_case)) / "cache";
    std::error_code error;
    fs::remove_all(cache.parent_path(), error);
    fs::create_directories(cache, error);
    if (error) {
        std::printf("FAIL: cannot make %s\n", cache.string().c_str());
        std::exit(2);
    }
    return cache;
}

struct Lab {
    std::string compiler;
    int runs = 0;
    bool fail = false;
    bool operator()(const fs::path& folder) {
        ++runs;
        if (fail || !fs::is_regular_file(folder / "profile.bin")) return false;
        Write(folder / "1.spv", "spv of " + compiler);
        return true;
    }
};

void Title(const fs::path& folder, const std::string& compiler) {
    Write(folder / "profile.bin", "profile");
    Write(folder / "1.bbs", "states");
    Write(folder / "1.spv", "spv of " + compiler);
}

const std::string kA = "gpu aaaaaaaaaaaaaaaa", kB = "gpu bbbbbbbbbbbbbbbb", kC = "gpu cccccccccccccccc",
                  kD = "gpu dddddddddddddddd";

B::Outcome Start(const fs::path& cache, const std::string& identity, Lab& lab, std::size_t keep = B::kDefaultKeep) {
    lab.compiler = identity;
    const std::string stamped = Read(cache / "engine.txt");
    if (stamped == identity) return {};
    const auto o = B::Switch(cache, stamped == "<missing>" ? std::string() : stamped, identity, keep, std::ref(lab));
    if (!o.legacy) Write(cache / "engine.txt", identity);
    return o;
}

void Alternate() {
    const fs::path cache = Fresh();
    Title(cache / "CUSA03173", kA);
    Write(cache / "CUSA03173.vkcache", "driver");
    Write(cache / "engine.txt", kA);
    Lab lab;
    auto o = Start(cache, kB, lab);
    Check(!o.legacy && o.parked == 1 && o.recompiled == 1 && o.restored == 0 && lab.runs == 1,
          "a new build parks the old one and recompiles a copy once");
    Check(Read(cache / "CUSA03173" / "1.spv") == "spv of " + kB, "the new build's shaders are its own");
    Check(Read(cache / "builds" / "aaaaaaaaaaaaaaaa" / "CUSA03173" / "1.spv") == "spv of " + kA,
          "the old build's shaders are parked under its id, unchanged");
    Check(Read(cache / "CUSA03173" / "1.bbs") == "states", "the copy keeps the shader states");
    Write(cache / "CUSA03173" / "2.spv", "found in play by B");
    for (int round = 0; round < 4; ++round) {
        const bool a = round % 2 == 0;
        const std::string& now = a ? kA : kB;
        o = Start(cache, now, lab);
        Check(!o.legacy && o.restored == 1 && o.recompiled == 0 && o.failed == 0 && o.parked == 1,
              "a swap back takes its own folder back without a compile");
        Check(Read(cache / "CUSA03173" / "1.spv") == "spv of " + now, "each build runs its own shaders");
        Check(Read(cache / "CUSA03173" / "1.bbs") == "states", "the states stay with each build");
        Check(fs::exists(cache / "CUSA03173" / "2.spv") == !a, "what a build found in play stays with that build");
        const std::string other = a ? "bbbbbbbbbbbbbbbb" : "aaaaaaaaaaaaaaaa";
        Check(Read(cache / "builds" / other / "CUSA03173" / "1.spv") == "spv of " + (a ? kB : kA),
              "the other build stays parked, whole");
        Check(!fs::exists(cache / "builds" / (a ? "aaaaaaaaaaaaaaaa" : "bbbbbbbbbbbbbbbb")),
              "the running build has no parked copy left");
    }
    Check(lab.runs == 1, "five starts over two builds: one recompile in all");
    Check(Read(cache / "CUSA03173.vkcache") == "driver", "the driver cache stays shared and untouched");
    Check(!fs::exists(cache / "builds" / "builds"), "the parked folder is never parked into itself");
}

void FailedRecompile() {
    const fs::path cache = Fresh();
    Title(cache / "CUSA03173", kB);
    Write(cache / "engine.txt", kB);
    Lab lab;
    lab.fail = true;
    const auto o = Start(cache, kC, lab);
    Check(!o.legacy && o.failed == 1 && o.recompiled == 0, "a recompile that fails is counted");
    Check(!fs::exists(cache / "CUSA03173"), "only the copy is removed");
    Check(Read(cache / "builds" / "bbbbbbbbbbbbbbbb" / "CUSA03173" / "1.spv") == "spv of " + kB &&
              Read(cache / "builds" / "bbbbbbbbbbbbbbbb" / "CUSA03173" / "1.bbs") == "states",
          "the other build's folder stays whole after a failed recompile");
    lab.fail = false;
    const auto back = Start(cache, kB, lab);
    Check(back.restored == 1 && Read(cache / "CUSA03173" / "1.spv") == "spv of " + kB, "and the swap back still finds it");
}

void MoveFails() {
    const fs::path cache = Fresh();
    Title(cache / "CUSA03173", kA);
    Title(cache / "CUSA03173-scene-curve", kA);
    Write(cache / "engine.txt", kA);
    int calls = 0;
    const auto saved = B::g_move;
    B::g_move = [&](const fs::path& from, const fs::path& to) {
        if (++calls == 2) return false;
        return saved(from, to);
    };
    Lab lab;
    const auto o = Start(cache, kB, lab);
    B::g_move = saved;
    Check(o.legacy, "a rename that fails hands the start back to the old path");
    Check(Read(cache / "CUSA03173" / "1.spv") == "spv of " + kA && Read(cache / "CUSA03173-scene-curve" / "1.spv") == "spv of " + kA,
          "the folders already moved are put back");
    Check(lab.runs == 0, "nothing is compiled when parking fails");
}

void RestoreFails() {
    const fs::path cache = Fresh();
    Title(cache / "builds" / "bbbbbbbbbbbbbbbb" / "CUSA03173", kB);
    Write(cache / "builds" / "order.txt", "bbbbbbbbbbbbbbbb\n");
    Title(cache / "CUSA03173", kA);
    Write(cache / "engine.txt", kA);
    int calls = 0;
    const auto saved = B::g_move;
    B::g_move = [&](const fs::path& from, const fs::path& to) {
        if (++calls == 2) return false;
        return saved(from, to);
    };
    Lab lab;
    const auto o = Start(cache, kB, lab, 1);
    B::g_move = saved;
    Check(!o.legacy && o.restored == 0 && o.recompiled == 1, "a folder that cannot be taken back is rebuilt from a copy");
    Check(Read(cache / "builds" / "bbbbbbbbbbbbbbbb" / "CUSA03173" / "1.spv") == "spv of " + kB,
          "the running build's parked folder is never removed by the cap");
}

void StaleParked() {
    const fs::path cache = Fresh();
    Title(cache / "builds" / "aaaaaaaaaaaaaaaa" / "CUSA03173", "an older A");
    Title(cache / "CUSA03173", kA);
    Write(cache / "engine.txt", kA);
    Lab lab;
    const auto o = Start(cache, kB, lab);
    Check(!o.legacy && o.parked == 1, "a stale parked copy of the same build does not stop the park");
    Check(Read(cache / "builds" / "aaaaaaaaaaaaaaaa" / "CUSA03173" / "1.spv") == "spv of " + kA, "the newer copy of that build is kept");
}

void MissingTitle() {
    const fs::path cache = Fresh();
    Title(cache / "builds" / "bbbbbbbbbbbbbbbb" / "CUSA03173", kB);
    Title(cache / "CUSA03173", kA);
    Title(cache / "CUSA03173-scene-curve", kA);
    Write(cache / "engine.txt", kA);
    Lab lab;
    const auto o = Start(cache, kB, lab);
    Check(o.restored == 1 && o.recompiled == 1, "a folder the build never had is copied and recompiled; its own is taken back");
    Check(Read(cache / "CUSA03173" / "1.spv") == "spv of " + kB && Read(cache / "CUSA03173-scene-curve" / "1.spv") == "spv of " + kB,
          "both folders hold the build's own shaders");
}

void Legacy() {
    const fs::path cache = Fresh();
    Title(cache / "CUSA03173", "unknown");
    Lab lab;
    const auto o = Start(cache, kA, lab);
    Check(o.legacy && !fs::exists(cache / "builds") && Read(cache / "CUSA03173" / "1.spv") == "spv of unknown",
          "a cache with no stamp goes the old way, untouched here");
}

void Cap() {
    const fs::path cache = Fresh();
    Title(cache / "CUSA03173", kA);
    Write(cache / "engine.txt", kA);
    Lab lab;
    Start(cache, kB, lab, 2);
    Start(cache, kC, lab, 2);
    const auto o = Start(cache, kD, lab, 2);
    Check(o.pruned == 1, "past the cap the oldest parked build is removed");
    Check(!fs::exists(cache / "builds" / "aaaaaaaaaaaaaaaa"), "the oldest is the one removed");
    Check(fs::exists(cache / "builds" / "bbbbbbbbbbbbbbbb" / "CUSA03173") &&
              fs::exists(cache / "builds" / "cccccccccccccccc" / "CUSA03173"),
          "the newer parked builds stay");
    const auto one = Start(cache, kA, lab, 1);
    Check(fs::exists(cache / "builds" / "dddddddddddddddd" / "CUSA03173"), "the build just parked is never removed by the cap");
    Check(one.pruned == 2, "a cap of one keeps only the build just parked");
    const auto all = Start(cache, kB, lab, 0);
    Check(all.pruned == 0, "a cap of 0 removes nothing");
    const fs::path fresh = Fresh();
    Title(fresh / "CUSA03173", kA);
    Write(fresh / "engine.txt", kA);
    int pruned = 0;
    for (const auto& id : {kB, kC, kD, kA, kB, kC, kD}) pruned += Start(fresh, id, lab).pruned;
    Check(pruned == 0 && B::kDefaultKeep == 0, "by default no build's parked shaders are ever removed");
    Check(fs::exists(fresh / "builds" / "aaaaaaaaaaaaaaaa" / "CUSA03173") && fs::exists(fresh / "builds" / "bbbbbbbbbbbbbbbb" / "CUSA03173") &&
              fs::exists(fresh / "builds" / "cccccccccccccccc" / "CUSA03173"),
          "every other build stays parked by default");
}

int RunSuite() {
    g_failed = 0;
    Alternate();
    FailedRecompile();
    MoveFails();
    RestoreFails();
    StaleParked();
    MissingTitle();
    Legacy();
    Cap();
    return g_failed;
}
}

int main() {
    std::error_code error;
    g_root = fs::current_path(error) / "out" / "test-tmp" / ("gpu-cache-builds-" + std::to_string(LANTERN_TEST_PID));
    if (error || !fs::is_directory(fs::current_path(error) / "out") || !fs::create_directories(g_root, error)) {
        std::printf("FAIL: no scratch folder under out/test-tmp (run from engine)\n");
        return 2;
    }
#ifdef LANTERN_GPU_CACHE_BUILDS_MUTANTS
    g_quiet = true;
    int survivors = 0;
    for (int m = 0; m <= B::kMutants; ++m) {
        B::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("gpu cache builds mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m == 0) continue;
        if (!found) {
            std::printf("gpu cache builds mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("gpu cache builds mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    fs::remove_all(g_root, error);
    if (survivors) return 1;
    std::printf("gpu cache builds mutants: every mutant caught\n");
    return 0;
#else
    const int failed = RunSuite();
    fs::remove_all(g_root, error);
    std::printf(failed ? "gpu cache builds: %d failed\n" : "gpu cache builds: all tests passed\n", failed);
    return failed ? 1 : 0;
#endif
}
