// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/trophy_book.h"
#include "gpu/shim/engine/trophy_chime.h"
#include "gpu/shim/engine/trophy_unlocks.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {
using namespace BbEngine;
using Steady = std::chrono::steady_clock;

int g_failures = 0;
bool g_quiet = false;

void Fail(const std::string& what) {
    ++g_failures;
    if (!g_quiet) std::printf("FAILED: %s\n", what.c_str());
}

std::string Unhex(const std::string& hex) {
    std::string out;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) out.push_back(char(std::stoi(hex.substr(i, 2), nullptr, 16)));
    return out;
}

std::string ReadFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string WithoutReturns(std::string text) {
    std::string out;
    for (const char c : text)
        if (c != '\r') out.push_back(c);
    return out;
}

struct Event {
    std::string kind;
    int id = 0;
    std::string role;
    std::string announce;
};

struct Golden {
    std::string initial;
    std::vector<Event> events;
    std::string file;
};

Golden Parse(const std::string& text) {
    Golden g;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const std::size_t space = line.find(' ');
        const std::string head = line.substr(0, space), rest = space == std::string::npos ? "" : line.substr(space + 1);
        if (head == "initial") g.initial = Unhex(rest);
        else if (head == "event") {
            std::istringstream fields(rest);
            Event e;
            fields >> e.kind >> e.id >> e.role;
            g.events.push_back(e);
        } else if (head == "announce") g.events.back().announce = rest;
        else if (head == "file") g.file = Unhex(rest);
    }
    return g;
}

std::string Normalize(const std::string& file, std::size_t kept) {
    std::string out;
    std::size_t start = 0, index = 0;
    while (start <= file.size()) {
        const std::size_t end = file.find('\n', start);
        std::string line = file.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (index >= kept && !line.empty()) {
            const std::size_t a = line.find(' ');
            const std::size_t b = line.find(' ', a + 1);
            line = line.substr(0, a + 1) + "T" + (b == std::string::npos ? "" : line.substr(b));
        }
        out += line;
        if (end == std::string::npos) break;
        out += '\n';
        start = end + 1;
        ++index;
    }
    return out;
}

std::string Drain(Steady::time_point& now) {
    std::string shown;
    for (;;) {
        now += Trophies::kClose + std::chrono::milliseconds(1);
        const auto toast = Trophies::CurrentToast(now);
        if (!toast) break;
        shown += " " + std::to_string(toast->trophy->id);
    }
    return shown;
}

