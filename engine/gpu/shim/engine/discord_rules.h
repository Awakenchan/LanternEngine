// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace BbEngine::DiscordRules {
#ifdef LANTERN_DISCORD_RULES_MUTANTS
enum class Mutant : int { None = 0, CutOneShort, PlusUnescaped, NoGrouping, LogoForOwnApp, ShortLineKept, BossBeforePlace, kCount };
inline int g_mutant = 0;
inline bool Is(Mutant m) { return g_mutant == int(m); }
#define LANTERN_DR_MUTANT(name) (::BbEngine::DiscordRules::Is(::BbEngine::DiscordRules::Mutant::name))
#else
#define LANTERN_DR_MUTANT(name) false
#endif

inline constexpr std::string_view kLanternApp = "1561836572364505089";
inline constexpr std::string_view kLanternName = "Lantern Engine";
inline constexpr std::string_view kLogoLink = "https://awakenchan.github.io/LanternEngine/lantern-logo.png";
inline constexpr std::string_view kDefaultDetails = "Hunting in Yharnam";
inline constexpr std::string_view kOwnAppName = "Your app";
inline constexpr std::size_t kLineMax = 128;
inline constexpr std::size_t kLineMin = 2;
inline constexpr std::size_t kButtonLabelMax = 32;
inline constexpr std::size_t kAppIdMin = 15, kAppIdMax = 22;
inline constexpr int kButtons = 2;
inline constexpr std::uint32_t kOpHandshake = 0, kOpFrame = 1;
inline constexpr std::size_t kFrameHeader = 8;
inline constexpr std::uint32_t kFrameMax = 1u << 20;

struct Game {
    std::uint32_t map = 0;
    std::int32_t boss = -1;
    std::int64_t level = 0;
    std::int64_t echoes = 0;
    std::int64_t insight = 0;
};

struct Settings {
    std::u16string status;
    std::u16string app;
    std::u16string app_id;
    std::u16string app_name;
    std::u16string details;
    std::u16string state;
    std::u16string picture;
    std::u16string image_url;
    std::u16string image_text;
    std::u16string badge_url;
    std::u16string badge_text;
    std::u16string button_label[kButtons];
    std::u16string button_url[kButtons];
    bool timer = true;
    bool game_place = true;
    bool game_stats = true;
    std::u16string version;
    std::u16string group_separator = u",";
    bool operator==(const Settings&) const = default;
};

struct Look {
    std::u16string app_id;
    std::u16string name;
    std::u16string details;
    std::u16string state;
    std::u16string image;
    std::u16string image_text;
    std::u16string badge;
    std::u16string badge_text;
    bool timer = false;
    std::vector<std::pair<std::u16string, std::u16string>> buttons;
};

inline std::u16string Widen(std::string_view text) {
    std::u16string out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        const auto c = static_cast<unsigned char>(text[i]);
        char32_t cp = 0xFFFD;
        std::size_t extra = 0;
        char32_t least = 0;
        if (c < 0x80) {
            cp = c;
        } else if ((c & 0xE0) == 0xC0) {
            cp = c & 0x1Fu, extra = 1, least = 0x80;
        } else if ((c & 0xF0) == 0xE0) {
            cp = c & 0x0Fu, extra = 2, least = 0x800;
        } else if ((c & 0xF8) == 0xF0) {
            cp = c & 0x07u, extra = 3, least = 0x10000;
        } else {
            out.push_back(u'�');
            ++i;
            continue;
        }
        std::size_t used = 1;
        bool good = true;
        for (; used <= extra; ++used) {
            if (i + used >= text.size() || (static_cast<unsigned char>(text[i + used]) & 0xC0) != 0x80) {
                good = false;
                break;
            }
            cp = (cp << 6) | (static_cast<unsigned char>(text[i + used]) & 0x3Fu);
        }
        if (!good || cp < least || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            out.push_back(u'�');
            i += used;
            continue;
        }
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(char16_t(0xD800 + (cp >> 10)));
            out.push_back(char16_t(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back(char16_t(cp));
        }
        i += used;
    }
    return out;
}

inline std::u16string Ascii(std::string_view text) {
    return std::u16string(text.begin(), text.end());
}

inline bool IsSpace(char16_t c) {
    return c == u' ' || (c >= u'\t' && c <= u'\r') || c == u'\u0085' || c == u' ' || c == u' ' ||
           (c >= u' ' && c <= u' ') || c == u' ' || c == u' ' || c == u' ' ||
           c == u' ' || c == u'　';
}

