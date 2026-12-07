// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/frame_rate.cpp"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#ifdef _WIN32
#include <malloc.h>
#endif

std::int64_t g_test_realtime_us = 0;
extern "C" std::uint64_t host_realtime_ns(void) {
    return std::uint64_t(g_test_realtime_us) * 1000u;
}

namespace BbEngine {
void host_log(const char* format, ...) {
    va_list args;
    va_start(args, format);
    std::vprintf(format, args);
    va_end(args);
    std::putchar('\n');
}
}

using namespace BbEngine::FrameRate;

namespace {
int failures = 0;
void Check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}

float FloatAt(const std::uint8_t* image, std::uint32_t offset) {
    float f;
    std::memcpy(&f, image + offset, 4);
    return f;
}
std::int32_t IntAt(const std::uint8_t* image, std::uint32_t offset) {
    std::int32_t i;
    std::memcpy(&i, image + offset, 4);
    return i;
}

void SetFloat(std::uint8_t* image, std::uint32_t offset, float f) { std::memcpy(image + offset, &f, 4); }

std::uint8_t* Image(std::size_t size) {
#ifdef _WIN32
    auto* image = static_cast<std::uint8_t*>(_aligned_malloc(size, 0x1000));
#else
    auto* image = static_cast<std::uint8_t*>(std::aligned_alloc(0x1000, size));
#endif
    std::memset(image, 0, size);
    std::memcpy(image + kFrameTimeCave, kFrameTimeCaveCode, sizeof kFrameTimeCaveCode);
    std::memcpy(image + kAiStep, BbEngine::FrameRateRules::kAiStepCode, sizeof BbEngine::FrameRateRules::kAiStepCode);
    for (const Site& s : kSites) {
        if (s.checked) std::memcpy(image + s.offset - 4, s.prefix, 4);
        const std::uint32_t bits = Value(s.kind, 60.0f);
        std::memcpy(image + s.offset, &bits, 4);
    }
    SetFloat(image, kSlopeSites[0].offset, 1.0f);
    SetFloat(image, kSlopeSites[1].offset, 0.65f);
    return image;
}

std::int64_t g_test_deadline = 0;
void TestWait(std::int64_t deadline) { g_test_deadline = deadline; }

const Site* First(SiteKind kind, bool code) {
    for (const Site& s : kSites)
        if (&s != &kSites[0] && s.kind == kind && s.code == code) return &s;
    return nullptr;
}
}

