// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/discord_ipc.h"
#include "gpu/shim/engine/discord_rules.h"
#include "gpu/shim/engine/discord_status.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace {
using namespace BbEngine;

constexpr std::uint64_t kPid = 4242;
constexpr const char* kNonce = "00000000-0000-4000-8000-000000000000";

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

std::string ToHex(std::string_view bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    for (const unsigned char c : bytes) {
        out.push_back(digits[c >> 4]);
        out.push_back(digits[c & 15]);
    }
    return out;
}

std::string ReadText(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::string out;
    for (const char c : text)
        if (c != '\r') out.push_back(c);
    return out;
}

struct Case {
    std::string name;
    std::map<std::string, std::string> ini;
    std::optional<DiscordRules::Game> game;
    std::int64_t started = 0;
    std::optional<std::string> activity, payload, frame;
};

struct Golden {
    std::vector<Case> cases;
    std::string clear;
};

Golden Parse(const std::string& text) {
    Golden g;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const std::size_t space = line.find(' ');
        const std::string head = line.substr(0, space), rest = space == std::string::npos ? "" : line.substr(space + 1);
        if (head == "case") g.cases.push_back(Case{rest, {}, std::nullopt, 0, std::nullopt, std::nullopt, std::nullopt});
        else if (head == "set") {
            const std::size_t gap = rest.find(' ');
            g.cases.back().ini[rest.substr(0, gap)] = gap == std::string::npos ? "" : Unhex(rest.substr(gap + 1));
        } else if (head == "game" && rest != "none") {
            std::istringstream fields(rest);
            std::string map;
            DiscordRules::Game game;
            fields >> map >> game.boss >> game.level >> game.echoes >> game.insight;
            game.map = std::uint32_t(std::stoul(map, nullptr, 16));
            g.cases.back().game = game;
        } else if (head == "started") g.cases.back().started = std::stoll(rest);
        else if (head == "activity") g.cases.back().activity = rest;
        else if (head == "payload") g.cases.back().payload = rest;
        else if (head == "frame") g.cases.back().frame = rest;
        else if (head == "clear") g.clear = rest;
    }
    return g;
}

DiscordRules::Settings SettingsOf(const Case& c) {
    return DiscordStatus::SettingsFromIni([&c](const char* key, const char* fallback) {
        const auto it = c.ini.find(key);
        return it == c.ini.end() ? std::string(fallback) : it->second;
    });
}

int CompareGolden(const Golden& g) {
    int compared = 0;
    for (const Case& c : g.cases) {
        const DiscordRules::Settings s = SettingsOf(c);
        const auto look = DiscordRules::LookOf(s, c.game);
        if (!c.activity) {
            if (look) Fail(c.name + ": the launcher shows no status, the engine does");
            ++compared;
            continue;
        }
        if (!look) {
            Fail(c.name + ": the launcher shows a status, the engine none");
            continue;
        }
        const std::string activity = DiscordRules::ActivityJson(*look, c.started);
        if (activity != *c.activity) Fail(c.name + ": activity\n  launcher " + *c.activity + "\n  engine   " + activity);
        const std::string payload = DiscordRules::SetActivity(activity, kPid, kNonce);
        if (payload != *c.payload) Fail(c.name + ": payload\n  launcher " + *c.payload + "\n  engine   " + payload);
        const std::string frame = ToHex(DiscordRules::Frame(DiscordRules::kOpHandshake, DiscordRules::Handshake(look->app_id)));
        if (frame != *c.frame) Fail(c.name + ": handshake frame\n  launcher " + *c.frame + "\n  engine   " + frame);
        ++compared;
    }
    const std::string clear = DiscordRules::SetActivity(std::nullopt, kPid, kNonce);
    if (clear != g.clear) Fail("clear payload\n  launcher " + g.clear + "\n  engine   " + clear);
    return compared;
}