inline std::u16string Trim(std::u16string_view text) {
    std::size_t a = 0, b = text.size();
    while (a < b && IsSpace(text[a])) ++a;
    while (b > a && IsSpace(text[b - 1])) --b;
    return std::u16string(text.substr(a, b - a));
}

inline std::u16string Cut(std::u16string_view text, std::size_t max) {
    if (LANTERN_DR_MUTANT(CutOneShort) && text.size() >= max) return std::u16string(text.substr(0, max - 1));
    return std::u16string(text.size() > max ? text.substr(0, max) : text);
}

inline char16_t Upper(char16_t c) {
    return c >= u'a' && c <= u'z' ? char16_t(c - 32) : c;
}

inline std::u16string ReplaceIgnoringCase(std::u16string_view text, std::u16string_view token, std::u16string_view with) {
    std::u16string out;
    std::size_t i = 0;
    while (i < text.size()) {
        bool hit = i + token.size() <= text.size();
        for (std::size_t k = 0; hit && k < token.size(); ++k) hit = Upper(text[i + k]) == Upper(token[k]);
        if (hit && !token.empty()) {
            out.append(with);
            i += token.size();
        } else {
            out.push_back(text[i++]);
        }
    }
    return out;
}

inline bool IsDigits(std::u16string_view text) {
    for (const char16_t c : text)
        if (c < u'0' || c > u'9') return false;
    return true;
}

inline bool IsAppId(std::u16string_view text) {
    const std::u16string t = Trim(text);
    return t.size() >= kAppIdMin && t.size() <= kAppIdMax && IsDigits(t);
}

inline bool HostChar(char16_t c) {
    return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || (c >= u'0' && c <= u'9') || c == u'-' || c == u'.' ||
           c == u'_' || c >= 0x80;
}

inline bool IsLink(std::u16string_view raw) {
    const std::u16string text = Trim(raw);
    constexpr std::u16string_view scheme = u"https://";
    if (text.size() <= scheme.size()) return false;
    for (std::size_t k = 0; k < scheme.size(); ++k)
        if (Upper(text[k]) != Upper(scheme[k])) return false;
    std::u16string_view rest = std::u16string_view(text).substr(scheme.size());
    const std::size_t end = rest.find_first_of(u"/?#\\");
    std::u16string_view authority = rest.substr(0, end);
    if (const std::size_t at = authority.rfind(u'@'); at != std::u16string_view::npos) authority.remove_prefix(at + 1);
    std::u16string_view host = authority;
    if (!host.empty() && host.front() == u'[') {
        const std::size_t close = host.find(u']');
        if (close == std::u16string_view::npos) return false;
        std::u16string_view port = host.substr(close + 1);
        if (!port.empty() && (port.front() != u':' || !IsDigits(port.substr(1)))) return false;
        return close > 1;
    }
    if (const std::size_t colon = host.find(u':'); colon != std::u16string_view::npos) {
        if (!IsDigits(host.substr(colon + 1))) return false;
        host = host.substr(0, colon);
    }
    if (host.empty()) return false;
    for (const char16_t c : host)
        if (!HostChar(c)) return false;
    return true;
}

inline std::u16string Number(std::int64_t value) {
    const bool negative = value < 0;
    std::uint64_t magnitude = negative ? std::uint64_t(0) - std::uint64_t(value) : std::uint64_t(value);
    std::u16string digits;
    do {
        digits.insert(digits.begin(), char16_t(u'0' + magnitude % 10));
        magnitude /= 10;
    } while (magnitude);
    if (negative) digits.insert(digits.begin(), u'-');
    return digits;
}

inline std::u16string Grouped(std::int64_t value, std::u16string_view separator) {
    const bool negative = value < 0;
    const std::u16string digits = Number(negative ? -value : value);
    if (LANTERN_DR_MUTANT(NoGrouping)) return (negative ? u"-" : u"") + digits;
    std::u16string out;
    for (std::size_t i = 0; i < digits.size(); ++i) {
        if (i > 0 && (digits.size() - i) % 3 == 0) out.append(separator);
        out.push_back(digits[i]);
    }
    return (negative ? u"-" : u"") + out;
}

