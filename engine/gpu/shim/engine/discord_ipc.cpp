// SPDX-License-Identifier: GPL-3.0-or-later
#include "discord_ipc.h"
#include "discord_rules.h"

#include <cstring>
#include <filesystem>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <cstdlib>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace BbEngine::DiscordIpc {
namespace {
#ifdef _WIN32
struct HandleClose {
    void operator()(HANDLE h) const noexcept {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
};
using Handle = std::unique_ptr<std::remove_pointer_t<HANDLE>, HandleClose>;

class PipeConnection final : public Connection {
public:
    PipeConnection(Handle pipe, Handle event) : pipe_(std::move(pipe)), event_(std::move(event)) {}

    bool Write(std::string_view bytes) override {
        while (!bytes.empty()) {
            DWORD done = 0;
            if (!Transfer(false, const_cast<char*>(bytes.data()), DWORD(bytes.size()), &done) || done == 0) return false;
            bytes.remove_prefix(done);
        }
        return true;
    }

    bool ReadExactly(void* out, std::size_t size) override {
        auto* at = static_cast<char*>(out);
        while (size > 0) {
            DWORD done = 0;
            if (!Transfer(true, at, DWORD(size), &done) || done == 0) return false;
            at += done;
            size -= done;
        }
        return true;
    }

private:
    bool Transfer(bool read, char* data, DWORD size, DWORD* done) {
        OVERLAPPED o{};
        o.hEvent = event_.get();
        ResetEvent(o.hEvent);
        const BOOL started = read ? ReadFile(pipe_.get(), data, size, nullptr, &o) : WriteFile(pipe_.get(), data, size, nullptr, &o);
        if (!started && GetLastError() != ERROR_IO_PENDING && GetLastError() != ERROR_MORE_DATA) return false;
        if (WaitForSingleObject(o.hEvent, DWORD(kReadTimeout.count())) != WAIT_OBJECT_0) {
            CancelIoEx(pipe_.get(), &o);
            GetOverlappedResult(pipe_.get(), &o, done, TRUE);
            return false;
        }
        if (!GetOverlappedResult(pipe_.get(), &o, done, FALSE)) return GetLastError() == ERROR_MORE_DATA;
        return true;
    }

    Handle pipe_;
    Handle event_;
};
#else
class SocketConnection final : public Connection {
public:
    explicit SocketConnection(int fd) : fd_(fd) {}
    ~SocketConnection() override { close(fd_); }

    bool Write(std::string_view bytes) override {
        while (!bytes.empty()) {
            const ssize_t n = send(fd_, bytes.data(), bytes.size(), MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            bytes.remove_prefix(std::size_t(n));
        }
        return true;
    }

    bool ReadExactly(void* out, std::size_t size) override {
        auto* at = static_cast<char*>(out);
        while (size > 0) {
            pollfd p{fd_, POLLIN, 0};
            const int ready = poll(&p, 1, int(kReadTimeout.count()));
            if (ready < 0 && errno == EINTR) continue;
            if (ready <= 0) return false;
            const ssize_t n = recv(fd_, at, size, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            at += n;
            size -= std::size_t(n);
        }
        return true;
    }

private:
    int fd_;
};
#endif
}

Places DefaultPlaces() {
    Places places;
#ifdef _WIN32
    places.folders = {"\\\\.\\pipe\\"};
#else
    const char* dir = std::getenv("XDG_RUNTIME_DIR");
    std::string runtime = dir && *dir ? dir : "";
    if (runtime.empty()) {
        const char* tmp = std::getenv("TMPDIR");
        runtime = tmp && *tmp ? tmp : "/tmp";
    }
    const std::filesystem::path root(runtime);
    places.folders = {root.string(), (root / "app" / "com.discordapp.Discord").string(), (root / "snap.discord").string()};
#endif
    return places;
}

std::unique_ptr<Connection> OpenSlot(const std::string& folder, const std::string& base, int slot) {
    const std::string name = base + std::to_string(slot);
#ifdef _WIN32
    const std::string full = folder + name;
    for (int attempt = 0; attempt < 2; ++attempt) {
        Handle pipe(CreateFileA(full.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
        if (pipe.get() != INVALID_HANDLE_VALUE) {
            Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            if (!event) return nullptr;
            return std::make_unique<PipeConnection>(std::move(pipe), std::move(event));
        }
        pipe.release();
        if (GetLastError() != ERROR_PIPE_BUSY || !WaitNamedPipeA(full.c_str(), DWORD(kBusyWait.count()))) return nullptr;
    }
    return nullptr;
#else
    const std::string full = (std::filesystem::path(folder) / name).string();
    struct stat info{};
    if (stat(full.c_str(), &info) != 0 || S_ISDIR(info.st_mode)) return nullptr;
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (full.size() >= sizeof address.sun_path) return nullptr;
    std::memcpy(address.sun_path, full.c_str(), full.size() + 1);
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return nullptr;
    if (connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof address) != 0) {
        close(fd);
        return nullptr;
    }
    return std::make_unique<SocketConnection>(fd);
#endif
}

bool Send(Connection& c, std::uint32_t opcode, std::string_view json) {
    return c.Write(DiscordRules::Frame(opcode, json));
}

bool Receive(Connection& c) {
    unsigned char header[DiscordRules::kFrameHeader];
    if (!c.ReadExactly(header, sizeof header)) return false;
    std::uint32_t length = 0;
    if (!DiscordRules::FrameLength(header, &length)) return false;
    std::vector<char> body(length);
    return length == 0 || c.ReadExactly(body.data(), length);
}

std::unique_ptr<Connection> Connect(const Places& places, std::u16string_view app) {
    const std::string hello = DiscordRules::Handshake(app);
    for (const std::string& folder : places.folders) {
        for (int slot = 0; slot < kSlots; ++slot) {
            std::unique_ptr<Connection> c = OpenSlot(folder, places.base, slot);
            if (!c) continue;
            if (Send(*c, DiscordRules::kOpHandshake, hello) && Receive(*c)) return c;
        }
    }
    return nullptr;
}
}
