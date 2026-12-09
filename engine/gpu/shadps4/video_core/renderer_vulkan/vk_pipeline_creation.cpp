// SPDX-License-Identifier: GPL-3.0-or-later
#include "video_core/renderer_vulkan/vk_pipeline_creation.h"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include "common/logging/log.h"
#include "common/thread.h"
#include "lifter/bridge.h"

namespace Vulkan::CreationLift {
namespace {

enum class State : std::uint8_t { Lifting, Ready, Declined, Taken, Abandoned };

struct Entry {
    State state = State::Lifting;
    std::unique_ptr<Lifted> lifted;
};

struct Lifts {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<Creation> jobs;
    std::unordered_map<std::uint64_t, Entry> entries;
    Shader::Profile profile{};
    bool started = false;
};

Lifts& Get() {
    static auto* lifts = new Lifts();
    return *lifts;
}

std::atomic<std::uint64_t> g_queued{0}, g_lifted{0}, g_declined[3]{}, g_took[4]{}, g_adopted{0}, g_refused{0};
std::atomic<std::uint64_t> g_used{0}, g_other{0}, g_wasted{0};
std::atomic<int> g_logged{0};
std::atomic<std::uint64_t> g_printed{~std::uint64_t{0}};

enum Decline { ByContainer, ByPrediction, ByLift };

std::unique_ptr<Lifted> LiftOne(Creation& creation, const Shader::Profile& profile, Decline* decline, std::string* why) {
    auto out = std::make_unique<Lifted>();
    out->code = std::move(creation.code);
    if (creation.code_words == 0 || creation.code_words > out->code.size()) {
        *decline = ByContainer;
        *why = "code length";
        return {};
    }
    const std::span<const std::uint32_t> code{out->code.data(), creation.code_words};
    const Shader::ShaderParams params{.user_data = out->user_data, .code = code, .hash = creation.hash};
    out->info = Shader::Info(Shader::HwStage::Compute, Shader::SwStage::Compute, params);
    out->runtime.Initialize(Shader::HwStage::Compute, Shader::SwStage::Compute);
    FillCompute(out->runtime, ProgramOf(creation.stage));
    *why = Lifter::ContainerInfo(out->info, out->runtime, profile, code, Lifter::GuestFacts(code));
    if (!why->empty()) {
        *decline = ByContainer;
        return {};
    }
    if (!Predict(out->info)) {
        *decline = ByPrediction;
        *why = "a sharp outside the flat table";
        return {};
    }
    auto lifted = Lifter::LiftContainer(out->info, out->runtime, profile, Shader::Backend::Bindings{}, code);
    if (!lifted.ok()) {
        *decline = ByLift;
        *why = "lift: " + lifted.decline;
        return {};
    }
    out->info.uses_tone_curve = lifted.uses_tone_curve;
    out->spv = std::move(lifted.spirv);
    return out;
}

void Work() {
    Common::SetCurrentThreadName("bb:ComputeLift");
    Lifts& lifts = Get();
    for (;;) {
        Creation creation;
        Shader::Profile profile;
        {
            std::unique_lock lock(lifts.mutex);
            lifts.cv.wait(lock, [&] { return !lifts.jobs.empty(); });
            creation = std::move(lifts.jobs.front());
            lifts.jobs.pop_front();
            profile = lifts.profile;
        }
        Decline decline = ByLift;
        std::string why;
        std::unique_ptr<Lifted> lifted = LiftOne(creation, profile, &decline, &why);
        if (lifted) g_lifted.fetch_add(1, std::memory_order_relaxed);
        else g_declined[decline].fetch_add(1, std::memory_order_relaxed);
        if (!lifted && g_logged.fetch_add(1, std::memory_order_relaxed) < 16)
            LOG_INFO(Render_Vulkan, "Compute lift at creation declined {:#x}: {}", creation.hash, why);
        std::scoped_lock lock(lifts.mutex);
        Entry& entry = lifts.entries[creation.hash];
        if (entry.state == State::Abandoned) {
            g_wasted.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        entry.state = lifted ? State::Ready : State::Declined;
        entry.lifted = std::move(lifted);
    }
}

}

bool Predict(Shader::Info& info) {
    info.flattened_ud_buf.assign(info.srt_info.flattened_bufsize_dw, 0);
    for (const auto& buffer : info.buffers) {
        if (buffer.buffer_type != Shader::BufferType::Guest) continue;
        if (!Place(info.flattened_ud_buf, buffer.sharp_fetch, PredictedBuffer(buffer.is_formatted), Shader::UNKNOWN_LOCATION))
            return false;
    }
    for (const auto& image : info.images) {
        if (!Place(info.flattened_ud_buf, image.sharp_fetch, PredictedImage(image.is_depth, image.is_array), Shader::UNKNOWN_LOCATION))
            return false;
    }
    return true;
}

void Start(const Shader::Profile& profile) {
    Lifts& lifts = Get();
    std::scoped_lock lock(lifts.mutex);
    lifts.profile = profile;
    if (lifts.started) return;
    lifts.started = true;
    std::thread(Work).detach();
}

void Queue(Creation&& creation) {
    Lifts& lifts = Get();
    {
        std::scoped_lock lock(lifts.mutex);
        if (!lifts.entries.try_emplace(creation.hash).second) return;
        lifts.jobs.push_back(std::move(creation));
    }
    g_queued.fetch_add(1, std::memory_order_relaxed);
    lifts.cv.notify_one();
}

Took Take(std::uint64_t hash, std::unique_ptr<Lifted>* out) {
    Lifts& lifts = Get();
    Took took = Took::Never;
    {
        std::scoped_lock lock(lifts.mutex);
        const auto at = lifts.entries.find(hash);
        if (at != lifts.entries.end()) {
            Entry& entry = at->second;
            switch (entry.state) {
            case State::Ready:
                *out = std::move(entry.lifted);
                entry.state = State::Taken;
                took = Took::Ready;
                break;
            case State::Lifting:
                entry.state = State::Abandoned;
                took = Took::Lifting;
                break;
            case State::Declined:
                entry.state = State::Taken;
                took = Took::Declined;
                break;
            default:
                return Took::Never;
            }
        }
    }
    g_took[std::size_t(took)].fetch_add(1, std::memory_order_relaxed);
    return took;
}

void NoteAdopted(bool adopted) {
    (adopted ? g_adopted : g_refused).fetch_add(1, std::memory_order_relaxed);
}

void NoteFirstDispatch(bool used) {
    (used ? g_used : g_other).fetch_add(1, std::memory_order_relaxed);
}

void Print() {
    const std::uint64_t queued = g_queued.load(std::memory_order_relaxed);
    if (!queued) return;
    const auto n = [](const std::atomic<std::uint64_t>& value) {
        return static_cast<unsigned long long>(value.load(std::memory_order_relaxed));
    };
    const std::uint64_t seen = queued + n(g_lifted) + n(g_took[0]) + n(g_took[1]) + n(g_took[2]) + n(g_took[3]) + n(g_used) + n(g_other);
    if (g_printed.exchange(seen, std::memory_order_relaxed) == seen) return;
    std::printf("GX compute lift: %llu queued at creation, %llu lifted, declined %llu (container %llu, prediction %llu, lift %llu); "
                "first dispatches: %llu adopted (%llu refused as effect shaders), %llu still lifting, %llu declined, %llu never created; "
                "adopted programs: %llu used the creation's module, %llu needed another permutation; %llu lifts finished unused\n",
                static_cast<unsigned long long>(queued), n(g_lifted), n(g_declined[0]) + n(g_declined[1]) + n(g_declined[2]),
                n(g_declined[0]), n(g_declined[1]), n(g_declined[2]), n(g_adopted), n(g_refused), n(g_took[1]), n(g_took[2]),
                n(g_took[3]), n(g_used), n(g_other), n(g_wasted));
}

}
