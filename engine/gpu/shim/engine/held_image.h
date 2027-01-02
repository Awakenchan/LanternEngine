// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

#ifdef LANTERN_HELD_IMAGE_MUTANTS
namespace BbEngine::HeldImage {
enum class Mutant : std::uint8_t { None, OldRule, NoAllocated, NoUid, UidZeroAny, NoRegistered, kCount };
inline Mutant selected_mutant = Mutant::None;
}
#define LANTERN_HELD_IMAGE_MUTATED(name) \
    (::BbEngine::HeldImage::selected_mutant == ::BbEngine::HeldImage::Mutant::name)
#else
#define LANTERN_HELD_IMAGE_MUTATED(name) false
#endif

namespace BbEngine::HeldImage {

inline bool Usable(bool allocated, std::uint64_t image_uid, bool registered, std::uint64_t held_uid) {
    if (LANTERN_HELD_IMAGE_MUTATED(OldRule)) {
        return true;
    }
    if (!allocated && !LANTERN_HELD_IMAGE_MUTATED(NoAllocated)) {
        return false;
    }
    if (held_uid == 0 && !LANTERN_HELD_IMAGE_MUTATED(UidZeroAny)) {
        return false;
    }
    if (held_uid != 0 && image_uid != held_uid && !LANTERN_HELD_IMAGE_MUTATED(NoUid)) {
        return false;
    }
    return registered || LANTERN_HELD_IMAGE_MUTATED(NoRegistered);
}

}