void Unit() {
    using DiscordRules::Ascii;
    if (DiscordRules::Widen("caf\xC3\xA9 \xF0\x9F\x8C\x99") != std::u16string(u"café \U0001F319")) Fail("UTF-8 to UTF-16");
    if (DiscordRules::Widen("\xC3") != u"�") Fail("a cut UTF-8 sequence is one replacement character");
    if (DiscordStatus::GroupSeparator("44") != u"," || DiscordStatus::GroupSeparator("8239") != u" " ||
        DiscordStatus::GroupSeparator("") != u"" || DiscordStatus::GroupSeparator("x") != u",")
        Fail("group separator codes");
    if (DiscordRules::Grouped(-1234567, u",") != u"-1,234,567") Fail("negative grouping");
    if (!DiscordRules::IsLink(u"https://a") || DiscordRules::IsLink(u"https://") || DiscordRules::IsLink(u"https://a b") ||
        DiscordRules::IsLink(u"ftp://a") || !DiscordRules::IsLink(u"https://[::1]:80/x"))
        Fail("link rules");
    unsigned char header[DiscordRules::kFrameHeader] = {1, 0, 0, 0, 0, 0, 0x20, 0};
    std::uint32_t length = 0;
    if (DiscordRules::FrameLength(header, &length)) Fail("a frame over 1 MiB is refused");
}

#ifdef _WIN32
struct FakeDiscord {
    std::string folder = "\\\\.\\pipe\\";
    std::string base;
    std::vector<std::string> frames;
    std::thread thread;
    std::atomic<bool> ready{false};

    explicit FakeDiscord(int wanted) {
        base = "lantern-ingame-test-" + std::to_string(GetCurrentProcessId()) + "-";
        const std::string name = folder + base + "3";
        thread = std::thread([this, name, wanted] {
            HANDLE pipe = CreateNamedPipeA(name.c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 65536, 65536, 0, nullptr);
            ready = true;
            if (pipe == INVALID_HANDLE_VALUE) return;
            if (ConnectNamedPipe(pipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED) {
                for (int i = 0; i < wanted; ++i) {
                    unsigned char header[8];
                    DWORD got = 0;
                    if (!::ReadFile(pipe, header, 8, &got, nullptr) || got != 8) break;
                    std::uint32_t length = 0;
                    std::memcpy(&length, header + 4, 4);
                    std::string body(length, '\0');
                    DWORD at = 0;
                    while (at < length && ::ReadFile(pipe, body.data() + at, length - at, &got, nullptr) && got) at += got;
                    frames.push_back(std::string(reinterpret_cast<char*>(header), 8) + body);
                    const std::string answer = DiscordRules::Frame(1, "{\"evt\":\"READY\"}");
                    WriteFile(pipe, answer.data(), DWORD(answer.size()), &got, nullptr);
                }
            }
            CloseHandle(pipe);
        });
        while (!ready) std::this_thread::yield();
    }
    ~FakeDiscord() {
        if (thread.joinable()) thread.join();
    }
};
#else
struct FakeDiscord {
    std::string folder;
    std::string base = "discord-ipc-";
    std::vector<std::string> frames;
    std::thread thread;
    int listener = -1;

    explicit FakeDiscord(int wanted) {
        folder = (std::filesystem::temp_directory_path() / ("lantern-ingame-test-" + std::to_string(getpid()))).string();
        std::filesystem::create_directories(folder);
        const std::string path = folder + "/" + base + "3";
        std::filesystem::remove(path);
        listener = socket(AF_UNIX, SOCK_STREAM, 0);
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
        if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0 || listen(listener, 1) != 0) return;
        thread = std::thread([this, wanted] {
            const int fd = accept(listener, nullptr, nullptr);
            if (fd < 0) return;
            for (int i = 0; i < wanted; ++i) {
                unsigned char header[8];
                if (recv(fd, header, 8, MSG_WAITALL) != 8) break;
                std::uint32_t length = 0;
                std::memcpy(&length, header + 4, 4);
                std::string body(length, '\0');
                if (length && recv(fd, body.data(), length, MSG_WAITALL) != ssize_t(length)) break;
                frames.push_back(std::string(reinterpret_cast<char*>(header), 8) + body);
                const std::string answer = DiscordRules::Frame(1, "{\"evt\":\"READY\"}");
                if (send(fd, answer.data(), answer.size(), MSG_NOSIGNAL) < 0) break;
            }
            close(fd);
        });
    }
    ~FakeDiscord() {
        if (thread.joinable()) thread.join();
        if (listener >= 0) close(listener);
        std::error_code error;
        std::filesystem::remove_all(folder, error);
    }
};
#endif

