// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace BbEngine::DiscordIpc {
inline constexpr int kSlots = 10;
inline constexpr auto kReadTimeout = std::chrono::milliseconds(3000);
inline constexpr auto kBusyWait = std::chrono::milliseconds(300);

struct Places {
    std::vector<std::string> folders;
    std::string base = "discord-ipc-";
};

Places DefaultPlaces();

class Connection {
public:
    virtual ~Connection() = default;
    [[nodiscard]] virtual bool Write(std::string_view bytes) = 0;
    [[nodiscard]] virtual bool ReadExactly(void* out, std::size_t size) = 0;
};

std::unique_ptr<Connection> OpenSlot(const std::string& folder, const std::string& base, int slot);

[[nodiscard]] bool Send(Connection& c, std::uint32_t opcode, std::string_view json);
[[nodiscard]] bool Receive(Connection& c);
std::unique_ptr<Connection> Connect(const Places& places, std::u16string_view app);
}
