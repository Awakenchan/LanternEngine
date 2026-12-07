// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>

#ifdef LANTERN_GX_TEXTURE_BIND_MUTANTS
namespace BbEngine::GxTextureBind {
inline int g_mutant = 0;
}
#define LANTERN_GX_TEXTURE_BIND_PICK(n, wrong, right) (::BbEngine::GxTextureBind::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_GX_TEXTURE_BIND_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::GxTextureBind {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr int kMutants = 26;

enum Mode : u8 { Off, On, Compare };

inline constexpr u32 kSlotBits = 12;
inline constexpr u32 kSlots = 1u << kSlotBits;
inline constexpr u32 kMaxImages = 16;
inline constexpr u32 kSharpWords = 4;
inline constexpr u8 kDepthView = 1, kArrayView = 2;

using Sharp = std::array<u64, kSharpWords>;

enum class State : u8 { Empty, Served, Refused };

struct Object {
    Sharp sharp{};
    u64 image_uid = 0;
    const void* backing = nullptr;
    u64 view = 0;
    u32 image_index = 0;
    u32 layout_version = 0;
    u32 layout = 0;
    u8 view_flags = 0;
    State state = State::Empty;
};

constexpr u8 ViewFlags(bool is_depth, bool is_array) {
    return u8((is_depth ? kDepthView : 0) | (is_array ? kArrayView : 0));
}

inline u32 SlotOf(u64 binding_hash) {
    return u32(binding_hash >> LANTERN_GX_TEXTURE_BIND_PICK(1, 0, 64 - kSlotBits)) & (kSlots - 1);
}

constexpr bool SameKey(const Object& object, const Sharp& sharp, u8 view_flags) {
    for (u32 i = 0; i < kSharpWords; ++i) {
        if (object.sharp[i] != sharp[i] && LANTERN_GX_TEXTURE_BIND_PICK(2, i != 0, true)) return false;
    }
    return LANTERN_GX_TEXTURE_BIND_PICK(3, true, object.view_flags == view_flags);
}

constexpr bool NullBinding(u64 address, bool format_invalid) {
    return address == 0 || LANTERN_GX_TEXTURE_BIND_PICK(4, false, format_invalid);
}

struct StageFacts {
    u32 images = 0;
    bool any_written = false;
    bool any_mip_override = false;
    bool sharps_known = false;
    bool on_helper = false;
    bool capture = false;
    bool revalidation = false;
};

constexpr bool StageEligible(const StageFacts& stage) {
    return stage.images > 0 && LANTERN_GX_TEXTURE_BIND_PICK(5, true, stage.images <= kMaxImages) &&
           LANTERN_GX_TEXTURE_BIND_PICK(6, true, !stage.any_written) && !stage.any_mip_override &&
           stage.sharps_known && !stage.on_helper && !stage.capture &&
           LANTERN_GX_TEXTURE_BIND_PICK(7, true, stage.revalidation);
}

inline bool PrefetchObjects(Mode stage_mode) {
    return stage_mode == LANTERN_GX_TEXTURE_BIND_PICK(25, Compare, On);
}

enum Miss : u8 { Served, NoObject, Refused, Gone, Moved, Layout, Stale, Target, General, Rebind, Proxy, Depth, Redirect, kMisses };
inline constexpr const char* kMissNames[kMisses] = {"served", "no object", "refused at settling", "image gone",
                                                    "backing moved", "layout moved", "not up to date", "render target",
                                                    "general layout forced", "rebind", "scene proxy", "depth association",
                                                    "upscaler redirect"};

inline constexpr u8 kStepReason[kMisses] = {0, 0, 1, 2, 2, 3, 4, 5, 5, 7, 6, 7, 6};

struct Now {
    bool key_same = false;
    State state = State::Empty;
    bool registered = false;
    bool same_backing = false;
    bool same_layout = false;
    bool up_to_date = false;
    bool target = false;
    bool force_general = false;
    bool rebind = false;
    bool proxy = false;
    bool depth = false;
    bool redirected = false;
};

constexpr Miss Judge(const Now& now) {
    if (!now.key_same || now.state == State::Empty) return NoObject;
    if (LANTERN_GX_TEXTURE_BIND_PICK(8, false, now.state == State::Refused)) return Refused;
    if (!now.registered) return Gone;
    if (LANTERN_GX_TEXTURE_BIND_PICK(9, false, !now.same_backing)) return Moved;
    if (LANTERN_GX_TEXTURE_BIND_PICK(10, false, !now.same_layout)) return Layout;
    if (LANTERN_GX_TEXTURE_BIND_PICK(11, false, !now.up_to_date)) return Stale;
    if (LANTERN_GX_TEXTURE_BIND_PICK(12, false, now.target)) return Target;
    if (now.force_general) return General;
    if (now.rebind) return Rebind;
    if (LANTERN_GX_TEXTURE_BIND_PICK(13, false, now.proxy)) return Proxy;
    if (now.depth) return Depth;
    if (now.redirected) return Redirect;
    return Served;
}

constexpr bool Unchanged(const Object& object, u64 uid, const void* backing, u32 layout_version) {
    return object.state != State::Empty && object.image_uid == uid && object.backing == backing &&
           LANTERN_GX_TEXTURE_BIND_PICK(14, true, object.layout_version == layout_version);
}