[[maybe_unused]] void IpcRun(const Golden& g) {
    const Case* boss = nullptr;
    const Case* start = nullptr;
    const Case* changed = nullptr;
    for (const Case& c : g.cases) {
        if (c.name == "lantern-boss") boss = &c;
        if (c.name == "lantern-no-game") start = &c;
        if (c.name == "lantern-stats-off") changed = &c;
    }
    if (!boss || !start || !changed) {
        Fail("the golden lacks the cases the pipe test sends");
        return;
    }
    FakeDiscord fake(4);
    DiscordStatus::Config config;
    config.places.folders = {fake.folder};
    config.places.base = fake.base;
    config.pid = kPid;
    config.nonce = [] { return std::string(kNonce); };
    config.connected_poll = std::chrono::milliseconds(20);
    config.retry_poll = std::chrono::milliseconds(20);
    DiscordRules::Settings settings = SettingsOf(*start);
    if (!DiscordStatus::Start(settings, start->started, config)) {
        Fail("the Discord job did not start");
        return;
    }
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (DiscordStatus::SentFrames() < 1 && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    DiscordStatus::SetGame(boss->game);
    while (DiscordStatus::SentFrames() < 2 && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    DiscordStatus::SetSettings(SettingsOf(*changed));
    while (DiscordStatus::SentFrames() < 3 && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    DiscordStatus::Stop();
    if (fake.thread.joinable()) fake.thread.join();
    if (fake.frames.size() != 4) {
        Fail("the fake Discord pipe got " + std::to_string(fake.frames.size()) + " frames, not 4");
        return;
    }
    if (ToHex(fake.frames[0]) != *start->frame) Fail("pipe: handshake bytes differ from the launcher's");
    if (fake.frames[1] != DiscordRules::Frame(1, *start->payload)) Fail("pipe: first status differs from the launcher's");
    const std::string boss_payload = DiscordRules::SetActivity(*boss->activity, kPid, kNonce);
    if (fake.frames[2] != DiscordRules::Frame(1, boss_payload) || boss_payload != *boss->payload)
        Fail("pipe: the status after the boss line differs from the launcher's");
    if (fake.frames[3] != DiscordRules::Frame(1, *changed->payload)) Fail("pipe: the status after a setting changed while playing differs from the launcher's");
}
}

int main(int argc, char** argv) {
    const std::filesystem::path golden = argc > 1 && std::strcmp(argv[1], "--mutants") != 0 ? argv[1] : "tests/golden/ingame/discord.golden";
    const Golden g = Parse(ReadText(golden));
    if (g.cases.empty()) {
        std::printf("FAILED: %s has no cases\n", golden.string().c_str());
        return 1;
    }
#ifdef LANTERN_DISCORD_RULES_MUTANTS
    g_quiet = true;
    int survived = 0;
    for (int m = 1; m < int(DiscordRules::Mutant::kCount); ++m) {
        DiscordRules::g_mutant = m;
        g_failures = 0;
        CompareGolden(g);
        Unit();
        if (g_failures == 0) {
            std::printf("FAILED: Discord rules mutant %d survived\n", m);
            ++survived;
        }
    }
    std::printf("ingame-discord mutants: %d of %d caught\n", int(DiscordRules::Mutant::kCount) - 1 - survived, int(DiscordRules::Mutant::kCount) - 1);
    return survived == 0 ? 0 : 1;
#else
    const int compared = CompareGolden(g);
    Unit();
    IpcRun(g);
    if (g_failures) {
        std::printf("ingame-discord: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("ingame-discord: %d launcher cases match byte for byte, pipe test ok (start, game line, setting changed while playing)\n", compared);
    return 0;
#endif
}
