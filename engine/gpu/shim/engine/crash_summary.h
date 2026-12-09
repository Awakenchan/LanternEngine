// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "launcher_text.h"
#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace BbEngine::CrashSummary {
#ifdef LANTERN_CRASH_SUMMARY_MUTANTS
enum class Mutant : int { None = 0, FirstFault, CriticalNextKept, TrailRangeOpen, MemoryAlwaysLow, NoFold, CaseSensitiveHas, kCount };
inline int g_mutant = 0;
inline bool Is(Mutant m) { return g_mutant == int(m); }
#define LANTERN_CS_MUTANT(name) (::BbEngine::CrashSummary::Is(::BbEngine::CrashSummary::Mutant::name))
#else
#define LANTERN_CS_MUTANT(name) false
#endif

inline constexpr std::size_t kCauseLines = 120;
inline constexpr std::size_t kFoldLines = 2000;
inline constexpr int kReportLines = 150;
inline constexpr std::uint64_t kTrailFirst = 0x28ce7b0, kTrailEnd = 0x28cf580;
inline constexpr std::int64_t kLowMemoryPercent = 4;
inline constexpr std::int64_t kLowCommitMiB = 1024;
inline constexpr std::uint64_t kCodeMask = 0xFFFFFFFFull;

using Lines = std::vector<std::string>;

struct Context {
    std::string label;
    std::string engine;
    std::string pc;
    std::string ram_gb;
    std::string windows;
    std::string upscaler;
    std::string preset;
    std::string output;
    std::string fps;
    std::string live_resolution;
    bool mods = false;
    std::vector<std::pair<std::string, bool>> experimental;
    std::string home;
    std::string language = "en";
    std::string newline = "\n";
};

inline char Lower(char c) {
    return c >= 'A' && c <= 'Z' ? char(c + 32) : c;
}

inline std::size_t FindIgnoringCase(std::string_view text, std::string_view token, std::size_t from = 0) {
    if (token.empty()) return from <= text.size() ? from : std::string_view::npos;
    for (std::size_t i = from; i + token.size() <= text.size(); ++i) {
        std::size_t k = 0;
        while (k < token.size() && Lower(text[i + k]) == Lower(token[k])) ++k;
        if (k == token.size()) return i;
    }
    return std::string_view::npos;
}

inline bool Contains(std::string_view text, std::string_view token) {
    return text.find(token) != std::string_view::npos;
}

inline bool ContainsIgnoringCase(std::string_view text, std::string_view token) {
    if (LANTERN_CS_MUTANT(CaseSensitiveHas)) return Contains(text, token);
    return FindIgnoringCase(text, token) != std::string_view::npos;
}

inline bool StartsWith(std::string_view text, std::string_view head) {
    return text.substr(0, head.size()) == head;
}

inline bool IsSpace(unsigned char c) {
    return c == ' ' || (c >= '\t' && c <= '\r');
}

inline std::string_view TrimView(std::string_view text) {
    while (!text.empty() && IsSpace((unsigned char)text.front())) text.remove_prefix(1);
    while (!text.empty() && IsSpace((unsigned char)text.back())) text.remove_suffix(1);
    return text;
}

inline Lines SplitLines(std::string_view text) {
    if (StartsWith(text, "\xEF\xBB\xBF")) text.remove_prefix(3);
    Lines lines;
    std::size_t start = 0;
    while (start < text.size()) {
        const std::size_t end = text.find_first_of("\r\n", start);
        if (end == std::string_view::npos) {
            lines.emplace_back(text.substr(start));
            break;
        }
        lines.emplace_back(text.substr(start, end - start));
        start = end + (text[end] == '\r' && end + 1 < text.size() && text[end + 1] == '\n' ? 2 : 1);
    }
    return lines;
}

inline Lines Tail(const Lines& all, std::size_t count) {
    return Lines(all.end() - std::ptrdiff_t(std::min(count, all.size())), all.end());
}

inline bool IsDigit(char c) {
    return c >= '0' && c <= '9';
}

