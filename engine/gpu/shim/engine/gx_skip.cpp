// SPDX-License-Identifier: GPL-3.0-or-later
#include "gx_skip_hooks.h"
#include "../lantern_switches.h"
#include "batch.h"
#include "engine_state.h"
#include "gx_trace.h"
#include "proof_box.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>

namespace BbEngine::GxSkip {
namespace {
constexpr std::size_t kContextCommands = 0x10, kCommandEnd = 0x8, kCommandCursor = 0x10;
constexpr u64 kFlushEvery = 256;
constexpr auto kReportEvery = std::chrono::seconds(10);

std::atomic<bool> g_writing{false};
std::atomic<bool> g_stopped_logged{false};
std::atomic<bool> g_loss_logged{false};
std::atomic<bool> g_difference_logged{false};
std::atomic<bool> g_draw_logged{false};
std::atomic<u64> g_next_id{1};
std::unique_ptr<Slot[]> g_ring;
std::array<std::atomic<u64>, kCountWords> g_totals{};
std::atomic<long long> g_last_report{0};
Batch::Step* g_step = nullptr;
Mode g_mode = Mode::Off;

using Values = std::array<Value, GxWhole::kMaxValues>;

struct Writer {
    GxTokens::IdBlock ids;
    Counts counts;
    u64 unflushed = 0;
    std::unique_ptr<Values> scratch;
};
thread_local Writer t_writer;

struct Reader {
    Window window;
    Counts counts;
    u64 unflushed = 0;
    u64 judged = 0;
    std::unique_ptr<Values> scratch;
    std::unique_ptr<Words::Cover> cover;
    std::unique_ptr<GxWhole::Counts> compare;
};
thread_local Reader t_reader;

template <typename T> T Peek(u64 address) {
    T value{};
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof value);
    return value;
}

template <typename T> void Poke(u64 address, T value) {
    std::memcpy(reinterpret_cast<void*>(address), &value, sizeof value);
}

Counts Totals() {
    u64 words[kCountWords];
    for (std::size_t i = 0; i < kCountWords; ++i) words[i] = g_totals[i].load(std::memory_order_relaxed);
    Counts c;
    std::memcpy(&c, words, sizeof c);
    return c;
}

long long NowSeconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void Report(double seconds) {
    char line[3072];
    FormatLine(line, sizeof line, g_mode, Totals(), seconds);
    std::printf("%s\n", line);
}

void MaybeReport() {
    const long long now = NowSeconds();
    long long last = g_last_report.load(std::memory_order_relaxed);
    if (last == 0) {
        g_last_report.compare_exchange_strong(last, now, std::memory_order_relaxed);
        return;
    }
    if (now - last < kReportEvery.count()) return;
    if (!g_last_report.compare_exchange_strong(last, now, std::memory_order_relaxed)) return;
    Report(double(now - last));
}

void Settle(Counts& counts, u64& unflushed) {
    if (++unflushed < kFlushEvery) return;
    unflushed = 0;
    u64 words[kCountWords];
    std::memcpy(words, &counts, sizeof words);
    for (std::size_t i = 0; i < kCountWords; ++i) {
        if (words[i]) g_totals[i].fetch_add(words[i], std::memory_order_relaxed);
    }
    counts = {};
    MaybeReport();
}

Slot& SlotOf(u64 id) {
    return g_ring[SlotIndex(id)];
}

Reader& StartedReader() {
    Reader& r = t_reader;
    if (!r.scratch) {
        r.scratch = std::make_unique<Values>();
        r.cover = std::make_unique<Words::Cover>();
        r.compare = std::make_unique<GxWhole::Counts>();
    }
    return r;
}
}

void Start(bool records_on) {
    static std::atomic<bool> started{false};
    if (started.exchange(true, std::memory_order_relaxed)) return;
    g_mode = ModeOf(static_cast<int>(Lantern::Switches::Get().gx_skip));
    if (g_mode == Mode::Off) return;
    if (g_mode == Mode::On) {
        host_log("GX skip: LANTERN_GX_SKIP=1 is not built: stage A cannot draw a token from its call record yet (it draws from the "
                 "registers, and the skipped commit writes the programs, user data and vertex table there); nothing is skipped, "
                 "=2 runs the shadow");
        g_mode = Mode::Off;
        return;
    }
    if (!records_on) {
        host_log("GX skip off: it needs GX records (LANTERN_GX_RECORDS=1, 2 or 3)");
        g_mode = Mode::Off;
        return;
    }
    if (static_cast<int>(Lantern::Switches::Get().gx_body) != 0 || static_cast<int>(Lantern::Switches::Get().gx_tokens) != 0) {
        host_log("GX skip off: LANTERN_GX_BODY or LANTERN_GX_TOKENS writes its own tokens at the same entry; run one of them");
        g_mode = Mode::Off;
        return;
    }
    g_ring = std::make_unique<Slot[]>(kRingSlots);
    g_step = Batch::Register("gx-skip (call record vs the whole method's registers)", Batch::Compare);
    Batch::Box(g_step);
    g_writing.store(true, std::memory_order_release);
    host_log("GX skip shadow: on (LANTERN_GX_SKIP=2), each GX draw that passes the gate writes a %u-dword NOP token with a 64-bit id "
             "at its method's entry and its call record (%zu bytes) goes into a ring of %llu slots; the whole method still runs, "
             "and stage A compares what the skip would have produced with the registers at the draw",
             kTokenWords, sizeof(Call), static_cast<unsigned long long>(kRingSlots));
}

