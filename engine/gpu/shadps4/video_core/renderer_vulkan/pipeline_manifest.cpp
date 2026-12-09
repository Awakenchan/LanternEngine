// SPDX-License-Identifier: GPL-3.0-or-later
#include "video_core/renderer_vulkan/pipeline_manifest.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <numeric>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sstream>
#include <system_error>
#include <thread>
#include "common/assert.h"
#include "lantern_switches.h"
#include "video_core/cache_storage.h"

namespace Vulkan::PipelineManifest {
namespace {

inline constexpr std::uint32_t kSaveEvery = 64;
inline constexpr const char* kFileName = "pipeline-manifest.txt";

struct State {
    std::mutex mutex;
    std::mutex file_mutex;
    Book book;
    Plan plan;
    std::filesystem::path file;
    bool open = false;
    bool saving = false;
    std::uint32_t unsaved = 0;
    std::uint64_t generation = 0;
    std::uint64_t written = 0;
};

State& Get() {
    static auto* state = new State();
    return *state;
}

std::atomic<std::uint64_t> g_taken_built{0}, g_taken_new{0}, g_printed{0};

bool WriteFile(const std::filesystem::path& file, const std::string& text, std::uint64_t generation) {
    auto& state = Get();
    std::scoped_lock lock(state.file_mutex);
    if (generation <= state.written) {
        return true;
    }
    std::filesystem::path temporary = file;
    temporary += ".tmp";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (!out) {
            return false;
        }
    }
    std::error_code error;
    std::filesystem::rename(temporary, file, error);
    if (error) {
        std::filesystem::remove(temporary, error);
        return false;
    }
    state.written = generation;
    return true;
}

void SaveSoon() {
    auto& state = Get();
    std::filesystem::path file;
    std::string text;
    std::uint64_t generation = 0;
    {
        std::scoped_lock lock(state.mutex);
        if (!state.open || state.saving || state.unsaved < kSaveEvery) {
            return;
        }
        state.saving = true;
        state.unsaved = 0;
        file = state.file;
        text = Write(state.book);
        generation = ++state.generation;
    }
    std::thread([file = std::move(file), text = std::move(text), generation] {
        const bool written = WriteFile(file, text, generation);
        auto& state = Get();
        std::scoped_lock lock(state.mutex);
        state.saving = false;
        if (!written) {
            std::printf("Pipeline manifest: cannot write %s; kept in memory until the exit\n", file.string().c_str());
        }
    }).detach();
}

}

bool On() {
    static const bool on = Lantern::Switches::Get().pipeline_manifest;
    return on;
}

void Begin(const std::filesystem::path& folder, const std::vector<std::string>& names) {
    if (!On() || folder.empty()) {
        return;
    }
    auto& state = Get();
    std::scoped_lock lock(state.mutex);
    state.file = folder / kFileName;
    Book book;
    bool read = false;
    if (std::ifstream in{state.file, std::ios::binary}; in) {
        const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        read = Read(text, book);
        if (!read) {
            std::printf("Pipeline manifest: %s is not readable; started again\n", state.file.string().c_str());
            book = {};
        }
    }
    state.plan = MakePlan(book, names);
    state.book = std::move(book);
    state.open = true;
    std::printf("Pipeline manifest: start %u; %zu cached pipelines kept, %zu left out (%zu without a draw for %u "
                "starts, %zu past %zu), %zu without a record yet (LANTERN_PIPELINE_MANIFEST=1)\n",
                state.plan.run, state.plan.kept, state.plan.drop.size(), state.plan.idle, kIdleRuns,
                state.plan.over_cap, kMaxEntries, state.plan.adopted);
    std::fflush(stdout);
}

bool Drop(const std::string& name) {
    if (!On()) {
        return false;
    }
    auto& state = Get();
    std::scoped_lock lock(state.mutex);
    return state.open && state.plan.drop.contains(name);
}

namespace {

struct BackgroundRun {
    std::mutex mutex;
    std::fstream guard;
    std::filesystem::path guard_path;
    std::size_t guard_size = 0;
    std::vector<std::string> building;
    std::atomic<std::size_t> left{0};
    std::chrono::steady_clock::time_point start;

    void Write() {
        if (!guard.is_open()) {
            return;
        }
        std::string text;
        for (const auto& name : building) {
            text += name;
            text += '\n';
        }
        const std::size_t size = text.size();
        text.resize(std::max(size, guard_size), ' ');
        guard_size = size;
        guard.seekp(0);
        guard << text;
        guard.flush();
    }
};

}