inline bool IsHex(char c) {
    return IsDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

inline std::optional<std::uint64_t> Hex(std::string_view text) {
    if (text.empty() || text.size() > 16) return std::nullopt;
    std::uint64_t v = 0;
    for (const char c : text) {
        if (!IsHex(c)) return std::nullopt;
        v = v * 16 + std::uint64_t(IsDigit(c) ? c - '0' : Lower(c) - 'a' + 10);
    }
    return v;
}

inline std::optional<std::int64_t> Decimal(std::string_view text) {
    bool negative = false;
    if (!text.empty() && text.front() == '-') {
        negative = true;
        text.remove_prefix(1);
    }
    if (text.empty()) return std::nullopt;
    std::uint64_t v = 0;
    for (const char c : text) {
        if (!IsDigit(c)) return std::nullopt;
        if (v > (std::uint64_t(INT64_MAX) + (negative ? 1u : 0u) - std::uint64_t(c - '0')) / 10) return std::nullopt;
        v = v * 10 + std::uint64_t(c - '0');
    }
    return negative ? std::int64_t(0 - v) : std::int64_t(v);
}

inline std::string_view Digits(std::string_view text, std::size_t at) {
    std::size_t end = at;
    while (end < text.size() && IsDigit(text[end])) ++end;
    return text.substr(at, end - at);
}

inline std::optional<std::string_view> ExitCodeText(std::string_view line) {
    constexpr std::string_view head = "bb-probe exited with code ";
    for (std::size_t at = line.find(head); at != std::string_view::npos; at = line.find(head, at + 1)) {
        std::size_t p = at + head.size();
        const bool minus = p < line.size() && line[p] == '-';
        const std::string_view digits = Digits(line, p + (minus ? 1 : 0));
        if (!digits.empty()) return line.substr(p, digits.size() + (minus ? 1 : 0));
    }
    return std::nullopt;
}

struct Fault {
    std::string kind;
    std::string code;
    std::string where;
};

inline std::optional<Fault> FaultOf(std::string_view line) {
    std::string kind;
    if (StartsWith(line, "Host fault 0x")) kind = "Host";
    else if (StartsWith(line, "Guest fault 0x")) kind = "Guest";
    else return std::nullopt;
    std::size_t p = kind.size() + std::string_view(" fault 0x").size();
    if (p + 8 > line.size()) return std::nullopt;
    const std::string_view code = line.substr(p, 8);
    for (const char c : code)
        if (!IsHex(c)) return std::nullopt;
    p += 8;
    if (line.substr(p, 4) != " at ") return std::nullopt;
    p += 4;
    std::size_t end = p;
    while (end < line.size() && line[end] != ',' && !IsSpace((unsigned char)line[end])) ++end;
    if (end == p) return std::nullopt;
    return Fault{kind, std::string(code), std::string(line.substr(p, end - p))};
}

struct Memory {
    std::string game, committed, peak, free, total, commit;
};

inline std::optional<Memory> MemoryOf(std::string_view line) {
    constexpr std::string_view parts[] = {"Memory: game ", " MiB in RAM (", " MiB committed, peak ", " MiB); PC ", " of ",
                                          " MiB free, ", " MiB commit left"};
    std::string values[6];
    std::size_t p = 0;
    for (int i = 0; i < 7; ++i) {
        if (line.substr(p, parts[i].size()) != parts[i]) return std::nullopt;
        p += parts[i].size();
        if (i == 6) break;
        const std::string_view digits = Digits(line, p);
        if (digits.empty()) return std::nullopt;
        values[i] = std::string(digits);
        p += digits.size();
    }
    return Memory{values[0], values[1], values[2], values[3], values[4], values[5]};
}

struct Vram {
    std::string used, budget, evicted;
};

inline std::optional<Vram> VramOf(std::string_view line) {
    if (!StartsWith(line, "VRAM at ")) return std::nullopt;
    const std::size_t colon = line.find(':', 8);
    if (colon == std::string_view::npos || colon == 8) return std::nullopt;
    constexpr std::string_view parts[] = {": ", " of ", " MiB budget in use; ", " MiB of the game's data evicted so far"};
    std::string values[3];
    std::size_t p = colon;
    for (int i = 0; i < 4; ++i) {
        if (line.substr(p, parts[i].size()) != parts[i]) return std::nullopt;
        p += parts[i].size();
        if (i == 3) break;
        const std::string_view digits = Digits(line, p);
        if (digits.empty()) return std::nullopt;
        values[i] = std::string(digits);
        p += digits.size();
    }
    return Vram{values[0], values[1], values[2]};
}

inline std::optional<std::pair<std::string, std::string>> RoomFullOf(std::string_view line) {
    constexpr std::string_view head = "This room is full (";
    for (std::size_t at = line.find(head); at != std::string_view::npos; at = line.find(head, at + 1)) {
        std::size_t p = at + head.size();
        const std::string_view a = Digits(line, p);
        if (a.empty()) continue;
        p += a.size();
        if (line.substr(p, 4) != " of ") continue;
        p += 4;
        const std::string_view b = Digits(line, p);
        if (b.empty()) continue;
        p += b.size();
        if (line.substr(p, 9) != " hunters)") continue;
        return std::make_pair(std::string(a), std::string(b));
    }
    return std::nullopt;
}

inline bool DeviceLost(std::string_view line) {
    return Contains(line, "DEVICE_LOST") || ContainsIgnoringCase(line, "device lost") || Contains(line, "ErrorDeviceLost");
}

inline std::string HexUpper(std::uint64_t value, int width) {
    char text[32];
    std::snprintf(text, sizeof text, "%0*" PRIX64, width, value);
    return text;
}

inline std::int64_t EngineCode(const Lines& tail, int code) {
    std::optional<std::string_view> found;
    for (auto it = tail.rbegin(); it != tail.rend() && !found; ++it) found = ExitCodeText(*it);
    std::int64_t engine = code;
    if (found)
        if (const auto parsed = Decimal(*found)) engine = *parsed;
    return engine < 0 ? std::int64_t(std::uint64_t(engine) & kCodeMask) : engine;
}

inline std::optional<std::string> OptiScalerFrameGeneration(const Lines& all) {
    constexpr std::string_view start = "OptiScaler: its frame generation is on (FGOutput=";
    for (const std::string& line : all) {
        if (!StartsWith(line, start)) continue;
        const std::string_view rest = std::string_view(line).substr(start.size());
        return std::string(rest.substr(0, rest.find(' ')));
    }
    return std::nullopt;
}

inline std::optional<std::string> OptiScalerVersion(const Lines& all) {
    for (const std::string& line : all) {
        const std::size_t at = line.find("OptiScaler v");
        if (at != std::string::npos && Contains(line, " loaded")) {
            const std::string_view rest = std::string_view(line).substr(at + 11);
            return std::string(rest.substr(0, rest.find(' ')));
        }
        if (StartsWith(line, "OptiScaler: ") && Contains(line, " loaded as ")) {
            const std::string_view rest = std::string_view(line).substr(12);
            return StartsWith(rest, "v") ? std::string(rest.substr(0, rest.find(' '))) : std::string();
        }
    }
    return std::nullopt;
}

struct Arg {
    std::string text;
    std::int64_t number = 0;
    bool is_number = false;
};

inline Arg S(std::string text) {
    return Arg{std::move(text), 0, false};
}

inline Arg N(std::int64_t number) {
    return Arg{std::to_string(number), number, true};
}

inline std::string FormatArg(const Arg& a, std::string_view spec) {
    if (!a.is_number || spec.empty()) return a.text;
    if (spec.front() == 'X' || spec.front() == 'x') {
        int width = 0;
        for (const char c : spec.substr(1))
            if (IsDigit(c)) width = width * 10 + (c - '0');
        std::string hex = HexUpper(std::uint64_t(a.number), width);
        if (spec.front() == 'x')
            for (char& c : hex) c = Lower(c);
        return hex;
    }
    return a.text;
}

inline std::string Format(std::string_view format, std::initializer_list<Arg> list) {
    const std::vector<Arg> args(list);
    std::string out;
    for (std::size_t i = 0; i < format.size(); ++i) {
        const char c = format[i];
        if (c == '}' && i + 1 < format.size() && format[i + 1] == '}') {
            out.push_back('}');
            ++i;
            continue;
        }
        if (c != '{') {
            out.push_back(c);
            continue;
        }
        if (i + 1 < format.size() && format[i + 1] == '{') {
            out.push_back('{');
            ++i;
            continue;
        }
        const std::size_t close = format.find('}', i);
        if (close == std::string_view::npos) {
            out.append(format.substr(i));
            break;
        }
        const std::string_view inside = format.substr(i + 1, close - i - 1);
        const std::size_t colon = inside.find(':');
        std::string_view head = inside.substr(0, colon);
        const std::string_view spec = colon == std::string_view::npos ? std::string_view() : inside.substr(colon + 1);
        int align = 0;
        if (const std::size_t comma = head.find(','); comma != std::string_view::npos) {
            const auto a = Decimal(TrimView(head.substr(comma + 1)));
            align = a ? int(*a) : 0;
            head = head.substr(0, comma);
        }
        const auto index = Decimal(TrimView(head));
        std::string value = index && *index >= 0 && std::size_t(*index) < args.size() ? FormatArg(args[std::size_t(*index)], spec) : std::string();
        const std::size_t width = std::size_t(align < 0 ? -align : align);
        if (value.size() < width) value = align < 0 ? value + std::string(width - value.size(), ' ') : std::string(width - value.size(), ' ') + value;
        out += value;
        i = close;
    }
    return out;
}

struct Say {
    std::string language = "en";
    std::string T(std::string_view english) const { return std::string(LauncherText::T(language, english)); }
    std::string F(std::string_view key, std::initializer_list<Arg> args) const { return Format(LauncherText::T(language, key), args); }
};

inline std::string VramFigures(const Say& say, const Lines& all) {
    for (auto it = all.rbegin(); it != all.rend(); ++it) {
        if (const auto v = VramOf(*it))
            return " " + say.F("VRAM then: {0} of {1} MiB budget in use, {2} MiB of the game's data evicted so far.",
                               {S(v->used), S(v->budget), S(v->evicted)});
    }
    return "";
}

inline bool SmallVram(const Lines& all) {
    for (const std::string& line : all)
        if (StartsWith(line, "GPU: warning, ") && Contains(line, " MiB of VRAM is under the 3 GB")) return true;
    return false;
}

inline std::string CodeName(const Say& say, std::uint32_t code) {
    switch (code) {
    case 0xC0000005: return say.T("bad memory access");
    case 0xC000001D: return say.T("illegal instruction");
    case 0xC0000094: return say.T("division by zero");
    default: return "0x" + HexUpper(code, 8);
    }
}

inline std::optional<std::string> CriticalCause(const Say& say, const Lines& tail) {
    for (std::size_t i = tail.size(); i-- > 0;) {
        const std::size_t at = tail[i].find("<Critical>");
        if (at == std::string::npos) continue;
        std::string message(TrimView(std::string_view(tail[i]).substr(at + 10)));
        const std::string next(i + 1 < tail.size() ? TrimView(tail[i + 1]) : std::string_view());
        if (!next.empty() && (LANTERN_CS_MUTANT(CriticalNextKept) || (!StartsWith(next, "STOP:") && !Contains(next, "exited with code"))))
            message += " (" + next + ")";
        return say.T("The engine stopped on an internal check: ") + message;
    }
    return std::nullopt;
}

inline std::optional<std::string> FaultCause(const Say& say, const Lines& tail) {
    std::optional<Fault> fault;
    if (LANTERN_CS_MUTANT(FirstFault)) {
        for (const std::string& line : tail)
            if ((fault = FaultOf(line))) break;
    } else {
        for (auto it = tail.rbegin(); it != tail.rend() && !fault; ++it) fault = FaultOf(*it);
    }
    if (!fault) return std::nullopt;
    if (fault->kind == "Guest" && StartsWith(fault->where, "guest+0x")) {
        const auto at = Hex(std::string_view(fault->where).substr(8));
        if (at && *at >= kTrailFirst && (LANTERN_CS_MUTANT(TrailRangeOpen) ? *at <= kTrailEnd : *at < kTrailEnd))
            return "The game crashed drawing an effect trail (" + fault->where +
                   "), a known crash on newer Intel CPUs. Turn on Graphics \xE2\x80\xBA Experimental \xE2\x80\xBA Effect trail "
                   "crash fix: it stops this crash, and that kind of effect trail is no longer drawn.";
    }
    if (fault->kind == "Guest") return say.F("The game's own code crashed ({0}), usually a rare timing race in the game.", {S(fault->where)});
    return say.F("The engine crashed in {0} ({1}).", {S(fault->where), S(CodeName(say, std::uint32_t(*Hex(fault->code))))});
}

inline std::string CodeCause(const Say& say, std::int64_t code) {
    switch (code) {
    case 23: return say.T("The engine stopped itself on an error (exit code 23); the report has the details.");
    case 24: return say.T("The graphics card stopped answering for a minute, so the engine ended the game (exit code 24).");
    case 0xC0000005: return say.T("The engine crashed on a bad memory access (0xC0000005).");
    case 0xC0000409: return say.T("The engine stopped on a failed safety check (0xC0000409).");
    case 0xC00000FD: return say.T("The engine ran out of stack (0xC00000FD).");
    default: break;
    }
    if (code > 0xFFFF) return say.F("The game closed unexpectedly (0x{0:X8}).", {N(code)});
    return say.F("The game closed unexpectedly (exit code {0}).", {N(code)});
}

inline std::string Cause(const Say& say, const Lines& tail, const Lines& all, std::int64_t code) {
    const auto has = [&](std::string_view text) {
        return std::any_of(tail.begin(), tail.end(), [&](const std::string& l) { return ContainsIgnoringCase(l, text); });
    };
    for (auto it = tail.rbegin(); it != tail.rend(); ++it)
        if (auto full = RoomFullOf(*it)) return say.F("This room is full ({0} of {1} hunters)", {S(full->first), S(full->second)});
    if (has("creating the memory pool section") || has("mapping the memory pool"))
        return say.T("Windows could not give the game its memory at start (about 10 GB for a scene above 1080p, else 6 GB, ") +
               say.T("RAM plus page file). A game left running in the background holds it: end bb-probe.exe in Task Manager ") +
               say.T("(Details) or restart the PC. Otherwise set the page file to System managed size (Windows Settings \xE2\x80\xBA System \xE2\x80\xBA About \xE2\x80\xBA ") +
               say.T("Advanced system settings \xE2\x80\xBA Performance Settings \xE2\x80\xBA Advanced \xE2\x80\xBA Virtual memory \xE2\x80\xBA Change), close other ") +
               say.T("programs, or turn Live resolution On (Display) or choose a lower upscaler preset: a scene up to 1080p needs about 4 GB less.");
    if (has("gxshader.shaderbnd.dcx) -> not found") || has("systex.tpf.dcx) -> not found"))
        return say.T("The game's own files are missing (dvdroot_ps4\\shader, dvdroot_ps4\\other): the game folder is incomplete. ") +
               say.T("Turn Mods off and start again; if it still crashes, dump or extract the game again (base game plus the 1.09 update).");
    if (has("FileTransferTask.cpp"))
        return say.T("The game could not load one of its files and stopped itself (FileTransferTask). A damaged or incomplete game ") +
               say.T("folder does this: dump or extract the game again (base game plus the 1.09 update), keep it out of OneDrive, and ") +
               say.T("turn Mods off to rule them out. A \"Runtime: reading ... failed\" line in the log names the file.");
    if (has("Out of order flip IRQ"))
        return say.T("A frame reached the screen out of order (a timing race in the engine; Precise frame pacing makes it likelier).");
    if (has("the game's memory pool is full"))
        return say.T("The game ran out of its memory pool: a patch from Mods \xE2\x86\x92 Third-party patches enlarges the game's memory ") +
               say.T("(a resolution patch above 1080p, for example). Turn it off and choose the resolution in Display \xE2\x86\x92 Output resolution instead.");
    if (has("ErrorOutOfDeviceMemory") || has("ErrorOutOfHostMemory"))
        return say.T("The graphics card ran out of video memory. A lower output resolution or upscaler preset (Graphics), ") +
               say.T("fewer texture or model mods, and closing other programs (browsers, recorders) leave it more room; ") +
               say.T("keep \"Use more VRAM for textures\" off on cards with 4-6 GB.") + " " +
               say.T("To lower: the render resolution (Display \xE2\x86\x92 Output resolution, and the upscaler preset), textures (\"Use more VRAM for textures\" off, no texture mods) and the game's heaps (no resolution or heap patches in Mods \xE2\x86\x92 Third-party patches).") +
               (SmallVram(all) ? " " + say.T("This card has under 3 GB of VRAM, less than the game needs in busy scenes even at 1280 \xC3\x97 720.") : std::string()) +
               VramFigures(say, all);
    if (std::any_of(tail.begin(), tail.end(), [](const std::string& l) { return DeviceLost(l); }))
        return say.T("The graphics driver stopped responding: the GPU hung or lost the game's memory.") + VramFigures(say, all);
    if (auto critical = CriticalCause(say, tail)) return *critical;
    if (auto fault = FaultCause(say, tail)) return *fault;
    for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
        if (StartsWith(*it, "Online configuration:") || StartsWith(*it, "bb-start:") || StartsWith(*it, "prepare failed:"))
            return say.T("The game did not start: ") + std::string(TrimView(std::string_view(*it).substr(it->find(':') + 1)));
    }
    return CodeCause(say, code);
}

