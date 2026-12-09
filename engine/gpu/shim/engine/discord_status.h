// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "discord_ipc.h"
#include "discord_rules.h"
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace BbEngine::DiscordStatus {
inline constexpr auto kConnectedPoll = std::chrono::milliseconds(2000);
inline constexpr auto kRetryPoll = std::chrono::milliseconds(20000);

struct Config {
    DiscordIpc::Places places;
    std::uint64_t pid = 0;
    std::function<std::string()> nonce;
    std::chrono::milliseconds connected_poll = kConnectedPoll;
    std::chrono::milliseconds retry_poll = kRetryPoll;
};

std::u16string GroupSeparator(std::string_view codes);
DiscordRules::Settings SettingsFromIni(const std::function<std::string(const char*, const char*)>& value);

[[nodiscard]] bool Start(const DiscordRules::Settings& settings, std::int64_t started_unix, Config config);
void SetGame(const std::optional<DiscordRules::Game>& game);
void SetSettings(const DiscordRules::Settings& settings);
void Stop();
std::uint64_t SentFrames();
}
