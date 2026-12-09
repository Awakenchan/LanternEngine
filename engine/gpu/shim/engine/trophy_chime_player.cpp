// SPDX-License-Identifier: GPL-3.0-or-later
#include "trophy_chime_player.h"
#include "trophy_chime.h"

#include <SDL3/SDL.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

namespace BbEngine::TrophyChimePlayer {
namespace {
constexpr auto kDrainPoll = std::chrono::milliseconds(100);
constexpr auto kLongestSound = std::chrono::seconds(30);

struct Request {
    int volume;
    std::string file;
};

struct Player {
    std::mutex mutex;
    std::condition_variable_any wake;
    std::deque<Request> requests;
    std::jthread worker;
    bool audio = false;
    bool custom_refused = false;
};

Player* g_player = nullptr;

struct StreamClose {
    void operator()(SDL_AudioStream* s) const noexcept { SDL_DestroyAudioStream(s); }
};
using Stream = std::unique_ptr<SDL_AudioStream, StreamClose>;

struct SdlFree {
    void operator()(Uint8* p) const noexcept { SDL_free(p); }
};

Stream Custom(Player& p, const Request& r) {
    if (r.file.empty()) return nullptr;
    SDL_AudioSpec spec{};
    Uint8* raw = nullptr;
    Uint32 length = 0;
    if (!SDL_LoadWAV(r.file.c_str(), &spec, &raw, &length)) {
        if (!p.custom_refused) {
            p.custom_refused = true;
            std::fputs("Trophies: the prepared trophy sound could not be read; the built-in chime plays\n", stdout);
        }
        return nullptr;
    }
    std::unique_ptr<Uint8, SdlFree> data(raw);
    Stream s(SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr));
    if (!s || !SDL_SetAudioStreamGain(s.get(), float(r.volume) / 100.0f) || !SDL_PutAudioStreamData(s.get(), data.get(), int(length)))
        return nullptr;
    return s;
}

Stream Builtin(const Request& r) {
    const std::vector<std::int16_t> wave = TrophyChime::Wave(double(r.volume) / 100.0);
    const SDL_AudioSpec spec{SDL_AUDIO_S16, 1, TrophyChime::kRate};
    Stream s(SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr));
    if (!s || !SDL_PutAudioStreamData(s.get(), wave.data(), int(wave.size() * sizeof(std::int16_t)))) return nullptr;
    return s;
}

void Play(Player& p, const Request& r, std::stop_token stop) {
    Stream s = Custom(p, r);
    if (!s) s = Builtin(r);
    if (!s || !SDL_FlushAudioStream(s.get()) || !SDL_ResumeAudioStreamDevice(s.get())) return;
    const auto until = std::chrono::steady_clock::now() + kLongestSound;
    std::unique_lock lock{p.mutex};
    while (!stop.stop_requested() && std::chrono::steady_clock::now() < until && SDL_GetAudioStreamQueued(s.get()) > 0)
        p.wake.wait_for(lock, stop, kDrainPoll, [] { return false; });
}

void Loop(std::stop_token stop, Player& p) {
    while (!stop.stop_requested()) {
        Request r;
        {
            std::unique_lock lock{p.mutex};
            if (!p.wake.wait(lock, stop, [&] { return !p.requests.empty(); })) return;
            r = p.requests.front();
            p.requests.clear();
        }
        if (!p.audio) {
            p.audio = SDL_InitSubSystem(SDL_INIT_AUDIO);
            if (!p.audio) {
                std::fputs("Trophies: no sound device for the trophy chime\n", stdout);
                continue;
            }
        }
        Play(p, r, stop);
    }
}
}

void Start() {
    if (g_player) return;
    g_player = new Player;
    g_player->worker = std::jthread([p = g_player](std::stop_token stop) { Loop(stop, *p); });
}

void Play(int volume, const std::string& file) {
    if (!g_player) return;
    {
        std::scoped_lock lock{g_player->mutex};
        g_player->requests.push_back(Request{volume, file});
    }
    g_player->wake.notify_all();
}
}