bool Shadowing() {
    if (!g_writing.load(std::memory_order_relaxed)) return false;
    if (!ProofBox::Closed()) return true;
    if (!g_stopped_logged.exchange(true, std::memory_order_relaxed)) {
        std::printf("GX skip shadow: compare window closed, no more tokens\n");
        Report(0.0);
    }
    return false;
}

void Enter(std::uint64_t context, Gate gate, Call& call) {
    Writer& w = t_writer;
    ++w.counts.draws;
    const u64 commands = context + kContextCommands;
    if (gate == Gate::Take) {
        const u64 cursor = Peek<u64>(commands + kCommandCursor), end = Peek<u64>(commands + kCommandEnd);
        if (!GxTokens::Room(cursor, end)) gate = Gate::NoRoom;
    }
    if (gate != Gate::Take) {
        ++w.counts.gates[static_cast<u32>(gate)];
        Settle(w.counts, w.unflushed);
        return;
    }
    if (!w.scratch) w.scratch = std::make_unique<Values>();
    Seal(call, std::span<Value, GxWhole::kMaxValues>(*w.scratch));
    const u64 cursor = Peek<u64>(commands + kCommandCursor);
    const u64 id = GxTokens::NextId(w.ids, g_next_id);
    const auto token = Token(id);
    std::memcpy(reinterpret_cast<void*>(cursor), token.data(), sizeof token);
    Poke<u64>(commands + kCommandCursor, cursor + sizeof token);
    ++w.counts.tokens;
    ++w.counts.gates[0];
    w.counts.clear_due += call.clear_due;
    Slot& slot = SlotOf(id);
    if (!Claim(slot)) {
        ++w.counts.held;
        Settle(w.counts, w.unflushed);
        return;
    }
    Publish(slot, id, call);
    ++w.counts.published;
    Settle(w.counts, w.unflushed);
}

bool StageAWanted() {
    return ModeOf(static_cast<int>(Lantern::Switches::Get().gx_skip)) == Mode::Shadow &&
           static_cast<int>(Lantern::Switches::Get().gx_body) == 0 && static_cast<int>(Lantern::Switches::Get().gx_tokens) == 0;
}

void StageAPacket(const std::uint32_t* packet, std::span<const std::uint32_t> file, std::uint32_t compute_words, bool draw) {
    if (!g_ring) return;
    if ((packet[0] >> 30) != 3) return;
    const u32 count = ((packet[0] >> 16) & 0x3fff) + 2;
    const std::span<const u32> words(packet, count);
    Reader& r = StartedReader();
    if (IsToken(words)) {
        const u64 id = IdOf(words);
        Call call;
        const Lookup lookup = Take(SlotOf(id), id, call);
        OnToken(r.window, r.counts, lookup, call, std::span<Value, GxWhole::kMaxValues>(*r.scratch), *r.cover);
        return;
    }
    if (draw) return;
    NotePacket(r.window, *r.cover, words, file, compute_words);
}

void AtDraw(std::span<const std::uint32_t> file, const BbNativeCalls::DrawRecord& drawn) {
    if (!g_ring) return;
    Reader& r = StartedReader();
    Window& w = r.window;
    if (!w.open) return;
    if (w.lookup == Lookup::Taken && w.call.clear_due && !SameDraw(w.call.draw, drawn, file)) {
        ++w.inner_draws;
        return;
    }
    const std::span<const Value> values(r.scratch->data(), w.values);
    const Judged j = Judge(w, file, values, drawn, *r.compare);
    ++r.judged;
    if (j.verdict == Verdict::Lost && !g_loss_logged.exchange(true, std::memory_order_relaxed)) {
        char line[512];
        FormatLoss(line, sizeof line, w.first_loss, r.judged);
        std::printf("%s\n", line);
    }
    if (j.verdict == Verdict::ValuesDiffer && !g_difference_logged.exchange(true, std::memory_order_relaxed)) {
        char line[512];
        FormatDifference(line, sizeof line, j.first, r.judged);
        std::printf("%s\n", line);
    }
    if (j.verdict == Verdict::DrawDiffers && !g_draw_logged.exchange(true, std::memory_order_relaxed)) {
        std::printf("GX skip: first draw that differs at judged draw %llu: call kind %u count %u offset %u base %u instances %u "
                    "flags %u predicate %u, drawn kind %u count %u offset %u base %u instances %u flags %u predicate %u\n",
                    static_cast<unsigned long long>(r.judged), w.call.draw.kind, w.call.draw.index_count, w.call.draw.index_offset,
                    w.call.draw.base_vertex, w.call.draw.instances, w.call.draw.flags, w.call.draw.predicate, drawn.kind,
                    drawn.index_count, drawn.index_offset, drawn.base_vertex, drawn.instances, drawn.flags, drawn.predicate);
    }
    const Proof proof = OnDraw(w, r.counts, j);
    if (proof != Proof::Unjudged && g_step) Batch::Note(g_step, proof == Proof::Same);
    Settle(r.counts, r.unflushed);
}

void StageAEnd() {
    if (!g_ring) return;
    Reader& r = StartedReader();
    OnEnd(r.window, r.counts);
}
}