struct BossName {
    std::int32_t id;
    std::string_view name;
};
inline constexpr BossName kBosses[] = {
    {1000, "Madman's Escort"}, {1010, "Forgotten Madman"}, {6400, "Old Hunter Henryk"},
    {6500, "Valtr, Master of the League"}, {6505, "Valtr, Beast Eater"}, {6530, "Yamamura the Wanderer"},
    {6540, "Younger Madaras Twin"}, {6550, "Mensis Scholar Damian"}, {6600, "Henriett"},
    {6640, "Defector Antal"}, {7040, "Tomb Prospector Olek"}, {7045, "Tomb Prospector Gremia"},
    {7060, "Beastclaw Jozef"}, {7160, "Queen Killer"}, {7300, "Vitus"}, {7310, "Madman Wallar"},
    {101000, "Degenerate Beast"}, {106000, "Brainsucker"}, {127000, "Maneater Boar"},
    {209000, "Blood-starved Beast"}, {209010, "Blood-starved Beast"}, {210000, "The Witch of Hemwick"},
    {212010, "Shadow of Yharnam"}, {212020, "Shadow of Yharnam"}, {212030, "Shadow of Yharnam"},
    {216000, "Keeper of the Old Lords"}, {218000, "Loran Silverbeast"}, {232000, "Martyr Logarius"},
    {251000, "Ebrietas, Daughter of the Cosmos"}, {251010, "Ebrietas, Daughter of the Cosmos"},
    {257000, "Celestial Emissary"}, {257010, "Celestial Emissary"}, {271000, "Father Gascoigne"},
    {272000, "Father Gascoigne"}, {304000, "Merciless Watcher"}, {304001, "Watcher Chieftain"},
    {304002, "Merciless Watcher"}, {304003, "Merciless Watcher"}, {305000, "Pthumerian Descendant"},
    {305001, "Pthumerian Descendant"}, {305002, "Pthumerian Elder"}, {306000, "Pthumerian Bride"},
    {306001, "Yharnam, Pthumerian Queen"}, {313000, "Undead Giant"}, {403000, "Living Failures"},
    {450000, "Laurence, the First Vicar"}, {451000, "Ludwig the Accursed"}, {451005, "Ludwig, the Holy Blade"},
    {452000, "Lady Maria of the Astral Clocktower"}, {453000, "Orphan of Kos"}, {454000, "Orphan of Kos"},
    {500000, "Cleric Beast"}, {501000, "Watchdog of the Old Lords"}, {502000, "Vicar Amelia"},
    {504000, "Loran Darkbeast"}, {504010, "Abhorrent Beast"}, {507000, "The One Reborn"},
    {508000, "Darkbeast Paarl"}, {508010, "Loran Darkbeast"}, {509000, "Bloodletting Beast"},
    {509010, "Bloodletting Beast"}, {510000, "Rom, the Vacuous Spider"}, {510010, "Rom, the Vacuous Spider"},
    {511000, "Great One Beast"}, {512000, "Amygdala"}, {512010, "Amygdala"}, {540000, "Moon Presence"},
    {551000, "Mergo's Wet Nurse"}, {551010, "Mergo's Wet Nurse"}, {750000, "Beast-possessed Soul"},
    {802000, "Slug Princess"}, {803000, "Heroine Doll"}, {804000, "Gehrman, the First Hunter"},
    {805000, "Gehrman, the First Hunter"}, {899000, "Micolash, Host of the Nightmare"},
    {899010, "Vileblood Hunter Alfred"}, {900020, "The Vileblood"}, {900030, "The Executioners"},
    {900040, "Hunter of Hunters"}, {901040, "Nameless Tomb Prospector"}, {901060, "Izzy's Admirer"},
    {901070, "Nameless Madman"}, {901110, "Bone Ash Hunter Carla"}, {901150, "Drifting Vileblood Leo"},
    {901160, "Ardeo Man"}, {901170, "Defeated Hunter"}, {901180, "Choir Intelligencer Edgar"},
};
inline constexpr std::string_view kUnknownBoss = "a boss";

inline std::string_view Boss(std::int32_t id) {
    for (const BossName& b : kBosses)
        if (b.id == id) return b.name;
    return kUnknownBoss;
}

inline std::string_view Area(std::uint32_t map) {
    const int area = int(map >> 24), block = int((map >> 16) & 0xff);
    switch (area) {
    case 21: return block == 1 ? "Abandoned Old Workshop" : "Hunter's Dream";
    case 22: return "Hemwick Charnel Lane";
    case 23: return "Old Yharnam";
    case 24: return block == 1 ? "Central Yharnam" : block == 2 ? "Upper Cathedral Ward" : "Cathedral Ward";
    case 25: return "Forsaken Cainhurst Castle";
    case 26: return "Nightmare of Mensis";
    case 27: return "Forbidden Woods";
    case 28: return "Yahar'gul, Unseen Village";
    case 29: return "Chalice Dungeon";
    case 32: return "Byrgenwerth";
    case 33: return "Nightmare Frontier";
    case 34: return "Hunter's Nightmare";
    case 35: return "Research Hall";
    case 36: return "Fishing Hamlet";
    default: return "";
    }
}