inline std::optional<std::string> LowMemory(const Say& say, const Lines& tail) {
    for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
        if (!StartsWith(*it, "Memory: game ")) continue;
        const auto m = MemoryOf(*it);
        if (!m) return std::nullopt;
        const std::int64_t free = Decimal(m->free).value_or(0), total = Decimal(m->total).value_or(0),
                           commit = Decimal(m->commit).value_or(0);
        if (free * 100 >= total * kLowMemoryPercent && commit >= kLowCommitMiB && !LANTERN_CS_MUTANT(MemoryAlwaysLow)) return std::nullopt;
        std::string text = say.F("Windows was nearly out of memory ({0} MiB of {1} MiB free, {2} MiB commit left): closing other programs or a larger page file helps.",
                                 {N(free), N(total), N(commit)});
        if (commit < kLowCommitMiB)
            text += " " + say.T("Let Windows manage the page file: Windows Settings \xE2\x80\xBA System \xE2\x80\xBA About \xE2\x80\xBA Advanced system settings \xE2\x80\xBA "
                                "Performance Settings \xE2\x80\xBA Advanced \xE2\x80\xBA Virtual memory \xE2\x80\xBA Change \xE2\x80\xBA System managed size.");
        return text;
    }
    return std::nullopt;
}

inline std::string Explain(const Lines& all, int code, const Say& say = Say{}) {
    const Lines tail = Tail(all, kCauseLines);
    std::string why = Cause(say, tail, all, EngineCode(tail, code));
    if (const auto memory = LowMemory(say, tail)) why += " " + *memory;
    if (std::any_of(tail.begin(), tail.end(), [](const std::string& l) { return DeviceLost(l); })) {
        if (const auto opti = OptiScalerVersion(all)) {
            const auto fg = OptiScalerFrameGeneration(all);
            why += " " + (fg ? say.F("OptiScaler {0} was loaded with its own frame generation on ({1}); on Vulkan it runs through a D3D12 bridge that loses the GPU. Set Frame Generation to none in OptiScaler's menu (FGOutput=nofg in OptiScaler.ini) and use the launcher's frame generation instead.",
                                     {S(*opti), S(*fg)})
                             : say.F("OptiScaler {0} was loaded: it hooks the game's GPU submissions and runs DLSS itself. Keep Engine \xE2\x80\xBA OptiScaler compatibility on; if the crash comes back, take OptiScaler's files out of engine\\out to rule it out.",
                                     {S(*opti)}));
        }
    }
    return why;
}

