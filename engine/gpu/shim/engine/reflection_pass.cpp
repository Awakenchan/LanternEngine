// SPDX-License-Identifier: GPL-3.0-or-later
#include "reflection_pass.h"
#include "engine_hooks.h"
#include "bbport_settings.h"
#include "video_core/renderer_vulkan/rt_reflect_rules.h"
#include <array>
#include <cstdio>
#include <span>

namespace BbEngine::ReflectionPass {
namespace {
namespace R = Vulkan::RtReflect;

using States = std::array<R::SiteState, R::PassSiteCount>;

States Read(const std::uint8_t* image, std::size_t size) {
    States states{};
    for (std::size_t i = 0; i < R::PassSiteCount; ++i) {
        const auto& site = R::PassSites[i];
        states[i] = image && site.offset <= size && site.bytes <= size - site.offset
                        ? R::Classify(site, std::span<const std::uint8_t>(image + site.offset, site.bytes))
                        : R::SiteState::Other;
    }
    return states;
}

void RestoreWritten(std::uint8_t* image, std::size_t size, const States& before) {
    const States now = Read(image, size);
    std::array<CodePatch, R::PassSiteCount> undo{};
    std::size_t count = 0;
    for (std::size_t i = 0; i < R::PassSiteCount; ++i) {
        if (before[i] != R::SiteState::Original || now[i] != R::SiteState::Patched) {
            continue;
        }
        const auto& site = R::PassSites[i];
        undo[count++] = {image, site.offset, std::span(site.patched).first(site.bytes),
                         std::span(site.original).first(site.bytes)};
    }
    if (count == 0) {
        return;
    }
    const WriteResult result = WriteCode(std::span<const CodePatch>(undo).first(count));
    std::printf("Engine: %zu reflection pass sites put back after a partial write: %s\n", count, Describe(result));
}
}

bool Install(std::uint8_t* image, std::size_t size) {
    auto& s = BbSettings::Get();
    const bool wanted = R::PassWanted(s.startup_rt_reflections, BbSettings::RayScene(s.startup_effects));
    if (!wanted) {
        return false;
    }
    if (const int unavailable = s.ray_unavailable.load(std::memory_order_relaxed);
        unavailable != BbSettings::RayAvailable && unavailable != BbSettings::RayStartOnly) {
        std::printf("Engine: game reflection pass not enabled for ray traced reflections: ray tracing is not "
                    "available on this GPU\n");
        return false;
    }
    const States states = Read(image, size);
    switch (R::Plan(wanted, states)) {
    case R::BootPlan::Leave:
        return false;
    case R::BootPlan::Refuse:
        std::printf("Engine: game reflection pass not enabled for ray traced reflections: its code differs from 1.09 "
                    "at a site this engine writes; the game stays as it is\n");
        return false;
    case R::BootPlan::AlreadyOn:
        s.reflection_pass_at_start.store(true, std::memory_order_relaxed);
        std::printf("Engine: game reflection pass already enabled by the Screen-space reflections patch; ray traced "
                    "reflections use it\n");
        return true;
    case R::BootPlan::Write:
        break;
    }
    std::array<CodePatch, R::PassSiteCount> patches{};
    std::size_t count = 0;
    for (std::size_t i = 0; i < R::PassSiteCount; ++i) {
        if (!R::WriteSite(states[i])) {
            continue;
        }
        const auto& site = R::PassSites[i];
        patches[count++] = {image, site.offset, std::span(site.original).first(site.bytes),
                            std::span(site.patched).first(site.bytes)};
    }
    const WriteResult result = WriteCode(std::span<const CodePatch>(patches).first(count));
    if (result != WriteResult::Applied) {
        std::printf("Engine: game reflection pass for ray traced reflections %s; the game stays as it is\n",
                    Describe(result));
        if (result == WriteResult::Unknown) {
            RestoreWritten(image, size, states);
        }
        return false;
    }
    s.reflection_pass_at_start.store(true, std::memory_order_relaxed);
    std::printf("Ray traced reflections: on (game reflection pass enabled at start, %zu sites written; the "
                "Screen-space reflections setting is unchanged)\n",
                count);
    return true;
}
}