int main() {
    const std::size_t size = 0x5400000;
    Check(std::fabs(BbEngine::FrameRate::HeldRate()) < 1e-6f, "nothing held before install");
    std::uint8_t* blank = static_cast<std::uint8_t*>(std::calloc(size, 1));
    Check(!BbEngine::FrameRate::Install(blank, size), "no frame-rate list: not installed");
    std::free(blank);

    std::uint8_t* image = Image(size);
    const Site* code_step = First(SiteKind::Step, true);
    const Site* data_step = First(SiteKind::Step, false);
    const Site* sixth = First(SiteKind::CountSixth, true);
    const Site* ease = First(SiteKind::EaseDistance, false);
    Check(code_step && data_step && sixth && ease, "the table has code steps, data steps, a count and an ease");
    std::memset(image + kSites[0].offset - 4, 0xcc, kSites[0].checked ? 4 : 0);

#ifdef _WIN32
    _putenv_s("BB_FPS", "120");
    _putenv_s("LANTERN_FRAMERATE_SLOPE_TICK", "1");
#else
    setenv("BB_FPS", "120", 1);
    setenv("LANTERN_FRAMERATE_SLOPE_TICK", "1", 1);
#endif
    Check(BbEngine::FrameRate::Install(image, size), "installed over a 60 FPS list");
    Check(std::fabs(FloatAt(image, code_step->offset) - 1.0f / 120) < 1e-7f, "code step at 1/120");
    Check(std::fabs(FloatAt(image, data_step->offset) - 1.0f / 120) < 1e-7f, "data step at 1/120");
    Check(IntAt(image, sixth->offset) == 20, "a sixth of a second is 20 frames at 120");
    Check(std::fabs(FloatAt(image, ease->offset) - float(1.0 - std::pow(0.9, 0.25))) < 1e-6f, "distance ease for 120");
    if (kSites[0].checked)
        Check(std::fabs(FloatAt(image, kSites[0].offset) - 1.0f / 60) < 1e-7f, "a site whose code differs is left");
    Check(std::fabs(FloatAt(image, kSlopeSites[0].offset) - 0.25f) < 1e-6f, "steep-ground slide gain a quarter until the first tick");
    Check(std::fabs(FloatAt(image, kSlopeSites[1].offset) - float(std::pow(0.65, 0.25))) < 1e-6f,
          "steep-ground slide decay 0.65^(1/4) at 120");

    SetFloat(image, kFrameTime, 1.0f / 120);
    int gains = 0, zeros = 0;
    for (int i = 0; i < 120; ++i) {
        BbEngine::FrameRate::Tick();
        const float gain = FloatAt(image, kSlopeSites[0].offset);
        gains += gain == 1.0f;
        zeros += gain == 0.0f;
    }
    Check(gains == 30 && zeros == 90, "at 120 the slide builds the game's 1.0 on 30 frames a second, 0 between");

    SetFloat(image, kFrameTime, 1.0f / 60);
    BbEngine::FrameRate::Tick();
    Check(std::fabs(FloatAt(image, data_step->offset) - 1.0f / 60) < 1e-7f, "data step follows the frame time at once");
    gains = 0;
    for (int i = 0; i < 60; ++i) {
        BbEngine::FrameRate::Tick();
        gains += FloatAt(image, kSlopeSites[0].offset) == 1.0f;
    }
    Check(gains == 30, "at 60 the slide builds on every second frame");
    Check(std::fabs(FloatAt(image, kSlopeSites[1].offset) - float(std::pow(0.65, 0.5))) < 1e-6f, "slide decay follows it");
    Check(std::fabs(FloatAt(image, code_step->offset) - 1.0f / 120) < 1e-7f, "code step waits for a held rate");
    for (int i = 0; i < 400; ++i) BbEngine::FrameRate::Tick();
    Check(std::fabs(FloatAt(image, code_step->offset) - 1.0f / 60) < 1e-6f, "code step follows a held 60");
    Check(IntAt(image, sixth->offset) == 10, "the count follows a held 60");
    Check(std::fabs(BbEngine::FrameRate::HeldRate() - 60.0f) < 1.0f, "held rate is 60");

    SetFloat(image, kFrameTime, 1.0f / 20);
    for (int i = 0; i < 400; ++i) BbEngine::FrameRate::Tick();
    Check(std::fabs(FloatAt(image, data_step->offset) - 1.0f / 30) < 1e-7f, "no step longer than 1/30");
    Check(FloatAt(image, kSlopeSites[0].offset) == 1.0f && FloatAt(image, kSlopeSites[1].offset) == 0.65f,
          "at 30 the slide is the game's own 1.0 and 0.65");

    SetFloat(image, kFrameTime, 1.0f / 240);
    for (int i = 0; i < 400; ++i) BbEngine::FrameRate::Tick();
    Check(std::fabs(FloatAt(image, code_step->offset) - 1.0f / 120) < 1e-6f, "never past the target");

    std::uint8_t* fresh = static_cast<std::uint8_t*>(std::calloc(size, 1));
    for (const ListWrite& w : kListWrites)
        if (w.list == Ninety || w.list == Sprint) std::memcpy(fresh + w.offset, kListBlob + w.at, w.size);
    g_target = 120.0f;
    g_uncapped = false;
    const ListCounts counts = ApplyLists(fresh, size);
    int entries = 0, repeats = 0;
    for (std::size_t i = 0; i < std::size(kListWrites); ++i) {
        const ListWrite& w = kListWrites[i];
        if (w.list != Ninety && w.list != Sprint) continue;
        ++entries;
        for (std::size_t j = 0; j < i; ++j)
            if ((kListWrites[j].list == Ninety || kListWrites[j].list == Sprint) && kListWrites[j].offset == w.offset) {
                ++repeats;
                break;
            }
    }
    Check(repeats == 1, "the 90 FPS list names one site twice (0x18bc511)");
    Check(counts.written == entries - repeats && counts.already == repeats && counts.kept == 0,
          "a site the list names twice is written once and counted as already in place, as one write after another did");
    bool all = true;
    for (const ListWrite& w : kListWrites)
        if ((w.list == Ninety || w.list == Sprint) && std::memcmp(fresh + w.offset, kListBlob + w.at + w.size, w.size) != 0)
            all = false;
    Check(all, "the engine writes the 90 FPS code and the sprint fix over the game's own bytes");
    Check(std::memcmp(fresh + kFrameTimeCave, kFrameTimeCaveCode, sizeof kFrameTimeCaveCode) == 0,
          "the frame-time code is in place after the engine's writes");
    std::free(fresh);

    std::uint8_t* sixty = static_cast<std::uint8_t*>(std::calloc(size, 1));
    int wall_writes = 0;
    for (const ListWrite& w : kListWrites)
        if (w.list == Sprint) { std::memcpy(sixty + w.offset, kListBlob + w.at, w.size); ++wall_writes; }
    g_target = 60.0f;
    Check(wall_writes > 0 && ApplyWallSpeed(sixty, size) == wall_writes, "the wall check is written at 60 FPS");
    bool wall = true;
    for (const ListWrite& w : kListWrites)
        if (w.list == Sprint && std::memcmp(sixty + w.offset, kListBlob + w.at + w.size, w.size) != 0) wall = false;
    Check(wall, "the wall check divides by the frame time at 60 FPS");
    Check(ApplyWallSpeed(sixty, size) == 0, "the wall check is written once");
    std::free(sixty);

    const std::uint8_t* game_room = GameBytes(kWorldCave, kWorldCaveSize);
    std::uint8_t* world = static_cast<std::uint8_t*>(std::calloc(size, 1));
    Check(game_room != nullptr, "the game's bytes of the world step's spare room are known");
    if (game_room) {
        std::memcpy(world + kWorldCave, game_room, kWorldCaveSize);
        std::memcpy(world + kWorldStep, kWorldStepCode, sizeof kWorldStepCode);
        SetFloat(world, kWorldStep + 3, 1.0f / 120);
        std::memcpy(world + kWorldLockFail, kWorldLockFailCode, sizeof kWorldLockFailCode);
        Check(!ApplyWorldStep(world, size), "no world step without the game's longest step");
        SetFloat(world, kLongestStep, 1.0f / 30);
        Check(ApplyWorldStep(world, size), "the world step is written over the game's code");
        auto rel = [&](std::size_t at) {
            std::int32_t r;
            std::memcpy(&r, world + at, 4);
            return std::size_t(std::int64_t(at) + 4 + r);
        };
        Check(world[kWorldStep] == 0xe9 && rel(kWorldStep + 1) == kWorldCave, "the world step jumps to its room");
        Check(rel(kWorldCave + 3) == kFlipper, "the room reads the flipper");
        Check(world[kWorldCave + 7] == 0xc5 && world[kWorldCave + 11] == 0x64 && world[kWorldCave + 12] == 0x02,
              "the room loads the measured frame time");
        Check(world[kWorldCave + 19] == 0x18, "the room keeps the frame's shortest step");
        Check(rel(kWorldCave + 24) == kLongestStep, "the room keeps the game's longest step");
        Check(world[kWorldCave + 28] == 0xc5 && world[kWorldCave + 32] == 0xb8, "the room stores the world's step");
        Check(world[kWorldCave + 33] == 0xe9 && rel(kWorldCave + 34) == kWorldStepNext, "the room returns after the step");
        Check(std::memcmp(world + kWorldLockFail, kNop6, sizeof kNop6) == 0, "the lock failure no longer reaches the room");
        Check(ApplyWorldStep(world, size), "a written world step is accepted again");
        world[kWorldCave + 40] = 0x90;
        std::memcpy(world + kWorldStep, kWorldStepCode, sizeof kWorldStepCode);
        Check(!ApplyWorldStep(world, size), "a world step room that is not the game's is left");
    }
    std::free(world);

    {
        constexpr std::uint8_t kGameWorldStep[] = {0xc0, 0x00, 0x00, 0x00, 0x00, 0xc7, 0x45, 0xb8,
                                                   0x89, 0x88, 0x08, 0x3d, 0x49, 0x8b, 0x85, 0xc8};
        constexpr std::uint8_t kGameLockFail[] = {0x0f, 0x85, 0xc5, 0x00, 0x00, 0x00};
        constexpr std::uint8_t kGameLongestStep[] = {0x89, 0x88, 0x08, 0x3d};
        g_code.clear();
        g_data.clear();
        std::uint8_t* real = Image(size);
        std::memcpy(real + kWorldStep - 5, kGameWorldStep, sizeof kGameWorldStep);
        std::memcpy(real + kWorldLockFail, kGameLockFail, sizeof kGameLockFail);
        std::memcpy(real + kLongestStep, kGameLongestStep, sizeof kGameLongestStep);
        if (game_room) std::memcpy(real + kWorldCave, game_room, kWorldCaveSize);
        const std::vector<std::uint8_t> jump = WorldJump();
        const std::uint8_t* uncapped_jump = nullptr;
        for (const ListWrite& w : kListWrites)
            if (w.list == Uncapped && w.offset == kWorldStep && w.size == jump.size()) uncapped_jump = kListBlob + w.at + w.size;
        Check(uncapped_jump && std::memcmp(uncapped_jump, jump.data(), jump.size()) == 0,
              "the engine's world step jump is the uncapped list's bytes");
        Check(BbEngine::FrameRate::Install(real, size), "native frame rate installs over the game's 1/30 world step");
        Check(std::memcmp(real + kWorldStep, jump.data(), jump.size()) == 0, "the world step jump stays in place of the step value");
        Check(std::fabs(FloatAt(real, code_step->offset) - 1.0f / 120) < 1e-7f, "with the world step, code steps at 1/120");
        Check(std::fabs(FloatAt(real, data_step->offset) - 1.0f / 120) < 1e-7f, "with the world step, data steps at 1/120");
    }

    {
        const std::size_t timer_size = kFlipper + 8;
        auto* paced = static_cast<std::uint8_t*>(std::calloc(timer_size, 1));
        alignas(8) std::uint8_t timer[0x300] = {};
        const std::uintptr_t timer_at = reinterpret_cast<std::uintptr_t>(timer);
        std::memcpy(paced + kFlipper, &timer_at, sizeof timer_at);
        const float target = 1.0f / 120;
        std::memcpy(timer + kTimerTarget, &target, 4);
        std::uint8_t* saved_image = g_image;
        g_image = paced;
        g_target = 120.0f;
        LanternFrameClock::SetWaiter(TestWait);
        g_last_start = 0;
        const std::int64_t vblank = 8333333;
        const auto stamp = [&] {
            std::int64_t v;
            std::memcpy(&v, timer + kTimerStamp, 8);
            return v;
        };
        g_test_realtime_us = 5000000000;
        PaceFrameStart();
        Check(stamp() == 0, "no flip clock published: the game's stamp is left");
        LanternFrameClock::Publish(LanternFrameClock::SteadyNs() + 1000000, vblank, vblank);
        PaceFrameStart();
        Check(g_last_start != 0 && stamp() == g_test_realtime_us - 8333, "first paced frame: one period");
        bool whole = true, steady = true;
        std::int64_t previous = g_last_start;
        for (int i = 0; i < 50; ++i) {
            g_test_realtime_us += 8333;
            PaceFrameStart();
            const std::int64_t step = g_test_realtime_us - stamp();
            whole = whole && step == 8333;
            if (i >= 20) steady = steady && g_last_start - previous == vblank;
            previous = g_last_start;
        }
        const std::int64_t anchor = [] {
            LanternFrameClock::Grid grid;
            LanternFrameClock::Current(grid);
            return grid.anchor;
        }();
        Check(whole, "every step the game measures is one display period");
        Check(steady, "once settled, frames start one display period apart");
        Check(LanternFrameClock::FloorDiv(g_last_start - anchor, vblank) * vblank == g_last_start - anchor,
              "an early frame settles onto a flip slot");
        Check(g_test_deadline == g_last_start, "the wait is for the frame's own start");
        const float slow = 1.0f / 30;
        std::memcpy(timer + kTimerTarget, &slow, 4);
        std::memset(timer + kTimerStamp, 0, 8);
        PaceFrameStart();
        Check(stamp() == 0 && g_last_start == 0, "a game target other than the frame rate keeps the game's own limiter");
        LanternFrameClock::Clear();
        LanternFrameClock::SetWaiter(nullptr);
        g_image = saved_image;
        std::free(paced);
    }

    {
        const auto release = [](std::uint8_t* image) {
#ifdef _WIN32
            _aligned_free(image);
#else
            std::free(image);
#endif
        };
        const auto uncapped_image = [&](const char* limit) {
#ifdef _WIN32
            _putenv_s("BB_FPS", "uncap");
            _putenv_s("BB_FPS_LIMIT", limit);
#else
            setenv("BB_FPS", "uncap", 1);
            setenv("BB_FPS_LIMIT", limit, 1);
#endif
            g_code.clear();
            g_data.clear();
            std::uint8_t* image = Image(size);
            for (const ListWrite& w : kListWrites)
                if (w.list == Uncapped) std::memcpy(image + w.offset, kListBlob + w.at + w.size, w.size);
            SetFloat(image, kLongestStep, 1.0f / 30);
            return image;
        };
        std::uint8_t* open = uncapped_image("0");
        const std::vector<std::uint8_t> cave = WorldCave(), jump = WorldJump();
        Check(std::memcmp(open + kWorldCave, UncappedListBytes(kWorldCave, kWorldCaveSize), kWorldCaveSize) == 0,
              "the uncapped list's world step room is in place before the install");
        Check(BbEngine::FrameRate::Install(open, size), "native frame rate installs over the uncapped list");
        Check(std::fabs(g_target - 60.0f) < 1e-6f, "uncapped with no display refresh sets its steps for 60, as bbhost");
        Check(std::memcmp(open + kWorldCave, cave.data(), cave.size()) == 0,
              "uncapped: the physics world steps with the characters' frame time, not the list's at most 1/60");
        Check(std::memcmp(open + kWorldStep, jump.data(), jump.size()) == 0, "uncapped: the world step jump stays");
        const auto targets = [&](std::uint8_t* image, float want) {
            int found = 0;
            bool all = true;
            for (const Site& s : kSites) {
                if (s.kind != SiteKind::FrameModeTime) continue;
                ++found;
                all = all && std::fabs(FloatAt(image, s.offset) - want) < 1e-9f;
            }
            return found == 4 && all;
        };
        Check(targets(open, 1.0f / 60), "uncapped with no display refresh paces itself at 60, as bbhost's Display-Limited headless");
        const Site* step = First(SiteKind::Step, false);
        for (const float fps : {30.0f, 45.0f, 60.0f, 144.0f}) {
            const float frame = std::max(1.0f / fps, 1.0f / 60);
            SetFloat(open, kFrameTime, frame);
            BbEngine::FrameRate::Tick();
            Check(std::fabs(FloatAt(open, step->offset) - frame) < 1e-7f,
                  "the data steps take the frame time the held pace gives");
        }
        SetFloat(open, kFrameTime, 0.0f);
        BbEngine::FrameRate::Tick();
        Check(std::fabs(FloatAt(open, step->offset) - 1.0f / 60) < 1e-7f, "a zero frame time changes nothing");
        release(open);

        BbEngine::FrameRate::SetDisplayRefresh(360);
        std::uint8_t* fast = uncapped_image("0");
        Check(BbEngine::FrameRate::Install(fast, size) && std::fabs(g_target - 360.0f) < 1e-6f,
              "uncapped on a 360 Hz display sets its steps for 360");
        Check(targets(fast, 1.0f / 360), "uncapped on a 360 Hz display paces at 360");
        SetFloat(fast, kFrameTime, 1.0f / 360);
        BbEngine::FrameRate::Tick();
        Check(std::fabs(FloatAt(fast, step->offset) - 1.0f / 360) < 1e-7f, "at 360 FPS the data steps take 1/360");
        release(fast);
        BbEngine::FrameRate::SetDisplayRefresh(480);
        std::uint8_t* faster = uncapped_image("0");
        Check(BbEngine::FrameRate::Install(faster, size) && targets(faster, 1.0f / 480), "a 480 Hz display paces at 480");
        release(faster);
        BbEngine::FrameRate::SetDisplayRefresh(0);

        std::uint8_t* custom = uncapped_image("144");
        Check(BbEngine::FrameRate::Install(custom, size), "native frame rate installs with a custom limit");
        Check(std::fabs(g_target - 144.0f) < 1e-6f, "a custom limit sets the steps for it");
        Check(targets(custom, 1.0f / 144), "a custom limit paces at that limit");
        release(custom);

#ifdef _WIN32
        _putenv_s("BB_FPS", "120");
        _putenv_s("BB_FPS_LIMIT", "");
#else
        setenv("BB_FPS", "120", 1);
        unsetenv("BB_FPS_LIMIT");
#endif
        g_code.clear();
        g_data.clear();
        std::uint8_t* fixed = Image(size);
        const std::uint8_t listed[16] = {0xc7, 0x85, 0x7c, 0xff, 0xff, 0xff, 0xcd, 0xcc, 0x4c, 0x3c,
                                         0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
        std::memcpy(fixed + kCharacterStep, listed, sizeof listed);
        for (const FrameTimeSite& site : kFrameTimeSites)
            std::memcpy(fixed + site.offset, site.before.data(), site.before.size());
        fixed[kFrameTimeSites[3].offset] ^= 0xff;
        Check(BbEngine::FrameRate::Install(fixed, size) && targets(fixed, 1.0f / 120), "a fixed rate paces at 1/target");
        Check(std::memcmp(fixed + kCharacterStep, BbEngine::FrameRateRules::kCharacterStepLoad, 16) == 0,
              "at 120 the character step reads the character's frame time, not the 90 list's 0.0125");
        bool loads = true;
        for (std::size_t i = 0; i < 3; ++i)
            loads = loads && std::memcmp(fixed + kFrameTimeSites[i].offset, kFrameTimeSites[i].after.data(),
                                         kFrameTimeSites[i].after.size()) == 0;
        Check(loads, "the lock-on refresh, the clip drive's first path and the wind force read the frame's time");
        Check(fixed[kFrameTimeSites[3].offset] == (kFrameTimeSites[3].before[0] ^ 0xff),
              "a frame-time load whose code is not the game's is left");
        const FrameTimeCounts again = ApplyFrameTimeSites(fixed, size);
        Check(again.written == 0 && again.already == 3 && again.left == 1, "written loads are counted as in place");
        Check(std::memcmp(fixed + kAiStep, BbEngine::FrameRateRules::kAiStepCode, 24) == 0 &&
                  std::fabs(FloatAt(fixed, kAiStep + 24) - 1.0f / 120) < 1e-9f,
              "by default the AI world step keeps the game's code at 1/target");
        release(fixed);

        const std::uint8_t bbhost_ai[] = {0x48, 0x8d, 0x0d, 0x7a, 0x40, 0x4c, 0x03, 0x48, 0x89, 0x8d, 0x40, 0xfe, 0xff, 0xff,
                                          0x8b, 0x0d, 0x35, 0xec, 0x52, 0x03, 0x89, 0x8d, 0x48, 0xfe, 0xff, 0xff, 0x66, 0x90};
        const std::vector<std::uint8_t> ai_code = AiStepCode();
        Check(ai_code.size() == kAiStepSize && std::memcmp(ai_code.data(), bbhost_ai, sizeof bbhost_ai) == 0,
              "the AI step's load is bbhost's bytes at our addresses");
#ifdef _WIN32
        _putenv_s("LANTERN_FRAMERATE_AI_STEP", "1");
#else
        setenv("LANTERN_FRAMERATE_AI_STEP", "1", 1);
#endif
        g_code.clear();
        g_data.clear();
        std::uint8_t* ai = Image(size);
        Check(BbEngine::FrameRate::Install(ai, size), "native frame rate installs with the AI step switch on");
        Check(std::memcmp(ai + kAiStep, ai_code.data(), ai_code.size()) == 0,
              "LANTERN_FRAMERATE_AI_STEP=1 points the AI world step at the frame-time slot");
        Check(ApplyAiStep(ai, size) == AiStepResult::Already, "a written AI step is counted as in place");
        bool kept = true;
        for (const Site* s : g_code) kept = kept && s->offset != kAiStep + 24;
        Check(kept, "the rewritten AI step is not written over as a code step");
        release(ai);
        std::uint8_t* other = Image(size);
        other[kAiStep + 3] ^= 0xff;
        g_code.clear();
        g_data.clear();
        BbEngine::FrameRate::Install(other, size);
        std::uint8_t changed[24];
        std::memcpy(changed, BbEngine::FrameRateRules::kAiStepCode, sizeof changed);
        changed[3] ^= 0xff;
        Check(std::memcmp(other + kAiStep, changed, sizeof changed) == 0, "an AI step whose code is not the game's is left");
        release(other);
#ifdef _WIN32
        _putenv_s("LANTERN_FRAMERATE_AI_STEP", "");
#else
        unsetenv("LANTERN_FRAMERATE_AI_STEP");
#endif
    }

    if (failures) return 1;
    std::puts("frame rate: ok");
    return 0;
}