inline std::u16string BossText(const Game& g) {
    return g.boss > 0 ? Ascii(Boss(g.boss)) : std::u16string();
}

inline std::optional<std::u16string> Doing(const std::optional<Game>& game) {
    if (!game) return std::nullopt;
    const std::u16string boss = BossText(*game);
    const std::u16string area = Ascii(Area(game->map));
    if (LANTERN_DR_MUTANT(BossBeforePlace) ? !area.empty() : !boss.empty()) return u"Fighting " + boss;
    if (!area.empty()) return u"In " + area;
    return std::nullopt;
}

inline std::optional<std::u16string> Progress(const std::optional<Game>& game, std::u16string_view separator) {
    if (!game) return std::nullopt;
    return u"Level " + Number(game->level) + u" • " + Grouped(game->echoes, separator) + u" Blood Echoes • Insight " +
           Number(game->insight);
}

inline std::u16string FillIn(std::u16string_view text, const std::optional<Game>& game, const Settings& s) {
    const Game* where = s.game_place && game ? &*game : nullptr;
    const Game* mine = s.game_stats && game ? &*game : nullptr;
    std::u16string out = ReplaceIgnoringCase(text, u"{version}", s.version);
    out = ReplaceIgnoringCase(out, u"{area}", where ? Ascii(Area(where->map)) : u"");
    out = ReplaceIgnoringCase(out, u"{boss}", where ? BossText(*where) : u"");
    out = ReplaceIgnoringCase(out, u"{level}", mine ? Number(mine->level) : u"");
    out = ReplaceIgnoringCase(out, u"{echoes}", mine ? Grouped(mine->echoes, s.group_separator) : u"");
    out = ReplaceIgnoringCase(out, u"{insight}", mine ? Number(mine->insight) : u"");
    return out;
}

inline std::optional<Look> LookOf(const Settings& s, const std::optional<Game>& game) {
    if (s.status.empty() || s.status == u"off") return std::nullopt;
    const std::optional<std::u16string> doing = s.game_place ? Doing(game) : std::nullopt;
    const std::optional<std::u16string> progress = s.game_stats ? Progress(game, s.group_separator) : std::nullopt;
    if (s.status != u"custom") {
        Look look;
        look.app_id = Ascii(kLanternApp);
        look.name = Ascii(kLanternName);
        look.details = doing.value_or(Ascii(kDefaultDetails));
        look.state = progress.value_or(s.version);
        look.image = u"logo";
        look.image_text = Ascii(kLanternName);
        look.timer = true;
        return look;
    }
    const auto text = [&](const std::u16string& value, std::u16string_view fallback) {
        const std::u16string trimmed = Trim(value);
        return FillIn(trimmed.empty() ? fallback : std::u16string_view(trimmed), game, s);
    };
    Look look;
    look.image = s.picture == u"url" && IsLink(s.image_url) ? Trim(s.image_url) : u"logo";
    look.badge = IsLink(s.badge_url) ? Trim(s.badge_url) : u"";
    for (int n = 0; n < kButtons; ++n) {
        const std::u16string label = Trim(s.button_label[n]);
        const std::u16string url = Trim(s.button_url[n]);
        if (!label.empty() && IsLink(url)) look.buttons.emplace_back(Cut(label, kButtonLabelMax), url);
    }
    if (s.app == u"own" && IsAppId(s.app_id)) {
        look.app_id = Trim(s.app_id);
        const std::u16string own = Trim(s.app_name);
        look.name = own.empty() ? Ascii(kOwnAppName) : own;
    } else {
        look.app_id = Ascii(kLanternApp);
        look.name = Ascii(kLanternName);
    }
    if (look.image == u"logo" && look.app_id != Ascii(kLanternApp) && !LANTERN_DR_MUTANT(LogoForOwnApp)) look.image.clear();
    look.details = text(s.details, doing.value_or(Ascii(kDefaultDetails)));
    look.state = text(s.state, progress.value_or(u""));
    look.image_text = text(s.image_text, Ascii(kLanternName));
    look.badge_text = FillIn(Trim(s.badge_text), game, s);
    look.timer = s.timer;
    return look;
}

inline void Hex4(std::string& out, unsigned value) {
    constexpr char digits[] = "0123456789ABCDEF";
    out += "\\u";
    for (int shift = 12; shift >= 0; shift -= 4) out.push_back(digits[(value >> shift) & 0xF]);
}