std::uint32_t Background(WarmupJobs& batch, const std::vector<const std::string*>& names, bool clean,
                         std::fstream& guard, const std::filesystem::path& guard_path, std::size_t guard_size) {
    if (!On() || !clean || batch.jobs.empty() || batch.owners.size() != batch.jobs.size() ||
        names.size() != batch.jobs.size()) {
        return 0;
    }
    std::vector<std::size_t> order(batch.jobs.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    {
        auto& state = Get();
        std::scoped_lock lock(state.mutex);
        if (!state.open) {
            return 0;
        }
        std::vector<Rank> ranks(names.size());
        for (std::size_t i = 0; i < names.size(); ++i) {
            ranks[i] = RankOf(state.book, *names[i]);
        }
        std::stable_sort(order.begin(), order.end(),
                         [&ranks](std::size_t a, std::size_t b) { return Before(ranks[a], ranks[b]); });
    }
    auto shared = std::make_shared<BackgroundRun>();
    shared->guard.swap(guard);
    shared->guard_path = guard_path;
    shared->guard_size = guard_size;
    shared->Write();
    shared->left.store(order.size());
    shared->start = std::chrono::steady_clock::now();
    const auto queued = static_cast<std::uint32_t>(order.size());
    for (const std::size_t i : order) {
        SubmitBackgroundPipelineJob(batch.owners[i], [shared, job = std::move(batch.jobs[i]), name = *names[i]] {
            {
                std::scoped_lock lock(shared->mutex);
                shared->building.push_back(name);
                shared->Write();
            }
            if (!job()) {
                Storage::DataBase::Instance().Remove(Storage::BlobType::PipelineKey, name);
                std::printf("GPU cache: the GPU driver refused cached pipeline %s built in the background; its "
                            "record is removed\n",
                            name.c_str());
                std::fflush(stdout);
                ASSERT_MSG(false, "the GPU driver refused cached pipeline {}", name);
            }
            std::scoped_lock lock(shared->mutex);
            shared->building.erase(std::find(shared->building.begin(), shared->building.end(), name));
            shared->Write();
            if (shared->left.fetch_sub(1) != 1) {
                return;
            }
            if (shared->guard.is_open()) {
                shared->guard.close();
                std::error_code ignored;
                std::filesystem::remove(shared->guard_path, ignored);
            }
            std::printf("Pipeline manifest: the start's cached pipelines built in the background in %.1f s\n",
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - shared->start).count());
            std::fflush(stdout);
        });
    }
    batch.jobs.clear();
    batch.owners.clear();
    std::printf("Pipeline manifest: %u cached pipelines go to %u background threads, the last start's first in "
                "the order its draws took them; a draw that needs one first builds it itself\n",
                queued, BackgroundPipelineThreads());
    std::fflush(stdout);
    return queued;
}

bool First(const Pipeline& pipeline) {
    return On() && !pipeline.manifest_taken.load(std::memory_order_relaxed) &&
           !pipeline.manifest_taken.exchange(true, std::memory_order_relaxed);
}

void Taken(char kind, std::uint64_t hash, bool created) {
    char name[kNameChars + 1];
    std::snprintf(name, sizeof(name), "%c_0x%016llx", kind, static_cast<unsigned long long>(hash));
    (created ? g_taken_new : g_taken_built).fetch_add(1, std::memory_order_relaxed);
    auto& state = Get();
    {
        std::scoped_lock lock(state.mutex);
        if (!state.open) {
            return;
        }
        Take(state.book, name);
        ++state.unsaved;
    }
    SaveSoon();
}

void Save() {
    auto& state = Get();
    std::filesystem::path file;
    std::string text;
    std::uint64_t generation = 0;
    {
        std::scoped_lock lock(state.mutex);
        if (!state.open) {
            return;
        }
        file = state.file;
        text = Write(state.book);
        state.unsaved = 0;
        generation = ++state.generation;
    }
    if (!WriteFile(file, text, generation)) {
        std::printf("Pipeline manifest: cannot write %s\n", file.string().c_str());
    }
}

void Print() {
    if (!On()) {
        return;
    }
    const std::uint64_t built = g_taken_built.load(std::memory_order_relaxed);
    const std::uint64_t created = g_taken_new.load(std::memory_order_relaxed);
    if (g_printed.exchange(built + created, std::memory_order_relaxed) == built + created) {
        return;
    }
    auto& state = Get();
    std::scoped_lock lock(state.mutex);
    std::printf("Pipeline manifest: start %u; draws took %llu of the %zu pipelines built at the start, %llu new in "
                "play; %zu recorded\n",
                state.plan.run, static_cast<unsigned long long>(built), state.plan.kept,
                static_cast<unsigned long long>(created), state.book.entries.size());
}

}
