// SPDX-License-Identifier: GPL-3.0-or-later
#include "ingame_jobs.h"
#include "discord_status.h"
#include "trophy_chime_player.h"
#include "trophy_unlocks.h"
#include "../bbport_settings.h"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stop_token>
#include <thread>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace BbEngine::InGameJobs {
namespace {
std::uint64_t ProcessId() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return std::uint64_t(getpid());
#endif
}

std::function<std::string()> GuidMaker() {
    auto engine = std::make_shared<std::mt19937_64>(std::random_device{}());
    return [engine] {
        const std::uint64_t a = (*engine)(), b = (*engine)();
        char text[40];
        std::snprintf(text, sizeof text, "%08x-%04x-4%03x-%04x-%012llx", unsigned(a >> 32), unsigned((a >> 16) & 0xFFFF),
                      unsigned(a & 0xFFF), unsigned(0x8000 | ((b >> 48) & 0x3FFF)),
                      static_cast<unsigned long long>(b & 0xFFFFFFFFFFFFull));
        return std::string(text);
    };
}

std::int64_t UnixNow() {
    return std::int64_t(std::time(nullptr));
}

constexpr auto kSettingsPoll = std::chrono::milliseconds(2000);

using Values = std::vector<std::pair<std::string, std::string>>;

std::function<std::string(const char*, const char*)> Reader(const Values& saved) {
    return [&saved](const char* key, const char* fallback) {
        std::string found = fallback;
        for (const auto& [name, v] : saved)
            if (name == key) found = v;
        return found;
    };
}

struct Watch {
    std::jthread thread;
};

Watch* g_watch = nullptr;

void WatchSettings(std::stop_token stop, Values seen, DiscordRules::Settings discord, Trophies::Options trophies) {
    std::mutex mutex;
    std::condition_variable_any wake;
    while (!stop.stop_requested()) {
        {
            std::unique_lock lock{mutex};
            if (wake.wait_for(lock, stop, kSettingsPoll, [] { return false; })) return;
        }
        if (stop.stop_requested()) return;
        Values now = BbSettings::SavedValues();
        if (now == seen) continue;
        seen = std::move(now);
        const auto value = Reader(seen);
        const DiscordRules::Settings next_discord = DiscordStatus::SettingsFromIni(value);
        if (!(next_discord == discord)) {
            discord = next_discord;
            DiscordStatus::SetSettings(discord);
        }
        const Trophies::Options next_trophies = Trophies::OptionsFromIni(value);
        if (!(next_trophies == trophies)) {
            trophies = next_trophies;
            Trophies::SetOptions(trophies);
        }
    }
}
}

void Start(const char* user_dir) {
    Values saved = BbSettings::SavedValues();
    const auto value = Reader(saved);
    const Trophies::Options trophy_options = Trophies::OptionsFromIni(value);
    TrophyChimePlayer::Start();
    const bool trophies = Trophies::Start(std::filesystem::path(user_dir ? user_dir : "user"), trophy_options,
                                          Trophies::Hooks{UnixNow, [](const Trophies::Options& o) { TrophyChimePlayer::Play(o.volume, o.sound_wav); }});
    DiscordStatus::Config config;
    config.places = DiscordIpc::DefaultPlaces();
    config.pid = ProcessId();
    config.nonce = GuidMaker();
    const DiscordRules::Settings discord_settings = DiscordStatus::SettingsFromIni(value);
    const bool discord = DiscordStatus::Start(discord_settings, UnixNow(), std::move(config));
    if (!g_watch) {
        g_watch = new Watch;
        g_watch->thread = std::jthread(WatchSettings, std::move(saved), discord_settings, trophy_options);
    }
    std::printf("%s\n", kJobsLine);
    std::printf("Engine: Discord status %s; trophy notifications %s\n", discord ? "on" : "off",
                !trophies ? "unavailable" : trophy_options.notifications ? "on" : "off");
}
}

extern "C" void bbgpu_trophy_unlocked(int trophy, const char* role) {
    BbEngine::Trophies::Unlocked(trophy, role);
}
