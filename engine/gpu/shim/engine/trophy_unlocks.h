// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "trophy_book.h"
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace BbEngine::Trophies {
inline constexpr auto kFadeIn = std::chrono::milliseconds(300);
inline constexpr auto kSlide = std::chrono::milliseconds(320);
inline constexpr auto kHold = std::chrono::milliseconds(5500);
inline constexpr auto kFadeOut = std::chrono::milliseconds(380);
inline constexpr auto kClose = std::chrono::milliseconds(5900);
inline constexpr float kSlideFrom = 60.0f;

enum class Corner { TopLeft, TopRight, BottomLeft, BottomRight };

struct Options {
    bool notifications = true;
    bool sound = true;
    int volume = 70;
    std::string sound_file;
    std::string sound_wav;
    std::string icons;
    std::string language = "en";
    Corner corner = Corner::TopRight;
    bool operator==(const Options&) const = default;
};

inline constexpr int kIconSideMax = 1024;
inline constexpr std::size_t kIconHeader = 8;

struct Icon {
    int width = 0;
    int height = 0;
    std::vector<std::uint32_t> rgba;
};

std::shared_ptr<const Icon> ReadIcon(const std::filesystem::path& file);
std::string_view NameOf(const TrophyBook::Trophy& trophy, std::string_view language);
std::string_view EarnedLine(std::string_view language);

Options OptionsFromIni(const std::function<std::string(const char*, const char*)>& value);
Corner CornerOf(std::string_view text);

struct Hooks {
    std::function<std::int64_t()> unix_now;
    std::function<void(const Options&)> chime;
};

[[nodiscard]] bool Start(const std::filesystem::path& user_dir, const Options& options, Hooks hooks);
void Unlocked(int id, const char* role);
void EarnedInSave(int id, const char* role);
void SetOptions(const Options& options);

struct Shown {
    const TrophyBook::Trophy* trophy = nullptr;
    float opacity = 0.0f;
    float slide = 0.0f;
    Corner corner = Corner::TopRight;
    std::shared_ptr<const Icon> icon;
    std::string_view name;
    std::string_view earned;
};

bool ToastPending();
std::optional<Shown> CurrentToast(std::chrono::steady_clock::time_point now);
std::uint64_t ChimesStarted();
void StopForTest();
}