enum Refusal : u8 { Admitted, NullImage, NotExact, Storage, TargetUse, ProxyRead, UiReplaced, DepthRedirect, Redirected,
                    NotSettled, NotHeld, kRefusals };
inline constexpr const char* kRefusalNames[kRefusals] = {"admitted", "null image", "not an exact lookup", "storage",
                                                         "render target or general", "scene proxy", "4K menus replacement",
                                                         "depth redirect", "redirected view", "layout not settled",
                                                         "not held by its GX texture"};

struct Settle {
    bool null = false;
    bool exact = false;
    bool storage = false;
    bool target = false;
    bool force_general = false;
    bool proxy = false;
    bool ui = false;
    bool depth_redirect = false;
    bool own_view = false;
    bool redirected = false;
    bool settled = false;
    bool held = false;
};

constexpr Refusal Admit(const Settle& s) {
    if (s.null) return NullImage;
    if (LANTERN_GX_TEXTURE_BIND_PICK(15, false, !s.exact)) return NotExact;
    if (s.storage) return Storage;
    if (LANTERN_GX_TEXTURE_BIND_PICK(16, false, s.target) || s.force_general) return TargetUse;
    if (LANTERN_GX_TEXTURE_BIND_PICK(17, false, s.proxy)) return ProxyRead;
    if (s.ui) return UiReplaced;
    if (LANTERN_GX_TEXTURE_BIND_PICK(18, false, s.depth_redirect)) return DepthRedirect;
    if (!s.own_view || LANTERN_GX_TEXTURE_BIND_PICK(19, false, s.redirected)) return Redirected;
    if (LANTERN_GX_TEXTURE_BIND_PICK(20, false, !s.settled)) return NotSettled;
    if (LANTERN_GX_TEXTURE_BIND_PICK(21, false, !s.held)) return NotHeld;
    return Admitted;
}

constexpr bool StateMoved(std::size_t barriers_before, std::size_t barriers_after, std::size_t states_before,
                          std::size_t states_after, bool last_same) {
    return barriers_after != barriers_before ||
           LANTERN_GX_TEXTURE_BIND_PICK(22, false, states_after != states_before) || !last_same;
}

struct Bound {
    u64 view = 0;
    u32 layout = 0;
};

constexpr bool SameBinding(Bound object, Bound old, bool state_moved) {
    return object.view == old.view && LANTERN_GX_TEXTURE_BIND_PICK(23, true, object.layout == old.layout) &&
           LANTERN_GX_TEXTURE_BIND_PICK(24, true, !state_moved);
}

struct Tally {
    u64 stages = 0;
    u64 served = 0;
    u64 bindings_served = 0;
    u64 misses[kMisses]{};
    u64 refusals[kRefusals]{};
    u64 settled = 0;
    u64 checked = 0;
    u64 differ = 0;
};

constexpr Tally Since(const Tally& now, const Tally& shown) {
    Tally t;
    t.stages = now.stages - shown.stages;
    t.served = now.served - shown.served;
    t.bindings_served = now.bindings_served - shown.bindings_served;
    for (u32 m = 0; m < kMisses; ++m) t.misses[m] = now.misses[m] - shown.misses[m];
    for (u32 r = 0; r < kRefusals; ++r) t.refusals[r] = now.refusals[r] - shown.refusals[r];
    t.settled = now.settled - shown.settled;
    t.checked = now.checked - shown.checked;
    t.differ = now.differ - shown.differ;
    return t;
}

constexpr bool Suspect(const Tally& t, Mode mode) {
    if (t.stages > 0 && t.served == 0) return true;
    if (mode == Compare && t.served > 0 && t.checked == 0) return true;
    return mode == Compare && t.checked > 0 && t.differ == t.checked;
}

inline int Format(char* out, std::size_t room, const Tally& t, Mode mode, u64 frames) {
    std::size_t used = 0;
    const auto put = [&](const char* format, auto... args) {
        if (used >= room) return;
        const int n = std::snprintf(out + used, room - used, format, args...);
        if (n > 0) used += static_cast<std::size_t>(n);
    };
    const double per = frames ? 1.0 / double(frames) : 0.0;
    put("  GX texture binds (LANTERN_GX_TEXTURE_BIND=%d): stages %llu covered of %llu (%.1f and %.1f a frame), old path "
        "for %llu missed stages, %llu bindings from their objects; checked %llu, differ %llu; objects settled %llu; first miss:",
        int(mode), static_cast<unsigned long long>(t.served), static_cast<unsigned long long>(t.stages),
        double(t.served) * per, double(t.stages) * per,
        static_cast<unsigned long long>(t.stages - LANTERN_GX_TEXTURE_BIND_PICK(26, 0, t.served)),
        static_cast<unsigned long long>(t.bindings_served),
        static_cast<unsigned long long>(t.checked), static_cast<unsigned long long>(t.differ),
        static_cast<unsigned long long>(t.settled));
    for (u32 m = NoObject; m < kMisses; ++m) {
        if (t.misses[m]) put(" %s %llu;", kMissNames[m], static_cast<unsigned long long>(t.misses[m]));
    }
    put("%s", " refused:");
    for (u32 r = NullImage; r < kRefusals; ++r) {
        if (t.refusals[r]) put(" %s %llu;", kRefusalNames[r], static_cast<unsigned long long>(t.refusals[r]));
    }
    if (Suspect(t, mode)) put("%s", " INSTRUMENT SUSPECT");
    return static_cast<int>(used < room ? used : room - 1);
}
}
