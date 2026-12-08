// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "gpu/shim/inactive_switches.h"

namespace I = Lantern::Inactive;
using Lantern::SwitchId;

namespace {
int g_failed = 0;

void Check(bool ok, const char* what) {
    if (ok) return;
    ++g_failed;
#ifndef LANTERN_INACTIVE_SWITCHES_MUTANTS
    std::printf("FAIL: %s\n", what);
#else
    (void)what;
#endif
}

struct FakeEnv {
    std::vector<std::pair<std::string, std::string>> vars;
    std::vector<std::string> lines;
    std::vector<const char*> pointers;
};

const char* FakeLookup(const char* name, void* context) {
    for (const auto& [n, v] : static_cast<FakeEnv*>(context)->vars) {
        if (n == name) return v.c_str();
    }
    return nullptr;
}

FakeEnv g_env;

const Lantern::Switches& Load(std::vector<std::pair<std::string, std::string>> vars) {
    g_env.vars = std::move(vars);
    g_env.lines.clear();
    g_env.pointers.clear();
    for (const auto& [n, v] : g_env.vars) g_env.lines.push_back(n + "=" + v);
    for (const auto& l : g_env.lines) g_env.pointers.push_back(l.c_str());
    g_env.pointers.push_back(nullptr);
    Lantern::SwitchInput input;
    input.env = FakeLookup;
    input.context = &g_env;
    input.environment = g_env.pointers.data();
    Lantern::ReloadSwitches(input);
    return Lantern::Switches::Get();
}

std::string Line(std::vector<std::pair<std::string, std::string>> vars, I::Facts facts = {}, std::size_t* count = nullptr) {
    const Lantern::Switches& s = Load(std::move(vars));
    static char text[16384];
    return std::string(text, I::Format(text, sizeof text, s, facts, count));
}

bool Has(const std::string& line, std::string_view part) {
    return line.find(part) != std::string::npos;
}

void TestOwnerRun() {
    std::size_t count = 0;
    const std::string line = Line({{"LANTERN_GX_RECORDS", "1"},
                                   {"LANTERN_GX_NATIVE", "1"},
                                   {"LANTERN_GX_FILL_RUNS", "1"},
                                   {"LANTERN_RT_INDEX_VRAM", "1"},
                                   {"LANTERN_RT_BOXES_VRAM", "1"},
                                   {"LANTERN_RT_CUTOUT_CLASSIFY", "1"},
                                   {"LANTERN_LIFTER_CONTAINER", "1"},
                                   {"LANTERN_LOADING_UNPACED", "1"},
                                   {"LANTERN_LOADING_PRESENT_LIMIT", "1"},
                                   {"LANTERN_TEXSET_LIGHT", "1"}},
                                  {}, &count);
    Check(line.rfind(I::kHead, 0) == 0, "the line starts with its head");
    Check(count == 3, "the owner's run lists exactly the three ray tracing switches");
    Check(Has(line, "LANTERN_RT_INDEX_VRAM=1 inactive: ray tracing off at start"), "index VRAM is off with ray tracing");
    Check(Has(line, "LANTERN_RT_BOXES_VRAM=1 inactive: ray tracing off at start"), "boxes VRAM names ray tracing first");
    Check(Has(line, "LANTERN_RT_CUTOUT_CLASSIFY=1 inactive: ray tracing off at start"), "the classifier is off with ray tracing");
    Check(!Has(line, "LANTERN_GX_FILL_RUNS"), "records 1 with GX native feeds the record, so fill runs are active");
    Check(!Has(line, "LANTERN_LIFTER_CONTAINER"), "the container lift is active with the default lifter");
    Check(!Has(line, "LANTERN_LOADING"), "the loading switches are active");
    Check(!Has(line, "LANTERN_TEXSET_LIGHT"), "texture-set hits have no start dependency");
    Check(line.find('\n') == std::string::npos, "a short list stays on one line");
}

void TestFillRuns() {
    std::string line = Line({{"LANTERN_GX_RECORDS", "1"}, {"LANTERN_GX_FILL_RUNS", "1"}});
    Check(Has(line, "LANTERN_GX_FILL_RUNS=1 inactive: needs the record-fed GX path"), "records 1 without GX native leaves fill runs off");
    Check(Has(line, "(now LANTERN_GX_RECORDS=1 LANTERN_GX_NATIVE=0)"), "the reason shows the records and native values");
    line = Line({{"LANTERN_GX_RECORDS", "2"}, {"LANTERN_GX_NATIVE", "1"}, {"LANTERN_GX_FILL_RUNS", "1"}});
    Check(Has(line, "LANTERN_GX_FILL_RUNS=1 inactive"), "records 2 compares and keeps the old fill");
    line = Line({{"LANTERN_GX_RECORDS", "3"}, {"LANTERN_GX_FILL_RUNS", "2"}});
    Check(!Has(line, "LANTERN_GX_FILL_RUNS"), "records 3 runs the fill");
    line = Line({{"LANTERN_GX_RECORDS", "0"}, {"LANTERN_GX_NATIVE", "1"}, {"LANTERN_GX_FILL_RUNS", "1"}});
    Check(Has(line, "LANTERN_GX_FILL_RUNS=1 inactive"), "records 0 has no record to fill from");
}

void TestKeys() {
    std::string line = Line({{"LANTERN_CONST_SKIP", "1"}, {"LANTERN_RING_CONSTANTS", "0"}});
    Check(Has(line, "LANTERN_CONST_SKIP=1 inactive: it serves the ring constants path"), "ring constants off is the first reason");
    Check(Has(line, "(now LANTERN_RING_CONSTANTS=0)"), "the ring constants value is shown");
    line = Line({{"LANTERN_CONST_SKIP", "1"}, {"LANTERN_RING_CONSTANTS", "2"}, {"LANTERN_GX_RECORDS", "3"}});
    Check(Has(line, "LANTERN_CONST_SKIP=1 inactive: it serves"), "ring constants in compare mode do not reuse slots");
    line = Line({{"LANTERN_CONST_SKIP", "1"}});
    Check(Has(line, "LANTERN_CONST_SKIP=1 inactive: needs GX versions"), "no records means no versions");
    line = Line({{"LANTERN_CONST_SKIP", "1"}, {"LANTERN_GX_RECORDS", "2"}});
    Check(!Has(line, "LANTERN_CONST_SKIP"), "records 2 gives versions");
    line = Line({{"LANTERN_CONST_SKIP", "1"}, {"LANTERN_GX_RECORDS", "1"}, {"LANTERN_GX_NATIVE", "1"}});
    Check(!Has(line, "LANTERN_CONST_SKIP"), "records 1 with native gives versions");
    line = Line({{"LANTERN_RANGE_BY_OBJECT", "1"}, {"LANTERN_GX_RECORDS", "3"}, {"LANTERN_GX_BINDS", "0"}});
    Check(Has(line, "LANTERN_RANGE_BY_OBJECT=1 inactive: needs GX versions"), "GX binds 0 captures no keys");
    Check(Has(line, "LANTERN_GX_BINDS=0)"), "the binds value is shown");
    line = Line({{"LANTERN_RANGE_BY_OBJECT", "2"}, {"LANTERN_GX_RECORDS", "3"}});
    Check(!Has(line, "LANTERN_RANGE_BY_OBJECT"), "records 3 with binds on gives keys");
    line = Line({{"LANTERN_RANGE_BY_OBJECT", "1"}, {"LANTERN_GX_RECORDS", "1"}});
    Check(Has(line, "LANTERN_RANGE_BY_OBJECT=1 inactive"), "records 1 alone captures no keys");
    Check(Has(line, "(now LANTERN_GX_RECORDS=1 LANTERN_GX_NATIVE=0 LANTERN_GX_WHOLE=0 LANTERN_GX_BINDS=1)"), "the whole value is shown");
    line = Line({{"LANTERN_RANGE_BY_OBJECT", "1"}, {"LANTERN_GX_RECORDS", "1"}, {"LANTERN_GX_WHOLE", "1"}});
    Check(!Has(line, "LANTERN_RANGE_BY_OBJECT"), "records 1 with GX whole versions the binds");
    line = Line({{"LANTERN_CONST_SKIP", "1"}, {"LANTERN_RING_CONSTANTS", "1"}, {"LANTERN_GX_RECORDS", "1"}, {"LANTERN_GX_WHOLE", "2"}});
    Check(!Has(line, "LANTERN_CONST_SKIP"), "records 1 with GX whole compare versions the binds");
    line = Line({{"LANTERN_RANGE_BY_OBJECT", "1"}, {"LANTERN_GX_RECORDS", "1"}, {"LANTERN_GX_WHOLE", "1"}, {"LANTERN_GX_BINDS", "0"}});
    Check(Has(line, "LANTERN_RANGE_BY_OBJECT=1 inactive: needs GX versions"), "GX whole with binds 0 captures no keys");
    line = Line({{"LANTERN_RANGE_BY_OBJECT", "1"}, {"LANTERN_GX_WHOLE", "1"}});
    Check(Has(line, "LANTERN_RANGE_BY_OBJECT=1 inactive: needs GX versions"), "GX whole without records captures no keys");
}

void TestLifterAndCensus() {
    std::string line = Line({{"LANTERN_LIFTER_CONTAINER", "1"}, {"LANTERN_LIFTER", "0"}});
    Check(Has(line, "LANTERN_LIFTER_CONTAINER=1 inactive: needs LANTERN_LIFTER_CONTAINER spelled exactly 1 and LANTERN_LIFTER spelled exactly 1 or compare"), "lifter off stops the container lift");
    Check(Has(line, "(now LANTERN_LIFTER=0)"), "the lifter value is shown");
    line = Line({{"LANTERN_LIFTER_CONTAINER", "1"}, {"LANTERN_LIFTER", "2"}});
    Check(Has(line, "LANTERN_LIFTER_CONTAINER=1 inactive"), "a literal 2 is not compare to the bridge, so the lifter is off");
    line = Line({{"LANTERN_LIFTER_CONTAINER", "1"}, {"LANTERN_LIFTER", "compare"}});
    Check(!Has(line, "LANTERN_LIFTER_CONTAINER"), "lifter compare keeps the container lift");
    line = Line({{"LANTERN_LIFTER_CONTAINER", "1"}, {"LANTERN_LIFTER", "1"}});
    Check(!Has(line, "LANTERN_LIFTER_CONTAINER"), "lifter 1 keeps the container lift");
    line = Line({{"LANTERN_GX_COMPUTE_LIFT", "1"}});
    Check(Has(line, "LANTERN_GX_COMPUTE_LIFT=1 inactive: needs LANTERN_LIFTER_CONTAINER spelled exactly 1"), "the compute lift needs the container lift");
    Check(Has(line, "(now LANTERN_LIFTER_CONTAINER=0 LANTERN_LIFTER=1)"), "the compute lift shows both lifter switches");
    line = Line({{"LANTERN_GX_COMPUTE_LIFT", "1"}, {"LANTERN_LIFTER_CONTAINER", "1"}});
    Check(!Has(line, "LANTERN_GX_COMPUTE_LIFT"), "the container lift with the default lifter keeps the compute lift");
    line = Line({{"LANTERN_GX_COMPUTE_LIFT", "1"}, {"LANTERN_LIFTER_CONTAINER", "1"}, {"LANTERN_LIFTER", "0"}});
    Check(Has(line, "LANTERN_GX_COMPUTE_LIFT=1 inactive"), "lifter off stops the compute lift");
    line = Line({{"LANTERN_CONTAINER_LEAN_FLAT", "1"}});
    Check(Has(line, "LANTERN_CONTAINER_LEAN_FLAT=1 inactive: needs LANTERN_LIFTER_CONTAINER spelled exactly 1"), "the lean flat table needs the container lift");
    line = Line({{"LANTERN_CONTAINER_LEAN_FLAT", "1"}, {"LANTERN_LIFTER_CONTAINER", "1"}});
    Check(!Has(line, "LANTERN_CONTAINER_LEAN_FLAT"), "the container lift keeps the lean flat table");
    line = Line({{"LANTERN_CONTAINER_LEAN_FLAT", "1"}, {"LANTERN_LIFTER_CONTAINER", "1"}, {"LANTERN_LIFTER", "0"}});
    Check(Has(line, "LANTERN_CONTAINER_LEAN_FLAT=1 inactive"), "lifter off stops the lean flat table");
    line = Line({{"LANTERN_LIFTER_CONTAINER", "01"}});
    Check(Has(line, "LANTERN_LIFTER_CONTAINER=1 inactive"), "the container reads only the exact text 1");
    line = Line({{"LANTERN_DECODE_SKIP", "1"}, {"BB_FRAME_STATS", "1"}});
    Check(Has(line, "LANTERN_DECODE_SKIP=1 inactive: judged only in the draw census"), "frame stats alone runs no census");
    line = Line({{"LANTERN_DECODE_SKIP", "1"}, {"BB_DRAW_DIAG", "1"}});
    Check(Has(line, "LANTERN_DECODE_SKIP=1 inactive"), "draw diag alone runs no census");
    line = Line({{"LANTERN_DECODE_SKIP", "2"}, {"BB_FRAME_STATS", "1"}, {"BB_DRAW_DIAG", "1"}});
    Check(!Has(line, "LANTERN_DECODE_SKIP"), "both run the census");
}

void TestRayTracing() {
    I::Facts on;
    on.ray_tracing = true;
    std::string line = Line({{"LANTERN_RT_INDEX_VRAM", "1"}, {"LANTERN_RT_CUTOUT_CLASSIFY", "1"}, {"LANTERN_RT_SCENE_MB", "512"}}, on);
    Check(Has(line, " none"), "with ray tracing on these switches are active");
    line = Line({{"LANTERN_RT_SCENE_MB", "512"}});
    Check(Has(line, "LANTERN_RT_SCENE_MB=<set> inactive: ray tracing off at start"), "a text switch is listed with its value hidden");
    line = Line({{"LANTERN_RT_CUTOUT_LAMPS", "1"}, {"LANTERN_RT_CUTOUT", "0"}}, on);
    Check(Has(line, "LANTERN_RT_CUTOUT_LAMPS=1 inactive: needs LANTERN_RT_CUTOUT=1 (now LANTERN_RT_CUTOUT=0)"), "cut-out lamps need cut-outs");
    line = Line({{"LANTERN_RT_CUTOUT_LAMPS", "1"}, {"LANTERN_RT_CUTOUT", "0"}});
    Check(Has(line, "LANTERN_RT_CUTOUT_LAMPS=1 inactive: ray tracing off at start"), "the first unmet rule is the one shown");
    Check(!Has(line, "needs LANTERN_RT_CUTOUT=1"), "one reason per switch");
    line = Line({{"LANTERN_RT_BOXES_VRAM", "1"}, {"LANTERN_RT_PERSISTENT_SCENE", "0"}}, on);
    Check(Has(line, "LANTERN_RT_BOXES_VRAM=1 inactive: needs LANTERN_RT_PERSISTENT_SCENE=1"), "boxes need the persistent scene");
    line = Line({{"LANTERN_RT_BOXES_VRAM", "1"}}, on);
    Check(!Has(line, "LANTERN_RT_BOXES_VRAM"), "the persistent scene is on by default");
}

void TestLoading() {
    std::string line = Line({{"LANTERN_LOADING_UNPACED", "1"}, {"LANTERN_LOADING_PACE_MS", "20"}});
    Check(Has(line, "LANTERN_LOADING_UNPACED=1 inactive: LANTERN_LOADING_PACE_MS paces"), "an explicit pace wins over unpaced");
    Check(!Has(line, "LANTERN_LOADING_PACE_MS=20 inactive"), "the pace itself is active");
    line = Line({{"LANTERN_LOADING_UNPACED", "1"}, {"LANTERN_LOADING_PACE_MS", "1000"}});
    Check(Has(line, "LANTERN_LOADING_UNPACED=1 inactive"), "the longest pace still wins");
    I::Facts low;
    low.low_latency = true;
    line = Line({{"LANTERN_LOADING_PRESENT_LIMIT", "1"}}, low);
    Check(Has(line, "LANTERN_LOADING_PRESENT_LIMIT=1 inactive: while low latency is on (on at start)"), "low latency presents every flip");
    line = Line({{"LANTERN_LOADING_PRESENT_LIMIT", "1"}});
    Check(!Has(line, "LANTERN_LOADING_PRESENT_LIMIT"), "low latency off limits loading presents");
}

void TestSetAndOff() {
    std::size_t count = 9;
    std::string line = Line({}, {}, &count);
    Check(line == "Switches inactive this run: none" && count == 0, "nothing set gives none");
    line = Line({{"LANTERN_RT_INDEX_VRAM", "0"}, {"LANTERN_GX_FILL_RUNS", "0"}});
    Check(Has(line, " none"), "a switch set to 0 is off, not inactive");
    line = Line({{"LANTERN_RT_CAMERA_MAP", "1"}});
    Check(Has(line, "LANTERN_RT_CAMERA_MAP=1 inactive"), "a switch set to its default is still listed when inactive");
}

void TestLongList() {
    std::vector<std::pair<std::string, std::string>> vars;
    for (const I::Rule& rule : I::kRules) {
        if (rule.need != I::Need::RayTracing) continue;
        const Lantern::SwitchRow& row = Lantern::Row(rule.sw);
        vars.emplace_back(std::string(row.name), row.kind == Lantern::SwitchKind::Text ? "on" : "1");
    }
    for (int i = 0; i < 3; ++i) {
        for (const char* name : {"LANTERN_GX_FILL_RUNS", "LANTERN_CONST_SKIP", "LANTERN_RANGE_BY_OBJECT"}) vars.emplace_back(name, "1");
    }
    std::size_t count = 0;
    const std::string text = Line(vars, {}, &count);
    Check(count == vars.size() - 6, "every inactive switch is listed once");
    std::size_t lines = 0, start = 0;
    bool fits = true, heads = true;
    while (start <= text.size()) {
        const std::size_t end = text.find('\n', start);
        const std::string_view line(text.data() + start, (end == std::string::npos ? text.size() : end) - start);
        fits &= line.size() <= I::kLineBytes;
        heads &= line.rfind(lines == 0 ? I::kHead : I::kMore, 0) == 0;
        ++lines;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    Check(lines >= 2, "a long list continues on a second line");
    Check(fits, "each line stays under the line limit");
    Check(heads, "continuation lines carry their own head");
}

void TestTable() {
    bool rt_covered = true, rt_first = true, now_valid = true;
    for (std::size_t i = 0; i < Lantern::kSwitchCount; ++i) {
        if (!Lantern::kSwitchRows[i].name.starts_with("LANTERN_RT_")) continue;
        bool independent = false;
        for (SwitchId id : I::kRtIndependent) independent |= id == SwitchId(i);
        if (independent) continue;
        bool first_seen = false, first_is_rt = false;
        for (const I::Rule& rule : I::kRules) {
            if (rule.sw != SwitchId(i)) continue;
            if (!first_seen) first_is_rt = rule.need == I::Need::RayTracing;
            first_seen = true;
        }
        rt_covered &= first_seen;
        rt_first &= first_is_rt;
    }
    for (const I::Rule& rule : I::kRules) {
        for (SwitchId now : rule.now) now_valid &= now == I::kNoSwitch || std::size_t(now) < Lantern::kSwitchCount;
        now_valid &= !rule.reason.empty();
    }
    Check(rt_covered, "every LANTERN_RT_ switch has a ray tracing rule");
    Check(rt_first, "a ray tracing switch's first rule is ray tracing");
    Check(now_valid, "every rule has a reason and real switches to show");
    bool independent_free = true;
    for (SwitchId id : I::kRtIndependent) {
        for (const I::Rule& rule : I::kRules) independent_free &= rule.sw != id;
    }
    Check(independent_free, "a ray tracing switch that does not need ray tracing has no rule");
    std::size_t count = 9;
    const std::string line = Line({{"LANTERN_RT_EXTENSIONS", "1"}}, {}, &count);
    Check(count == 0 && Has(line, " none"), "the ray tracing extensions switch is not listed with ray tracing off");
}

int RunSuite() {
    g_failed = 0;
    TestOwnerRun();
    TestFillRuns();
    TestKeys();
    TestLifterAndCensus();
    TestRayTracing();
    TestLoading();
    TestSetAndOff();
    TestLongList();
    TestTable();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_INACTIVE_SWITCHES_MUTANTS
    static constexpr const char* names[] = {"none",
                                            "records 2 counted as fed",
                                            "GX native ignored",
                                            "GX binds ignored",
                                            "records 2 gives no versions",
                                            "ring constants compare counted as on",
                                            "lifter ignored",
                                            "draw diag ignored",
                                            "ray tracing inverted",
                                            "cut-out ignored",
                                            "persistent scene ignored",
                                            "loading pace ignored",
                                            "low latency inverted",
                                            "a switch set to 0 listed",
                                            "last unmet rule shown",
                                            "GX whole ignored",
                                            "lifter read as a number",
                                            "container spelling ignored"};
    static_assert(std::size(names) == I::kMutants + 1);
    int survivors = 0;
    for (int m = 0; m <= I::kMutants; ++m) {
        I::g_mutant = m;
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("inactive-switches mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("inactive-switches mutants: mutant %d (%s) survived\n", m, names[m]);
            ++survivors;
        } else {
            std::printf("inactive-switches mutants: mutant %d (%s) caught by %d checks\n", m, names[m], found);
        }
    }
    if (survivors) return 1;
    std::printf("inactive-switches mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("inactive-switches: %d failures\n", g_failed);
        return 1;
    }
    std::printf("inactive-switches: all tests passed\n");
    return 0;
#endif
}
