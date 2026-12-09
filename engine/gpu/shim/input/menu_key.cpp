// SPDX-License-Identifier: GPL-2.0-or-later
#include "menu_key.h"
#include "bindings.h"

#include <SDL3/SDL.h>

static_assert(BbMenuKey::kInsert == SDL_SCANCODE_INSERT);
static_assert(BbMenuKey::kEscape == SDL_SCANCODE_ESCAPE);
static_assert(BbMenuKey::kReturn == SDL_SCANCODE_RETURN);
static_assert(BbMenuKey::kBackspace == SDL_SCANCODE_BACKSPACE);
static_assert(BbMenuKey::kTab == SDL_SCANCODE_TAB);
static_assert(BbMenuKey::kSpace == SDL_SCANCODE_SPACE);
static_assert(BbMenuKey::kCoopPanel == SDL_SCANCODE_F2);
static_assert(BbMenuKey::kFullscreen == SDL_SCANCODE_F11);
static_assert(BbMenuKey::kClearBinding == SDL_SCANCODE_DELETE);
static_assert(BbMenuKey::kRight == SDL_SCANCODE_RIGHT);
static_assert(BbMenuKey::kLeft == SDL_SCANCODE_LEFT);
static_assert(BbMenuKey::kDown == SDL_SCANCODE_DOWN);
static_assert(BbMenuKey::kUp == SDL_SCANCODE_UP);
static_assert(BbMenuKey::kKeypadEnter == SDL_SCANCODE_KP_ENTER);
static_assert(BbMenuKey::kFirstModifier == SDL_SCANCODE_LCTRL);
static_assert(BbMenuKey::kLastModifier == SDL_SCANCODE_RGUI);
static_assert(BbMenuKey::kScancodeLimit == SDL_SCANCODE_COUNT);

namespace BbMenuKey {

int ScancodeOf(std::string_view name) {
    const std::string text = Stored(name);
    const SDL_Scancode scancode = SDL_GetScancodeFromName(text.c_str());
    return scancode > SDL_SCANCODE_UNKNOWN && scancode < SDL_SCANCODE_COUNT ? int(scancode) : 0;
}

std::string NameOf(int scancode) {
    if (scancode <= 0 || scancode >= kScancodeLimit) return {};
    const char* name = SDL_GetScancodeName(static_cast<SDL_Scancode>(scancode));
    return name ? std::string(name) : std::string();
}

std::string StorableName(int scancode) {
    std::string name = NameOf(scancode);
    return !name.empty() && ScancodeOf(name) == scancode ? name : std::string();
}

Resolved ResolveScancode(int scancode, int talk_key) {
    const bool game = host_bindings_use_key(scancode);
    return {Usable(scancode, game, talk_key), scancode, Check(scancode, game, talk_key)};
}

Resolved Resolve(std::string_view name, int talk_key) {
    return ResolveScancode(ScancodeOf(name), talk_key);
}

}
