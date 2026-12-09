// SPDX-License-Identifier: GPL-3.0-or-later
#include "crash_summary.h"
#include "crash_summary_tool.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#else
#include <unistd.h>
#endif

namespace BbEngine::CrashSummaryTool {
namespace {
namespace fs = std::filesystem;

#ifdef _WIN32
constexpr const char* kNewline = "\r\n";
#else
constexpr const char* kNewline = "\n";
#endif

fs::path PathOf(const std::string& utf8) {
    return fs::path(std::u8string(utf8.begin(), utf8.end()));
}

bool ReadAll(const fs::path& path, std::string& text, std::string& error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        error = "it could not be opened";
        return false;
    }
    text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    if (in.bad()) {
        error = "it could not be read to the end";
        return false;
    }
    return true;
}

unsigned long ProcessId() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return (unsigned long)getpid();
#endif
}

bool WriteReplace(const fs::path& target, std::string_view text) {
    fs::path temp = target;
    temp += ".tmp-" + std::to_string(ProcessId());
#ifdef _WIN32
    FILE* file = _wfopen(temp.c_str(), L"wb");
#else
    FILE* file = std::fopen(temp.c_str(), "wb");
#endif
    if (!file) return false;
    const bool wrote = std::fwrite(text.data(), 1, text.size(), file) == text.size();
    const bool flushed = std::fflush(file) == 0;
    const bool closed = std::fclose(file) == 0;
    std::error_code error;
    if (!(wrote && flushed && closed)) {
        fs::remove(temp, error);
        return false;
    }
#ifdef _WIN32
    if (!MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fs::remove(temp, error);
        return false;
    }
#else
    fs::rename(temp, target, error);
    if (error) {
        fs::remove(temp, error);
        return false;
    }
#endif
    return true;
}
}

bool ReadContext(std::string_view text, Request& request) {
    CrashSummary::Context& c = request.context;
    bool have_log = false, have_code = false, have_out = false;
    for (const std::string& line : CrashSummary::SplitLines(text)) {
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
        if (key == "log") request.log = value, have_log = true;
        else if (key == "out") request.out = value, have_out = true;
        else if (key == "code") {
            const auto code = CrashSummary::Decimal(value);
            if (!code || *code < INT32_MIN || *code > INT32_MAX) return false;
            request.code = int(*code);
            have_code = true;
        } else if (key == "label") c.label = value;
        else if (key == "engine") c.engine = value;
        else if (key == "pc") c.pc = value;
        else if (key == "ram_gb") c.ram_gb = value;
        else if (key == "windows") c.windows = value;
        else if (key == "upscaler") c.upscaler = value;
        else if (key == "preset") c.preset = value;
        else if (key == "output") c.output = value;
        else if (key == "fps") c.fps = value;
        else if (key == "live_resolution") c.live_resolution = value;
        else if (key == "mods") c.mods = value == "1";
        else if (key == "home") c.home = value;
        else if (key == "language") c.language = value;
        else if (key == "experimental") {
            const std::size_t space = value.rfind(' ');
            if (space == std::string::npos) return false;
            c.experimental.emplace_back(value.substr(0, space), value.substr(space + 1) == "1");
        }
    }
    return have_log && have_code && have_out;
}

int Run(const std::string& context_path) {
    std::string context_text, error;
    Request request;
    if (!ReadAll(PathOf(context_path), context_text, error) || !ReadContext(context_text, request)) {
        std::fputs("Crash summary: the context file is missing or incomplete\n", stdout);
        return 2;
    }
    request.context.newline = kNewline;
    std::string log_text;
    CrashSummary::Lines lines;
    if (ReadAll(PathOf(request.log), log_text, error)) lines = CrashSummary::SplitLines(log_text);
    else lines = {CrashSummary::Say{request.context.language}.T("(the session log could not be read: ") + error + ")"};
    const fs::path out = PathOf(request.out);
    const std::string summary = CrashSummary::Build(request.context, lines, request.code);
    const std::string cause = CrashSummary::Explain(lines, request.code, CrashSummary::Say{request.context.language});
    if (!WriteReplace(out / "crash_summary.txt", summary) || !WriteReplace(out / "crash_cause.txt", cause)) {
        std::fputs("Crash summary: the summary could not be written\n", stdout);
        return 3;
    }
    std::fputs("Crash summary: written\n", stdout);
    return 0;
}
}

extern "C" int bbgpu_crash_summary(int argc, char** argv) {
#ifdef _WIN32
    (void)argc;
    (void)argv;
    int count = 0;
    LPWSTR* wide = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!wide) return 2;
    std::string path;
    if (count >= 3) {
        const int n = WideCharToMultiByte(CP_UTF8, 0, wide[2], -1, nullptr, 0, nullptr, nullptr);
        if (n > 1) {
            path.resize(std::size_t(n - 1));
            WideCharToMultiByte(CP_UTF8, 0, wide[2], -1, path.data(), n, nullptr, nullptr);
        }
    }
    LocalFree(wide);
#else
    const std::string path = argc >= 3 ? argv[2] : "";
#endif
    if (path.empty()) {
        std::fputs("Usage: bb-probe --crash-summary <context file>\n", stdout);
        return 2;
    }
    return BbEngine::CrashSummaryTool::Run(path);
}