inline std::optional<std::string> RamTrend(const Say& say, const Lines& all) {
    std::optional<Memory> first, last;
    for (const std::string& line : all) {
        if (!StartsWith(line, "Memory: game ")) continue;
        if (auto m = MemoryOf(line)) {
            if (!first) first = m;
            last = m;
        }
    }
    if (!first || !last) return std::nullopt;
    return say.F("RAM: game {0} MiB at the start, {1} MiB at the end ", {S(first->game), S(last->game)}) +
           say.F("({0} \xE2\x86\x92 {1} MiB committed, peak {2} MiB); ", {S(first->committed), S(last->committed), S(last->peak)}) +
           say.F("PC {0} of {1} MiB free, {2} MiB commit left", {S(last->free), S(last->total), S(last->commit)});
}

inline std::string ReplaceIgnoringCase(std::string_view text, std::string_view token, std::string_view with) {
    std::string out;
    std::size_t from = 0;
    for (std::size_t at = FindIgnoringCase(text, token); at != std::string_view::npos; at = FindIgnoringCase(text, token, from)) {
        out.append(text.substr(from, at - from));
        out.append(with);
        from = at + token.size();
    }
    out.append(text.substr(from));
    return out;
}

inline std::string ExperimentalName(std::string_view key) {
    std::string name(key.size() > 4 ? key.substr(4) : std::string_view());
    std::replace(name.begin(), name.end(), '_', ' ');
    return name;
}