inline bool Escaped(char16_t c) {
    switch (c) {
    case u'"': case u'&': case u'\'': case u'<': case u'>': case u'`': return true;
    case u'+': return !LANTERN_DR_MUTANT(PlusUnescaped);
    default: return c < 0x20 || c > 0x7E;
    }
}

inline bool High(char16_t c) {
    return c >= 0xD800 && c <= 0xDBFF;
}

inline bool Low(char16_t c) {
    return c >= 0xDC00 && c <= 0xDFFF;
}

inline void JsonString(std::string& out, std::u16string_view text) {
    out.push_back('"');
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char16_t c = text[i];
        if (High(c) && i + 1 < text.size() && Low(text[i + 1])) {
            Hex4(out, c);
            Hex4(out, text[++i]);
            continue;
        }
        if (High(c) || Low(c)) {
            Hex4(out, 0xFFFD);
            continue;
        }
        switch (c) {
        case u'\\': out += "\\\\"; continue;
        case u'\b': out += "\\b"; continue;
        case u'\f': out += "\\f"; continue;
        case u'\n': out += "\\n"; continue;
        case u'\r': out += "\\r"; continue;
        case u'\t': out += "\\t"; continue;
        default: break;
        }
        if (Escaped(c)) Hex4(out, c);
        else out.push_back(char(c));
    }
    out.push_back('"');
}

inline void Field(std::string& out, bool& first, std::string_view name) {
    if (!first) out.push_back(',');
    first = false;
    out.push_back('"');
    out.append(name);
    out += "\":";
}

inline void TextField(std::string& out, bool& first, std::string_view name, std::u16string_view value) {
    Field(out, first, name);
    JsonString(out, value);
}

inline bool LongEnough(const std::u16string& text) {
    return text.size() >= (LANTERN_DR_MUTANT(ShortLineKept) ? 1 : kLineMin);
}

inline std::string ActivityJson(const Look& look, std::int64_t started_unix) {
    std::string out = "{\"assets\":{";
    bool first = true;
    if (!look.image.empty()) TextField(out, first, "large_image", look.image == u"logo" ? Ascii(kLogoLink) : look.image);
    if (LongEnough(look.image_text)) TextField(out, first, "large_text", Cut(look.image_text, kLineMax));
    if (!look.badge.empty()) {
        TextField(out, first, "small_image", look.badge);
        if (LongEnough(look.badge_text)) TextField(out, first, "small_text", Cut(look.badge_text, kLineMax));
    }
    out.push_back('}');
    first = false;
    if (LongEnough(look.details)) TextField(out, first, "details", Cut(look.details, kLineMax));
    if (LongEnough(look.state)) TextField(out, first, "state", Cut(look.state, kLineMax));
    if (look.timer) {
        Field(out, first, "timestamps");
        out += "{\"start\":" + std::to_string(started_unix) + "}";
    }
    if (!look.buttons.empty()) {
        Field(out, first, "buttons");
        out.push_back('[');
        for (std::size_t i = 0; i < look.buttons.size(); ++i) {
            if (i) out.push_back(',');
            out += "{\"label\":";
            JsonString(out, look.buttons[i].first);
            out += ",\"url\":";
            JsonString(out, look.buttons[i].second);
            out.push_back('}');
        }
        out.push_back(']');
    }
    out.push_back('}');
    return out;
}

inline std::string SetActivity(const std::optional<std::string>& activity, std::uint64_t pid, std::string_view nonce) {
    std::string out = "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":" + std::to_string(pid) + ",\"activity\":";
    out += activity ? *activity : std::string("null");
    out += "},\"nonce\":";
    JsonString(out, Ascii(nonce));
    out.push_back('}');
    return out;
}

inline std::string Handshake(std::u16string_view app) {
    std::string out = "{\"v\":1,\"client_id\":";
    JsonString(out, app);
    out.push_back('}');
    return out;
}

inline std::string Frame(std::uint32_t opcode, std::string_view json) {
    std::string out(kFrameHeader, '\0');
    const auto put = [&](std::size_t at, std::uint32_t v) {
        for (int i = 0; i < 4; ++i) out[at + std::size_t(i)] = char((v >> (8 * i)) & 0xFF);
    };
    put(0, opcode);
    put(4, std::uint32_t(json.size()));
    out.append(json);
    return out;
}

inline bool FrameLength(const unsigned char (&header)[kFrameHeader], std::uint32_t* length) {
    std::uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= std::uint32_t(header[4 + i]) << (8 * i);
    *length = v;
    return v <= kFrameMax;
}
}
