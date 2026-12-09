// SPDX-License-Identifier: GPL-3.0-or-later
#include "gx_shader_store.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

namespace BbEngine::GxShaderStore {
namespace {
std::atomic<bool> g_on{false};
std::atomic<bool> g_compute{false};
constexpr std::size_t kPendingLimit = 8192;
std::mutex g_sink_mutex;
ComputeSink g_sink = nullptr;
std::vector<ComputeCreation> g_pending;
std::atomic<u64> g_pending_dropped{0};

void Deliver(ComputeCreation&& creation) {
    std::unique_lock lock(g_sink_mutex);
    if (const ComputeSink sink = g_sink) {
        lock.unlock();
        sink(std::move(creation));
        return;
    }
    if (g_pending.size() < kPendingLimit) g_pending.push_back(std::move(creation));
    else g_pending_dropped.fetch_add(1, std::memory_order_relaxed);
}
Ledger g_ledger;
std::atomic<u64> g_printed{~u64{0}};

u64 NowMs() {
    static const auto start = std::chrono::steady_clock::now();
    return u64(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
}

unsigned long long Sum(const u64* values, std::size_t count) {
    u64 total = 0;
    for (std::size_t i = 0; i < count; ++i) total += values[i];
    return total;
}
}

bool On() {
    return g_on.load(std::memory_order_relaxed);
}

bool ComputeOn() {
    return g_compute.load(std::memory_order_relaxed);
}

void Install(bool on, bool compute) {
    NowMs();
    g_compute.store(on && compute, std::memory_order_relaxed);
    g_on.store(on, std::memory_order_relaxed);
}

void SetComputeSink(ComputeSink sink) {
    std::vector<ComputeCreation> pending;
    {
        std::scoped_lock lock(g_sink_mutex);
        g_sink = sink;
        pending.swap(g_pending);
    }
    if (sink)
        for (ComputeCreation& creation : pending) sink(std::move(creation));
}

void NoteCreated(u64 container, u64 bytes, u64 object) {
    if (!On() || !container) return;
    const std::size_t size = bytes <= kMaxContainer ? std::size_t(bytes) : 0;
    const Created created = ReadContainer({reinterpret_cast<const u8*>(container), size});
    u64 code = 0;
    if (object) std::memcpy(&code, reinterpret_cast<const void*>(object + kObjectCode), sizeof code);
    const bool fresh = g_ledger.Note(created, code, NowMs());
    ComputeCreation creation;
    if (fresh && ComputeOn() && ComputeCreationOf({reinterpret_cast<const u8*>(container), size}, created, code, &creation))
        Deliver(std::move(creation));
}

void NoteTranslated(u32 hw_stage, u64 hash, u64 code) {
    if (!On()) return;
    g_ledger.Translated(StageOfHw(hw_stage), hash, code, NowMs());
}

void Print() {
    if (!On()) return;
    const Counts c = g_ledger.Snapshot();
    u64 firsts[kFirsts]{};
    for (std::size_t s = 0; s < kStages; ++s)
        for (std::size_t f = 0; f < kFirsts; ++f) firsts[f] += c.firsts[s][f];
    const u64 seen = Sum(c.reads, kReads) + Sum(firsts, kFirsts);
    if (g_printed.exchange(seen, std::memory_order_relaxed) == seen) return;
    std::printf("GX shader store: %llu created (vertex %llu, pixel %llu, compute %llu, other %llu), %llu programs, "
                "unread %llu (size %llu, no Shdr %llu, code outside %llu, no footer %llu); first translations %llu: "
                "created before %llu at the same code (vertex %llu, pixel %llu, compute %llu), %llu at other code, "
                "%llu as another stage, %llu never created; created ahead by under 1 s %llu, 1-10 s %llu, 10-60 s %llu, "
                "over 60 s %llu\n",
                Sum(c.created, kStages), static_cast<unsigned long long>(c.created[Vertex]),
                static_cast<unsigned long long>(c.created[Pixel]), static_cast<unsigned long long>(c.created[Compute]),
                static_cast<unsigned long long>(c.created[Other]), static_cast<unsigned long long>(c.distinct),
                Sum(c.reads + 1, kReads - 1), static_cast<unsigned long long>(c.reads[BadSize]),
                static_cast<unsigned long long>(c.reads[NoShdr]), static_cast<unsigned long long>(c.reads[CodeOutside]),
                static_cast<unsigned long long>(c.reads[NoFooter]), Sum(firsts, kFirsts),
                static_cast<unsigned long long>(firsts[SameCode]), static_cast<unsigned long long>(c.firsts[Vertex][SameCode]),
                static_cast<unsigned long long>(c.firsts[Pixel][SameCode]),
                static_cast<unsigned long long>(c.firsts[Compute][SameCode]), static_cast<unsigned long long>(firsts[OtherCode]),
                static_cast<unsigned long long>(firsts[OtherStage]), static_cast<unsigned long long>(firsts[NeverCreated]),
                static_cast<unsigned long long>(c.ahead[0]), static_cast<unsigned long long>(c.ahead[1]),
                static_cast<unsigned long long>(c.ahead[2]), static_cast<unsigned long long>(c.ahead[3]));
}
}