std::filesystem::path TempDir(const char* name) {
#ifdef _WIN32
    const auto pid = GetCurrentProcessId();
#else
    const auto pid = getpid();
#endif
    auto dir = std::filesystem::temp_directory_path() / (std::string(name) + "-" + std::to_string(pid));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

void CompareGolden(const Golden& g) {
    const auto dir = TempDir("lantern-ingame-trophies");
    {
        std::ofstream out(dir / "trophies.log", std::ios::binary);
        out << g.initial;
    }
    int chimes = 0;
    Trophies::Options options;
    if (!Trophies::Start(dir, options, Trophies::Hooks{[] { return std::int64_t(1795089600); }, [&chimes](const Trophies::Options&) { ++chimes; }})) {
        Fail("the trophy job did not start");
        return;
    }
    Steady::time_point now{};
    for (const Event& e : g.events) {
        if (e.kind == "unlock") Trophies::Unlocked(e.id, e.role.c_str());
        else Trophies::EarnedInSave(e.id, e.role.c_str());
        const std::string shown = Drain(now);
        const std::string wanted = e.announce.empty() ? "" : " " + e.announce;
        if (shown != wanted) Fail("after " + e.kind + " " + std::to_string(e.id) + ": the launcher announces [" + wanted + "], the engine [" + shown + "]");
    }
    std::size_t kept = 0;
    for (const char c : g.initial) kept += c == '\n';
    const std::string file = Normalize(WithoutReturns(ReadFile(dir / "trophies.log")), kept);
    if (file != g.file) Fail("trophies.log differs from the launcher's:\n--- launcher\n" + g.file + "--- engine\n" + file);
    const auto book = TrophyBook::Read(ReadFile(dir / "trophies.log"));
    const auto platinum = book.find(TrophyBook::kPlatinumId);
    if (platinum == book.end() || platinum->second != 1795089600) Fail("the platinum carries the time of the last base trophy");
    if (chimes == 0 || std::uint64_t(chimes) != Trophies::ChimesStarted()) Fail("one chime per shown toast");
    Trophies::StopForTest();
    std::filesystem::remove_all(dir);
}

[[maybe_unused]] void ToastTiming() {
    const auto dir = TempDir("lantern-ingame-toast");
    Trophies::Options options;
    options.corner = Trophies::CornerOf("bottom-left");
    if (!Trophies::Start(dir, options, Trophies::Hooks{[] { return std::int64_t(100); }, nullptr})) return Fail("toast job start");
    Trophies::Unlocked(14, "own");
    Trophies::Unlocked(15, "own");
    const Steady::time_point t0{};
    const auto first = Trophies::CurrentToast(t0);
    if (!first || first->trophy->id != 14 || first->opacity != 0.0f || first->slide != -Trophies::kSlideFrom) Fail("a toast starts hidden, left of a left corner");
    const auto shown = Trophies::CurrentToast(t0 + std::chrono::seconds(1));
    if (!shown || shown->opacity != 1.0f || shown->slide != 0.0f || shown->corner != Trophies::Corner::BottomLeft) Fail("a toast is in place after its slide");
    const auto leaving = Trophies::CurrentToast(t0 + Trophies::kHold + Trophies::kFadeOut / 2);
    if (!leaving || leaving->opacity < 0.45f || leaving->opacity > 0.55f) Fail("a toast fades out after 5.5 s");
    const auto next = Trophies::CurrentToast(t0 + Trophies::kClose);
    if (!next || next->trophy->id != 15) Fail("the next toast follows the first");
    Trophies::StopForTest();
    options.notifications = false;
    if (!Trophies::Start(dir, options, Trophies::Hooks{[] { return std::int64_t(100); }, nullptr})) return Fail("toast job restart");
    Trophies::Unlocked(16, "own");
    if (Trophies::ToastPending()) Fail("no toast with trophy notifications off");
    Trophies::StopForTest();
    if (Trophies::CornerOf("top-right") != Trophies::Corner::TopRight || Trophies::CornerOf("x") != Trophies::Corner::TopLeft ||
        Trophies::CornerOf("bottom-right") != Trophies::Corner::BottomRight)
        Fail("toast corners as the launcher reads them");
    std::filesystem::remove_all(dir);
}

[[maybe_unused]] void Chime() {
    const auto wave = TrophyChime::Wave(1.0);
    if (wave.size() != std::size_t(TrophyChime::kRate * TrophyChime::kSeconds)) Fail("chime length");
    int peak = 0;
    for (const auto s : wave) peak = std::max(peak, std::abs(int(s)));
    if (peak < 26000 || peak > 26214) Fail("chime peak at 80% of full scale");
    const auto quiet = TrophyChime::Wave(0.0);
    for (const auto s : quiet)
        if (s != 0) return Fail("a muted chime is silent");
}

void BookUnits() {
    TrophyBook::Book book;
    const auto first = book.Record(14, 10, TrophyBook::Kind::Unlocked, "own");
    if (first.appended.size() != 1 || first.appended[0] != "14 10 unlocked own") Fail("a first unlock is one line");
    if (!book.Record(14, 11, TrophyBook::Kind::Unlocked, "guest").appended.empty()) Fail("a known trophy is not written twice");
    if (!book.Record(15, 12, TrophyBook::Kind::OwnSave, "own").announced.empty()) Fail("a save's trophy is not announced");
    const auto read = TrophyBook::Read("1 5\n1 3\n-2 4\n2147483648 1\n9 x\n3\t 6\n");
    if (read.size() != 3 || read.at(1) != 3 || read.at(-2) != 4 || read.at(3) != 6) Fail("the log reader keeps the earliest time and skips bad lines");
}

[[maybe_unused]] void NamesAndIcons(const std::filesystem::path& folder) {
    const std::string names = WithoutReturns(ReadFile(folder / "trophy-names.golden"));
    std::istringstream in(names);
    std::string line, language;
    int compared = 0;
    while (std::getline(in, line)) {
        const std::size_t space = line.find(' ');
        const std::string head = line.substr(0, space), rest = line.substr(space + 1);
        if (head == "lang") language = rest;
        else if (head == "name") {
            const std::size_t gap = rest.find(' ');
            const int id = std::stoi(rest.substr(0, gap));
            const std::string want = Unhex(rest.substr(gap + 1));
            const auto* trophy = TrophyBook::Find(id);
            if (!trophy || Trophies::NameOf(*trophy, language) != want)
                Fail(language + ": trophy " + std::to_string(id) + " is shown as [" + std::string(trophy ? Trophies::NameOf(*trophy, language) : "") +
                     "], the launcher showed [" + want + "]");
            ++compared;
        } else if (head == "earned") {
            if (Trophies::EarnedLine(language) != Unhex(rest)) Fail(language + ": the earned line differs from the launcher's");
        }
    }
    if (compared != 40 * 14) Fail("trophy names: " + std::to_string(compared) + " compared, not 560");
    const std::string icons = WithoutReturns(ReadFile(folder / "icons.golden"));
    const auto dir = TempDir("lantern-ingame-icons");
    std::istringstream icon_lines(icons);
    const std::vector<std::vector<std::uint32_t>> wanted = {
        {0xff1e140a, 0x803264c8, 0x04030201, 0xdce6f0fa, 0x06070809, 0x00204080},
        {0xff0000ff, 0x6400ff00, 0xffff0000, 0x6400ff00},
        {0xff030201, 0xff060504},
    };
    std::size_t index = 0;
    while (std::getline(icon_lines, line)) {
        if (line.rfind("icon ", 0) != 0) continue;
        const auto file = dir / ("TROP" + std::to_string(index) + ".rgba");
        {
            std::ofstream out(file, std::ios::binary);
            out << Unhex(line.substr(5));
        }
        const auto icon = Trophies::ReadIcon(file);
        if (!icon || index >= wanted.size() || icon->rgba != wanted[index]) Fail("icon " + std::to_string(index) + ": the engine reads other pixels than the launcher wrote");
        ++index;
    }
    if (index != wanted.size()) Fail("icons golden: not three pictures");
    {
        std::ofstream out(dir / "short.rgba", std::ios::binary);
        out << std::string("\x02\x00\x00\x00\x02\x00\x00\x00\x01", 9);
    }
    if (Trophies::ReadIcon(dir / "short.rgba")) Fail("a cut picture file is refused");
    std::filesystem::remove_all(dir);
}

[[maybe_unused]] void LiveOptions() {
    const auto dir = TempDir("lantern-ingame-live");
    Trophies::Options options;
    if (!Trophies::Start(dir, options, Trophies::Hooks{[] { return std::int64_t(5); }, nullptr})) return Fail("live start");
    Trophies::Options next = options;
    next.notifications = false;
    Trophies::SetOptions(next);
    Trophies::Unlocked(20, "own");
    if (Trophies::ToastPending()) Fail("notifications turned off while playing are off for the next unlock");
    next.notifications = true;
    next.language = "de";
    next.corner = Trophies::Corner::BottomRight;
    Trophies::SetOptions(next);
    Trophies::Unlocked(21, "own");
    const auto shown = Trophies::CurrentToast(std::chrono::steady_clock::time_point{});
    if (!shown || shown->corner != Trophies::Corner::BottomRight || shown->name != Trophies::NameOf(*TrophyBook::Find(21), "de"))
        Fail("a corner and language changed while playing apply to the next toast");
    const auto read = Trophies::OptionsFromIni([](const char* key, const char* fallback) -> std::string {
        const std::string k = key;
        if (k == "launcher_language") return "ja";
        if (k == "trophy_icons") return "C:/icons";
        if (k == "trophy_sound_wav") return "C:/s.wav";
        return fallback;
    });
    if (read.language != "ja" || read.icons != "C:/icons" || read.sound_wav != "C:/s.wav") Fail("trophy options from lantern.ini");
    Trophies::StopForTest();
    std::filesystem::remove_all(dir);
}
}

