// SPDX-License-Identifier: GPL-3.0-or-later
#include "discord_status.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <stop_token>
#include <thread>

namespace BbEngine::DiscordStatus {
namespace {
struct Job {
    std::mutex mutex;
    std::condition_variable_any wake;
    DiscordRules::Settings settings;
    std::int64_t started_unix = 0;
    Config config;
    std::optional<std::string> wanted;
    std::u16string app;
    std::optional<DiscordRules::Game> game;
    bool dirty = false;
    bool kick = false;
    std::jthread worker;
    std::atomic<std::uint64_t> sent{0};
};

Job* g_job = nullptr;

void Want(Job& job, const std::optional<DiscordRules::Game>& game) {
    job.game = game;
    const std::optional<DiscordRules::Look> look = DiscordRules::LookOf(job.settings, game);
    job.wanted = look ? std::optional<std::string>(DiscordRules::ActivityJson(*look, job.started_unix)) : std::nullopt;
    if (look) job.app = look->app_id;
    job.dirty = true;
}

std::string Clear(const Config& config) {
    return DiscordRules::SetActivity(std::nullopt, config.pid, config.nonce());
}

void Loop(std::stop_token stop, Job& job) {
    std::unique_ptr<DiscordIpc::Connection> connection;
    std::u16string connected_app;
    while (!stop.stop_requested()) {
        std::optional<std::string> wanted;
        std::u16string app;
        bool dirty = false;
        {
            std::scoped_lock lock{job.mutex};
            wanted = job.wanted;
            app = job.app;
            dirty = job.dirty;
            job.dirty = false;
        }
        if (connection && wanted && app != connected_app) {
            if (DiscordIpc::Send(*connection, DiscordRules::kOpFrame, Clear(job.config))) (void)DiscordIpc::Receive(*connection);
            connection.reset();
        }
        if (!connection && wanted) {
            connection = DiscordIpc::Connect(job.config.places, app);
            connected_app = app;
            dirty = connection != nullptr;
        }
        if (connection && dirty) {
            const std::string payload = DiscordRules::SetActivity(wanted, job.config.pid, job.config.nonce());
            if (DiscordIpc::Send(*connection, DiscordRules::kOpFrame, payload) && DiscordIpc::Receive(*connection)) {
                job.sent.fetch_add(1, std::memory_order_relaxed);
            } else {
                connection.reset();
                std::scoped_lock lock{job.mutex};
                job.dirty = true;
            }
        }
        if (connection && !wanted) connection.reset();
        std::unique_lock lock{job.mutex};
        job.wake.wait_for(lock, stop, connection ? job.config.connected_poll : job.config.retry_poll, [&job] { return job.kick; });
        job.kick = false;
    }
    if (connection) (void)DiscordIpc::Send(*connection, DiscordRules::kOpFrame, Clear(job.config));
}
}

std::u16string GroupSeparator(std::string_view codes) {
    std::u16string out;
    std::size_t at = 0;
    while (at < codes.size()) {
        const std::size_t end = std::min(codes.find(' ', at), codes.size());
        unsigned v = 0;
        bool digits = end > at;
        for (std::size_t i = at; i < end && digits; ++i) {
            digits = codes[i] >= '0' && codes[i] <= '9' && v < 0x10000;
            v = v * 10 + unsigned(codes[i] - '0');
        }
        if (!digits || v > 0xFFFF) return u",";
        out.push_back(char16_t(v));
        at = end + 1;
    }
    return out;
}

DiscordRules::Settings SettingsFromIni(const std::function<std::string(const char*, const char*)>& value) {
    DiscordRules::Settings s;
    const auto text = [&](const char* key, const char* fallback = "") { return DiscordRules::Widen(value(key, fallback)); };
    const auto flag = [&](const char* key, bool fallback) { return value(key, fallback ? "1" : "0") != "0"; };
    s.status = text("discord_status", "off");
    s.app = text("discord_app");
    s.app_id = text("discord_app_id");
    s.app_name = text("discord_app_name");
    s.details = text("discord_details");
    s.state = text("discord_state");
    s.picture = text("discord_picture");
    s.image_url = text("discord_image_url");
    s.image_text = text("discord_image_text");
    s.badge_url = text("discord_badge_url");
    s.badge_text = text("discord_badge_text");
    s.button_label[0] = text("discord_button1_label");
    s.button_url[0] = text("discord_button1_url");
    s.button_label[1] = text("discord_button2_label");
    s.button_url[1] = text("discord_button2_url");
    s.timer = flag("discord_timer", true);
    s.game_place = flag("discord_game_place", true);
    s.game_stats = flag("discord_game_stats", true);
    s.version = text("launcher_label");
    s.group_separator = GroupSeparator(value("launcher_number_group", "44"));
    return s;
}

bool Start(const DiscordRules::Settings& settings, std::int64_t started_unix, Config config) {
    if (g_job) return false;
    g_job = new Job;
    Job& job = *g_job;
    job.settings = settings;
    job.started_unix = started_unix;
    job.config = std::move(config);
    {
        std::scoped_lock lock{job.mutex};
        Want(job, std::nullopt);
    }
    job.worker = std::jthread([&job](std::stop_token stop) { Loop(stop, job); });
    return DiscordRules::LookOf(settings, std::nullopt).has_value();
}

void SetSettings(const DiscordRules::Settings& settings) {
    if (!g_job) return;
    {
        std::scoped_lock lock{g_job->mutex};
        const bool idle = !g_job->wanted;
        g_job->settings = settings;
        Want(*g_job, g_job->game);
        g_job->kick = idle && g_job->wanted.has_value();
    }
    g_job->wake.notify_all();
}

void SetGame(const std::optional<DiscordRules::Game>& game) {
    if (!g_job) return;
    std::scoped_lock lock{g_job->mutex};
    Want(*g_job, game);
}

void Stop() {
    if (!g_job) return;
    g_job->worker.request_stop();
    g_job->wake.notify_all();
    if (g_job->worker.joinable()) g_job->worker.join();
    delete g_job;
    g_job = nullptr;
}

std::uint64_t SentFrames() {
    return g_job ? g_job->sent.load(std::memory_order_relaxed) : 0;
}
}
