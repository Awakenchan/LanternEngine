// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/crash_summary.h"
#include "gpu/shim/engine/crash_summary_tool.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {
using namespace BbEngine;

constexpr const char* kHome = "C:\\Users\\TestHunter";
constexpr const char* kExperimental[] = {"exp_vram_cleanup", "exp_frame_pacing", "exp_vram_budget", "exp_thread_priority",
                                          "exp_sleep_spin", "exp_async_pipelines", "exp_occlusion", "exp_fast_draws",
                                          "exp_compile_skip", "exp_fast_loading", "exp_hot_pages", "exp_sfx_workaround",
                                          "exp_camera_easing", "exp_sharp_ui"};

int g_failures = 0;
bool g_quiet = false;

void Fail(const std::string& what) {
    ++g_failures;
    if (!g_quiet) std::printf("FAILED: %s\n", what.c_str());
}

std::string ReadFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string WithoutReturns(const std::string& text) {
    std::string out;
    for (const char c : text)
        if (c != '\r') out.push_back(c);
    return out;
}

std::string Replace(std::string text, std::string_view token, std::string_view with) {
    for (std::size_t at = text.find(token); at != std::string::npos; at = text.find(token, at + with.size()))
        text.replace(at, token.size(), with);
    return text;
}

std::string Upper(std::string text) {
    for (char& c : text)
        if (c >= 'a' && c <= 'z') c = char(c - 32);
    return text;
}

CrashSummary::Context TestContext() {
    CrashSummary::Context c;
    c.label = "v0.9.43 beta 2";
    c.engine = "lantern-test";
    c.pc = "Test GPU (8 GB) \xC2\xB7 Test CPU (16 threads) \xC2\xB7 1920 \xC3\x97 1080 at 60 Hz";
    c.ram_gb = "16";
    c.windows = "{WINDOWS}";
    c.upscaler = "dlss";
    c.preset = "quality";
    c.output = "2560x1440";
    c.fps = "custom 75";
    c.live_resolution = "1";
    c.mods = false;
    for (std::size_t i = 0; i < std::size(kExperimental); ++i) c.experimental.emplace_back(kExperimental[i], i % 3 != 0);
    c.home = kHome;
    return c;
}

constexpr const char* kLanguages[] = {"en", "de", "es", "fr", "it", "pl", "pt-BR", "tr", "ru", "uk", "ja", "ko", "zh-CN", "zh-TW"};

std::string Unhex(const std::string& hex) {
    std::string out;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) out.push_back(char(std::stoi(hex.substr(i, 2), nullptr, 16)));
    return out;
}

int CompareGoldens(const std::filesystem::path& logs, const std::filesystem::path& golden) {
    int compared = 0;
    for (const char* language : kLanguages) {
        const std::string table = WithoutReturns(ReadFile(golden / (std::string("crash-") + language + ".golden")));
        if (table.empty()) {
            Fail(std::string("no golden for ") + language);
            continue;
        }
        CrashSummary::Context context = TestContext();
        context.language = language;
        std::size_t at = 0;
        std::string name, want_summary;
        int code = 0;
        while (at < table.size()) {
            const std::size_t end = std::min(table.find('\n', at), table.size());
            const std::string line = table.substr(at, end - at);
            at = end + 1;
            const std::size_t space = line.find(' ');
            const std::string head = line.substr(0, space), rest = line.substr(space + 1);
            if (head == "log") {
                const std::size_t gap = rest.find(' ');
                name = rest.substr(0, gap);
                code = std::stoi(rest.substr(gap + 1));
            } else if (head == "summary") {
                want_summary = Unhex(rest);
            } else if (head == "cause") {
                std::string text = WithoutReturns(ReadFile(logs / (name + "." + std::to_string(code) + ".log")));
                text = Replace(Replace(text, "{HOME_UPPER}", Upper(kHome)), "{HOME}", kHome);
                const CrashSummary::Lines lines = CrashSummary::SplitLines(text);
                const std::string summary = Replace(CrashSummary::Build(context, lines, code), kHome, "{HOME}");
                const std::string cause = Replace(CrashSummary::Explain(lines, code, CrashSummary::Say{language}), kHome, "{HOME}");
                const std::string want_cause = Unhex(rest);
                const std::string where = std::string(language) + " " + name;
                if (summary != want_summary) Fail(where + ": summary differs from the launcher's\n--- launcher\n" + want_summary + "--- engine\n" + summary);
                if (cause != want_cause) Fail(where + ": cause differs\n  launcher " + want_cause + "\n  engine   " + cause);
                ++compared;
            }
        }
    }
    return compared;
}

[[maybe_unused]] void ContextUnits() {
    BbEngine::CrashSummaryTool::Request r;
    if (!BbEngine::CrashSummaryTool::ReadContext("log=a\r\ncode=-1073741819\nout=b\nmods=1\nexperimental=exp_hot_pages 1\nexperimental=exp_x 0\n", r) ||
        r.code != -1073741819 || r.log != "a" || r.out != "b" || !r.context.mods || r.context.experimental.size() != 2 ||
        r.context.experimental[1].second)
        Fail("context file reading");
    if (BbEngine::CrashSummaryTool::ReadContext("log=a\nout=b\n", r)) Fail("a context without the exit code is refused");
    if (BbEngine::CrashSummaryTool::ReadContext("log=a\nout=b\ncode=99999999999\n", r)) Fail("an exit code out of range is refused");
}
}

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "--run") == 0) return BbEngine::CrashSummaryTool::Run(argv[2]);
    const std::filesystem::path logs = "tests/ingame-logs", golden = "tests/golden/ingame";
#ifdef LANTERN_CRASH_SUMMARY_MUTANTS
    (void)argc;
    (void)argv;
    g_quiet = true;
    int survived = 0;
    for (int m = 1; m < int(CrashSummary::Mutant::kCount); ++m) {
        CrashSummary::g_mutant = m;
        g_failures = 0;
        CompareGoldens(logs, golden);
        if (g_failures == 0) {
            std::printf("FAILED: crash summary mutant %d survived\n", m);
            ++survived;
        }
    }
    std::printf("ingame-crash mutants: %d of %d caught\n", int(CrashSummary::Mutant::kCount) - 1 - survived, int(CrashSummary::Mutant::kCount) - 1);
    return survived == 0 ? 0 : 1;
#else
    (void)argv;
    const int compared = CompareGoldens(logs, golden);
    ContextUnits();
    if (compared == 0) Fail("no synthetic session logs found in tests/ingame-logs");
    if (g_failures) {
        std::printf("ingame-crash: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("ingame-crash: %d launcher summaries and causes match byte for byte, in every launcher language\n", compared);
    return 0;
#endif
}