int main(int argc, char** argv) {
    const std::filesystem::path golden = argc > 1 && std::strcmp(argv[1], "--mutants") != 0 ? argv[1] : "tests/golden/ingame/trophies.golden";
    const Golden g = Parse(WithoutReturns(ReadFile(golden)));
    if (g.events.empty()) {
        std::printf("FAILED: %s has no events\n", golden.string().c_str());
        return 1;
    }
#ifdef LANTERN_TROPHY_BOOK_MUTANTS
    g_quiet = true;
    int survived = 0;
    for (int m = 1; m < int(TrophyBook::Mutant::kCount); ++m) {
        TrophyBook::g_mutant = m;
        g_failures = 0;
        CompareGolden(g);
        BookUnits();
        if (g_failures == 0) {
            std::printf("FAILED: trophy book mutant %d survived\n", m);
            ++survived;
        }
    }
    std::printf("ingame-trophies mutants: %d of %d caught\n", int(TrophyBook::Mutant::kCount) - 1 - survived, int(TrophyBook::Mutant::kCount) - 1);
    return survived == 0 ? 0 : 1;
#else
    CompareGolden(g);
    ToastTiming();
    Chime();
    BookUnits();
    NamesAndIcons(golden.parent_path());
    LiveOptions();
    if (g_failures) {
        std::printf("ingame-trophies: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("ingame-trophies: %zu launcher events and trophies.log match, toast, chime, names in 14 languages, pictures and live options ok\n", g.events.size());
    return 0;
#endif
}
