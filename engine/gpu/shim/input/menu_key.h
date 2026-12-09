// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstddef>
#include <string>
#include <string_view>

#ifdef LANTERN_MENU_KEY_MUTANTS
inline int g_menu_key_mutant = 0;
inline constexpr int kMenuKeyMutants = 10;
#define LANTERN_MENU_KEY_PICK(n, wrong, right) (::g_menu_key_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_MENU_KEY_PICK(n, wrong, right) (right)
#endif

namespace BbMenuKey {

inline constexpr int kInsert = 73;
inline constexpr int kEscape = 41;
inline constexpr int kReturn = 40;
inline constexpr int kBackspace = 42;
inline constexpr int kTab = 43;
inline constexpr int kSpace = 44;
inline constexpr int kCoopPanel = 59;
inline constexpr int kFullscreen = 68;
inline constexpr int kClearBinding = 76;
inline constexpr int kRight = 79;
inline constexpr int kLeft = 80;
inline constexpr int kDown = 81;
inline constexpr int kUp = 82;
inline constexpr int kKeypadEnter = 88;
inline constexpr int kFirstModifier = 224;
inline constexpr int kLastModifier = 231;
inline constexpr int kScancodeLimit = 512;
inline constexpr std::size_t kNameMax = 48;
inline constexpr char kDefaultName[] = "Insert";

inline constexpr int kEngineKeys[] = {kReturn,       kBackspace, kTab,  kSpace, kCoopPanel, kFullscreen,
                                      kClearBinding, kRight,     kLeft, kDown,  kUp,        kKeypadEnter};

enum class Verdict { Usable, Unknown, Modifier, Escape, EngineKey, GameKey, TalkKey };

[[nodiscard]] inline Verdict Check(int scancode, bool game_uses_it, int talk_key) {
    if (scancode <= 0 || scancode >= LANTERN_MENU_KEY_PICK(1, 1 << 30, kScancodeLimit)) return Verdict::Unknown;
    if (scancode == kInsert) return Verdict::Usable;
    if (scancode >= kFirstModifier && scancode <= LANTERN_MENU_KEY_PICK(2, kFirstModifier + 1, kLastModifier)) {
        return Verdict::Modifier;
    }
    if (scancode == kEscape) return LANTERN_MENU_KEY_PICK(3, Verdict::Usable, Verdict::Escape);
    for (const int key : kEngineKeys) {
        if (key == scancode) return LANTERN_MENU_KEY_PICK(4, Verdict::Usable, Verdict::EngineKey);
    }
    if (LANTERN_MENU_KEY_PICK(5, false, game_uses_it)) return Verdict::GameKey;
    if (talk_key > 0 && talk_key == scancode) return LANTERN_MENU_KEY_PICK(6, Verdict::Usable, Verdict::TalkKey);
    return Verdict::Usable;
}

[[nodiscard]] inline bool TogglesMenu(int menu_scancode, int scancode, bool insert_keycode, bool menu_open,
                                      bool typing) {
    if (menu_scancode == LANTERN_MENU_KEY_PICK(9, -1, kInsert)) return insert_keycode;
    return scancode == menu_scancode && LANTERN_MENU_KEY_PICK(10, true, !(menu_open && typing));
}

[[nodiscard]] inline int Usable(int scancode, bool game_uses_it, int talk_key) {
    return Check(scancode, game_uses_it, talk_key) == Verdict::Usable ? scancode
                                                                      : LANTERN_MENU_KEY_PICK(7, scancode, kInsert);
}

[[nodiscard]] inline std::string Stored(std::string_view text) {
    const std::size_t first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return LANTERN_MENU_KEY_PICK(8, std::string(), std::string(kDefaultName));
    const std::size_t last = text.find_last_not_of(" \t\r\n");
    const std::string_view kept = text.substr(first, last - first + 1);
    return kept.size() > kNameMax ? std::string(kDefaultName) : std::string(kept);
}

struct Resolved {
    int scancode = kInsert;
    int asked = 0;
    Verdict verdict = Verdict::Usable;
};

[[nodiscard]] int ScancodeOf(std::string_view name);
[[nodiscard]] std::string NameOf(int scancode);
[[nodiscard]] std::string StorableName(int scancode);
[[nodiscard]] Resolved Resolve(std::string_view name, int talk_key);
[[nodiscard]] Resolved ResolveScancode(int scancode, int talk_key);

}