inline std::string Build(const Context& c, const Lines& all, int code, int log_lines = kReportLines) {
    const Say say{c.language};
    const std::string& nl = c.newline;
    std::string text;
    text += "Lantern Engine " + c.label + ", engine " + (c.engine.empty() ? std::string("unknown") : c.engine) + nl;
    const Lines tail = Tail(all, kCauseLines);
    text += say.F("Exit code 0x{0:X}: {1}", {N(EngineCode(tail, code)), S(Explain(all, code, say))}) + nl;
    text += say.F("{0}, {1} GB RAM, Windows {2}", {S(c.pc), S(c.ram_gb), S(c.windows)}) + nl;
    if (const auto ram = RamTrend(say, all)) text += *ram + nl;
    text += say.F("Upscaler {0}, preset {1}, output {2}, ", {S(c.upscaler), S(c.preset), S(c.output)}) +
            say.F("FPS {0}, live resolution {1}, mods {2}", {S(c.fps), S(c.live_resolution), S(c.mods ? "on" : "off")}) + nl;
    text += say.T("Experimental: ");
    for (std::size_t i = 0; i < c.experimental.size(); ++i)
        text += (i ? ", " : "") + ExperimentalName(c.experimental[i].first) + (c.experimental[i].second ? " on" : " off");
    text += nl + nl;
    text += say.F("Last {0} lines of logs\\last_session.log (repeats folded):", {N(log_lines)}) + nl;
    text += "```" + nl;
    std::vector<std::pair<std::string, int>> folded;
    for (const std::string& line : Tail(all, kFoldLines)) {
        if (!folded.empty() && folded.back().first == line && !LANTERN_CS_MUTANT(NoFold)) ++folded.back().second;
        else folded.emplace_back(line, 1);
    }
    const std::size_t skip = folded.size() > std::size_t(log_lines) ? folded.size() - std::size_t(log_lines) : 0;
    for (std::size_t i = skip; i < folded.size(); ++i)
        text += (folded[i].second > 1 ? say.F("{0}  (x{1})", {S(folded[i].first), N(folded[i].second)}) : folded[i].first) + nl;
    text += "```" + nl;
    return c.home.size() > 3 ? ReplaceIgnoringCase(text, c.home, "%USERPROFILE%") : text;
}
}
