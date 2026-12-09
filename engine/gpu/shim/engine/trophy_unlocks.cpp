// SPDX-License-Identifier: GPL-3.0-or-later
#include "trophy_unlocks.h"
#include "launcher_text.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sstream>
#include <system_error>

namespace BbEngine::Trophies {
namespace {
using Steady = std::chrono::steady_clock;

struct Job {
    std::mutex book_mutex;
    TrophyBook::Book book;
    std::filesystem::path log;
    Options options;
    Hooks hooks;
    bool write_failed = false;

    std::mutex toast_mutex;
    std::deque<std::pair<int, std::shared_ptr<const Icon>>> pending;
    std::optional<std::pair<int, std::shared_ptr<const Icon>>> current;
    Steady::time_point shown_at{};
    std::atomic<bool> any{false};
    std::atomic<std::uint64_t> chimes{0};
};

Job* g_job = nullptr;

void Say(const char* format, const char* detail) {
    char line[512];
    const int n = std::snprintf(line, sizeof line, format, detail);
    if (n > 0) std::fputs(line, stdout);
}

enum class LogRead { Read, Absent, Unreadable };

LogRead ReadLog(const std::filesystem::path& path, std::string& text) {
    std::error_code error;
    if (!std::filesystem::exists(path, error)) return error ? LogRead::Unreadable : LogRead::Absent;
    std::ifstream in(path, std::ios::binary);
    if (!in) return LogRead::Unreadable;
    text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return in.bad() ? LogRead::Unreadable : LogRead::Read;
}

bool Append(const std::filesystem::path& path, const std::vector<std::string>& lines) {
    if (lines.empty()) return true;
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    std::string text;
    for (const std::string& line : lines) text += line + "\n";
#ifdef _WIN32
    FILE* file = _wfopen(path.c_str(), L"ab");
#else
    FILE* file = std::fopen(path.c_str(), "ab");
#endif
    if (!file) return false;
    const bool wrote = std::fwrite(text.data(), 1, text.size(), file) == text.size();
    const bool flushed = std::fflush(file) == 0;
    const bool closed = std::fclose(file) == 0;
    return wrote && flushed && closed;
}

char IconName(int id, char (&name)[16]) {
    std::snprintf(name, sizeof name, "TROP%03d.rgba", id);
    return name[0];
}

void Queue(Job& job, const std::vector<int>& ids) {
    if (ids.empty()) return;
    Options options;
    {
        std::scoped_lock lock{job.toast_mutex};
        options = job.options;
    }
    if (!options.notifications) return;
    std::vector<std::pair<int, std::shared_ptr<const Icon>>> shown;
    for (const int id : ids) {
        if (!TrophyBook::Find(id)) continue;
        std::shared_ptr<const Icon> icon;
        char name[16];
        if (!options.icons.empty() && IconName(id, name)) icon = ReadIcon(std::filesystem::path(std::u8string(options.icons.begin(), options.icons.end())) / name);
        shown.emplace_back(id, std::move(icon));
    }
    std::scoped_lock lock{job.toast_mutex};
    for (auto& entry : shown) job.pending.push_back(std::move(entry));
    job.any.store(!job.pending.empty() || job.current, std::memory_order_release);
}

void Record(int id, const char* role, TrophyBook::Kind kind) {
    if (!g_job) return;
    Job& job = *g_job;
    TrophyBook::Outcome outcome;
    {
        std::scoped_lock lock{job.book_mutex};
        std::string text;
        if (ReadLog(job.log, text) == LogRead::Read) (void)job.book.Refresh(text);
        outcome = job.book.Record(id, job.hooks.unix_now(), kind, role ? role : "");
        if (!Append(job.log, outcome.appended) && !job.write_failed) {
            job.write_failed = true;
            Say("Trophies: %s could not be written; unlocks still show this session\n", TrophyBook::kLogName.data());
        }
    }
    Queue(job, outcome.announced);
}

float EaseOut(float p) {
    const float q = 1.0f - p;
    return 1.0f - q * q * q;
}

float Share(Steady::duration part, Steady::duration whole) {
    const float p = std::chrono::duration<float>(part).count() / std::chrono::duration<float>(whole).count();
    return p < 0.0f ? 0.0f : p > 1.0f ? 1.0f : p;
}
}

Corner CornerOf(std::string_view text) {
    const bool right = text.size() >= 5 && text.substr(text.size() - 5) == "right";
    const bool bottom = text.substr(0, 6) == "bottom";
    return bottom ? (right ? Corner::BottomRight : Corner::BottomLeft) : (right ? Corner::TopRight : Corner::TopLeft);
}

Options OptionsFromIni(const std::function<std::string(const char*, const char*)>& value) {
    Options o;
    o.notifications = value("trophy_notifications", "1") != "0";
    o.sound = value("trophy_sound", "1") != "0";
    const std::string volume = value("trophy_volume", "70");
    char* end = nullptr;
    const long parsed = std::strtol(volume.c_str(), &end, 10);
    o.volume = end && *end == 0 && !volume.empty() ? int(parsed < 0 ? 0 : parsed > 100 ? 100 : parsed) : 70;
    o.sound_file = value("trophy_sound_file", "");
    o.sound_wav = value("trophy_sound_wav", "");
    o.icons = value("trophy_icons", "");
    o.language = value("launcher_language", "en");
    o.corner = CornerOf(value("trophy_position", "top-right"));
    return o;
}

bool Start(const std::filesystem::path& user_dir, const Options& options, Hooks hooks) {
    if (g_job) return false;
    g_job = new Job;
    g_job->log = user_dir / TrophyBook::kLogName;
    g_job->options = options;
    g_job->hooks = std::move(hooks);
    std::string text;
    const LogRead read = ReadLog(g_job->log, text);
    if (read == LogRead::Read) (void)g_job->book.Refresh(text);
    else if (read == LogRead::Unreadable) Say("Trophies: %s could not be read; it is read again at the next unlock\n", TrophyBook::kLogName.data());
    return true;
}

void Unlocked(int id, const char* role) {
    Record(id, role, TrophyBook::Kind::Unlocked);
}

void EarnedInSave(int id, const char* role) {
    Record(id, role, TrophyBook::Kind::OwnSave);
}

std::shared_ptr<const Icon> ReadIcon(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return nullptr;
    unsigned char header[kIconHeader];
    if (!in.read(reinterpret_cast<char*>(header), sizeof header)) return nullptr;
    const auto u32 = [&](int at) {
        return std::uint32_t(header[at]) | std::uint32_t(header[at + 1]) << 8 | std::uint32_t(header[at + 2]) << 16 |
               std::uint32_t(header[at + 3]) << 24;
    };
    const std::uint32_t w = u32(0), h = u32(4);
    if (w == 0 || h == 0 || w > kIconSideMax || h > kIconSideMax) return nullptr;
    auto icon = std::make_shared<Icon>();
    icon->width = int(w);
    icon->height = int(h);
    icon->rgba.resize(std::size_t(w) * h);
    if (!in.read(reinterpret_cast<char*>(icon->rgba.data()), std::streamsize(icon->rgba.size() * 4))) return nullptr;
    return icon;
}

std::string_view NameOf(const TrophyBook::Trophy& trophy, std::string_view language) {
    return trophy.id == TrophyBook::kPlatinumId ? trophy.name : LauncherText::T(language, trophy.name);
}

std::string_view EarnedLine(std::string_view language) {
    return LauncherText::T(language, "You have earned a trophy!");
}

void SetOptions(const Options& options) {
    if (!g_job) return;
    std::scoped_lock lock{g_job->toast_mutex};
    g_job->options = options;
}

bool ToastPending() {
    return g_job && g_job->any.load(std::memory_order_acquire);
}

std::optional<Shown> CurrentToast(Steady::time_point now) {
    if (!ToastPending()) return std::nullopt;
    Job& job = *g_job;
    bool chime = false;
    Shown shown;
    {
        std::scoped_lock lock{job.toast_mutex};
        if (job.current && now - job.shown_at >= kClose) job.current.reset();
        if (!job.current && !job.pending.empty()) {
            job.current = job.pending.front();
            job.pending.pop_front();
            job.shown_at = now;
            chime = true;
        }
        job.any.store(job.current.has_value() || !job.pending.empty(), std::memory_order_release);
        if (!job.current) return std::nullopt;
        const Steady::duration t = now - job.shown_at;
        shown.trophy = TrophyBook::Find(job.current->first);
        shown.icon = job.current->second;
        shown.corner = job.options.corner;
        shown.name = NameOf(*shown.trophy, job.options.language);
        shown.earned = EarnedLine(job.options.language);
        shown.opacity = t < kHold ? Share(t, kFadeIn) : 1.0f - Share(t - kHold, kFadeOut);
        const bool right = shown.corner == Corner::TopRight || shown.corner == Corner::BottomRight;
        shown.slide = (right ? kSlideFrom : -kSlideFrom) * (1.0f - EaseOut(Share(t, kSlide)));
    }
    if (chime) {
        job.chimes.fetch_add(1, std::memory_order_relaxed);
        Options options;
        {
            std::scoped_lock lock{job.toast_mutex};
            options = job.options;
        }
        if (options.sound && job.hooks.chime) job.hooks.chime(options);
    }
    return shown;
}

std::uint64_t ChimesStarted() {
    return g_job ? g_job->chimes.load(std::memory_order_relaxed) : 0;
}

void StopForTest() {
    delete g_job;
    g_job = nullptr;
}
}
