// SPDX-License-Identifier: GPL-2.0-or-later
#include "../gpu/shim/input/bindings.h"
#include "../gpu/shim/input/menu_key.h"
#include "../gpu/shim/input/pad.h"
#include <SDL3/SDL.h>
#include <cstdio>
#include <string>

void host_log(const char*, ...) {}
std::uint32_t menu_confirm_button() { return PadBits::kCross; }
std::uint32_t menu_back_button() { return PadBits::kCircle; }
bool menu_pointer_in_menu() { return false; }

namespace {

int g_failed = 0;

void Check(bool ok, const char* what) {
    if (ok) return;
    ++g_failed;
#ifndef LANTERN_MENU_KEY_MUTANTS
    std::printf("menu-key-test: FAIL: %s\n", what);
#else
    (void)what;
#endif
}

using BbMenuKey::Verdict;

void Verdicts() {
    using BbMenuKey::Check;
    ::Check(Check(SDL_SCANCODE_F8, false, 0) == Verdict::Usable, "F8 opens the menu");
    ::Check(Check(SDL_SCANCODE_INSERT, true, SDL_SCANCODE_INSERT) == Verdict::Usable,
            "Insert always opens the menu, even when the game or the talk key has it");
    ::Check(Check(0, false, 0) == Verdict::Unknown, "an unknown name is refused");
    ::Check(Check(-4, false, 0) == Verdict::Unknown, "a negative code is refused");
    ::Check(Check(SDL_SCANCODE_COUNT, false, 0) == Verdict::Unknown, "a code past the last scancode is refused");
    ::Check(Check(SDL_SCANCODE_COUNT + 100, false, 0) == Verdict::Unknown, "a code far past the last scancode is refused");
    for (const SDL_Scancode modifier : {SDL_SCANCODE_LCTRL, SDL_SCANCODE_LSHIFT, SDL_SCANCODE_LALT, SDL_SCANCODE_LGUI,
                                        SDL_SCANCODE_RCTRL, SDL_SCANCODE_RSHIFT, SDL_SCANCODE_RALT, SDL_SCANCODE_RGUI}) {
        ::Check(Check(modifier, false, 0) == Verdict::Modifier, "a modifier key alone is refused");
    }
    ::Check(Check(SDL_SCANCODE_ESCAPE, false, 0) == Verdict::Escape, "Escape is refused");
    for (const SDL_Scancode engine : {SDL_SCANCODE_RETURN, SDL_SCANCODE_KP_ENTER, SDL_SCANCODE_SPACE, SDL_SCANCODE_TAB,
                                      SDL_SCANCODE_BACKSPACE, SDL_SCANCODE_DELETE, SDL_SCANCODE_UP, SDL_SCANCODE_DOWN,
                                      SDL_SCANCODE_LEFT, SDL_SCANCODE_RIGHT, SDL_SCANCODE_F2, SDL_SCANCODE_F11}) {
        ::Check(Check(engine, false, 0) == Verdict::EngineKey, "a key the menu or the engine uses is refused");
    }
    ::Check(Check(SDL_SCANCODE_W, true, 0) == Verdict::GameKey, "a key bound to a game action is refused");
    ::Check(Check(SDL_SCANCODE_V, false, SDL_SCANCODE_V) == Verdict::TalkKey, "the push-to-talk key is refused");
    ::Check(Check(SDL_SCANCODE_V, false, -2) == Verdict::Usable, "a mouse talk button does not block a key");
    ::Check(BbMenuKey::Usable(SDL_SCANCODE_F8, false, 0) == SDL_SCANCODE_F8, "a usable key is kept");
    ::Check(BbMenuKey::Usable(SDL_SCANCODE_W, true, 0) == SDL_SCANCODE_INSERT, "a refused key falls back to Insert");
    ::Check(BbMenuKey::Usable(SDL_SCANCODE_ESCAPE, false, 0) == SDL_SCANCODE_INSERT, "Escape falls back to Insert");
    ::Check(BbMenuKey::Usable(0, false, 0) == SDL_SCANCODE_INSERT, "an unknown name falls back to Insert");
}

void StoredText() {
    ::Check(BbMenuKey::Stored("  F8 \t") == "F8", "the saved name is trimmed");
    ::Check(BbMenuKey::Stored("Keypad 5") == "Keypad 5", "a name with a space inside is kept");
    ::Check(BbMenuKey::Stored("") == "Insert", "an empty value is Insert");
    ::Check(BbMenuKey::Stored(" \r\n") == "Insert", "a blank value is Insert");
    ::Check(BbMenuKey::Stored(std::string(BbMenuKey::kNameMax + 1, 'x')) == "Insert", "an over-long value is Insert");
}

void Names() {
    ::Check(BbMenuKey::ScancodeOf("Insert") == SDL_SCANCODE_INSERT, "Insert is read");
    ::Check(BbMenuKey::ScancodeOf("insert") == SDL_SCANCODE_INSERT, "names are read whatever the case");
    ::Check(BbMenuKey::ScancodeOf(" F8 ") == SDL_SCANCODE_F8, "spaces around a name are ignored");
    ::Check(BbMenuKey::ScancodeOf("Keypad 5") == SDL_SCANCODE_KP_5, "keypad names are read");
    ::Check(BbMenuKey::ScancodeOf("Home") == SDL_SCANCODE_HOME, "Home is read");
    ::Check(BbMenuKey::ScancodeOf("NotAKey") == 0, "an unknown name reads as no key");
    ::Check(BbMenuKey::ScancodeOf("") == SDL_SCANCODE_INSERT, "an empty value reads as Insert");
    ::Check(BbMenuKey::NameOf(SDL_SCANCODE_F8) == "F8", "F8 is written as F8");
    ::Check(BbMenuKey::NameOf(SDL_SCANCODE_INSERT) == BbMenuKey::kDefaultName, "Insert is written as Insert");
    ::Check(BbMenuKey::NameOf(0).empty() && BbMenuKey::NameOf(SDL_SCANCODE_COUNT).empty(), "no name for no key");
    ::Check(BbMenuKey::StorableName(SDL_SCANCODE_F8) == "F8", "F8 can be saved");
    ::Check(BbMenuKey::StorableName(SDL_SCANCODE_RETURN2).empty(),
            "a key whose name reads back as another key is not saved");
    for (int scancode = SDL_SCANCODE_A; scancode <= SDL_SCANCODE_0; ++scancode) {
        ::Check(!BbMenuKey::StorableName(scancode).empty(), "letters and digits can be saved");
    }
    for (int scancode = SDL_SCANCODE_F1; scancode <= SDL_SCANCODE_F12; ++scancode) {
        ::Check(!BbMenuKey::StorableName(scancode).empty(), "F1 to F12 can be saved");
    }
    for (const SDL_Scancode key : {SDL_SCANCODE_INSERT, SDL_SCANCODE_HOME, SDL_SCANCODE_END, SDL_SCANCODE_PAGEUP,
                                   SDL_SCANCODE_PAUSE, SDL_SCANCODE_KP_5, SDL_SCANCODE_GRAVE}) {
        ::Check(!BbMenuKey::StorableName(key).empty(), "navigation, keypad and symbol keys can be saved");
    }
}

void Resolving() {
    host_bindings_load_defaults();
    BbMenuKey::Resolved r = BbMenuKey::Resolve("F8", 0);
    ::Check(r.scancode == SDL_SCANCODE_F8 && r.verdict == Verdict::Usable, "F8 resolves to F8 with the default keys");
    r = BbMenuKey::Resolve("W", 0);
    ::Check(r.scancode == SDL_SCANCODE_INSERT && r.verdict == Verdict::GameKey && r.asked == SDL_SCANCODE_W,
            "W is Move forward by default, so Insert opens the menu");
    r = BbMenuKey::Resolve("Left Shift", 0);
    ::Check(r.scancode == SDL_SCANCODE_INSERT && r.verdict == Verdict::Modifier, "Left Shift falls back to Insert");
    r = BbMenuKey::Resolve("Escape", 0);
    ::Check(r.scancode == SDL_SCANCODE_INSERT && r.verdict == Verdict::Escape, "Escape falls back to Insert");
    r = BbMenuKey::Resolve("Banana", 0);
    ::Check(r.scancode == SDL_SCANCODE_INSERT && r.verdict == Verdict::Unknown, "an unknown name falls back to Insert");
    r = BbMenuKey::Resolve("", 0);
    ::Check(r.scancode == SDL_SCANCODE_INSERT && r.verdict == Verdict::Usable, "an empty value is Insert");
    r = BbMenuKey::Resolve("F8", SDL_SCANCODE_F8);
    ::Check(r.scancode == SDL_SCANCODE_INSERT && r.verdict == Verdict::TalkKey, "the talk key falls back to Insert");
    ::Check(host_bindings_parse("dpad_up", "F8"), "a game action takes F8");
    r = BbMenuKey::Resolve("F8", 0);
    ::Check(r.scancode == SDL_SCANCODE_INSERT && r.verdict == Verdict::GameKey,
            "a game action bound to the menu key sends the menu back to Insert");
    ::Check(host_bindings_parse("dpad_up", "Shift+F8"), "a game action takes Shift+F8");
    r = BbMenuKey::Resolve("F8", 0);
    ::Check(r.verdict == Verdict::GameKey, "a combination with the key counts as the game using it");
    ::Check(host_bindings_parse("dpad_up", "Up"), "the action gets its own key back");
    r = BbMenuKey::Resolve("F8", 0);
    ::Check(r.scancode == SDL_SCANCODE_F8 && r.verdict == Verdict::Usable, "once the game lets go, F8 opens the menu");
    ::Check(!host_bindings_use_key(SDL_SCANCODE_GRAVE), "the debug menu's key is not a player binding");
    ::Check(!host_bindings_use_key(0) && !host_bindings_use_key(-1), "no key is never bound");
    host_bindings_load_defaults();
}

bool Press(std::string_view saved, SDL_Scancode scancode, bool open, bool typing) {
    const int menu_key = BbMenuKey::Resolve(saved, 0).scancode;
    const bool insert_keycode = scancode == SDL_SCANCODE_INSERT;
    return BbMenuKey::TogglesMenu(menu_key, int(scancode), insert_keycode, open, typing);
}

void KeyEvents() {
    host_bindings_load_defaults();
    ::Check(Press("Insert", SDL_SCANCODE_INSERT, false, false), "by default Insert opens the menu");
    ::Check(Press("Insert", SDL_SCANCODE_INSERT, true, false), "by default Insert closes the menu");
    ::Check(Press("Insert", SDL_SCANCODE_INSERT, true, true), "Insert still closes the menu while typing, as before");
    ::Check(!Press("Insert", SDL_SCANCODE_F8, false, false), "by default F8 does nothing to the menu");
    ::Check(BbMenuKey::TogglesMenu(BbMenuKey::kInsert, SDL_SCANCODE_KP_0, true, false, false),
            "by default any key reported as Insert opens the menu, as before");
    ::Check(Press("F8", SDL_SCANCODE_F8, false, false), "a menu rebound to F8 opens on F8");
    ::Check(Press("F8", SDL_SCANCODE_F8, true, false), "a menu rebound to F8 closes on F8");
    ::Check(!Press("F8", SDL_SCANCODE_INSERT, false, false), "a menu rebound to F8 no longer opens on Insert");
    ::Check(!Press("F8", SDL_SCANCODE_F8, true, true), "F8 typed into the search box stays text");
    ::Check(Press("F8", SDL_SCANCODE_F8, false, true), "F8 opens the closed menu even if a text field had focus");
    ::Check(Press("W", SDL_SCANCODE_INSERT, false, false) && !Press("W", SDL_SCANCODE_W, false, false),
            "a menu key the game uses leaves Insert opening the menu and W to the game");
    ::Check(Press("", SDL_SCANCODE_INSERT, false, false) && Press("Banana", SDL_SCANCODE_INSERT, false, false),
            "an empty or unknown menu key leaves Insert opening the menu");
}

int RunAll() {
    g_failed = 0;
    Verdicts();
    StoredText();
    Names();
    Resolving();
    KeyEvents();
    return g_failed;
}

}

int main() {
#ifdef LANTERN_MENU_KEY_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= kMenuKeyMutants; ++m) {
        g_menu_key_mutant = m;
        const int found = RunAll();
        if (m == 0 && found) {
            std::printf("menu-key mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m > 0 && !found) {
            std::printf("menu-key mutants: mutant %d survived\n", m);
            ++survivors;
        }
        if (m > 0 && found) std::printf("menu-key mutants: mutant %d caught by %d checks\n", m, found);
    }
    if (survivors) return 1;
    std::puts("menu-key mutants: every mutant caught");
    return 0;
#else
    const int failed = RunAll();
    if (failed) {
        std::printf("menu-key-test: %d checks failed\n", failed);
        return 1;
    }
    std::puts("menu-key-test: PASS (verdicts, fallback to Insert, stored text, SDL names, game bindings)");
    return 0;
#endif
}
