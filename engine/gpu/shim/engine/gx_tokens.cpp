// SPDX-License-Identifier: GPL-3.0-or-later
#include "gx_tokens_hooks.h"
#include "../lantern_switches.h"
#include "batch.h"
#include "engine_state.h"
#include "gx_trace.h"
#include "proof_box.h"

#include <chrono>
#include <cstdio>
#include <memory>

namespace BbEngine::GxTokens {
namespace {
constexpr std::size_t kContextCommands = 0x10, kCommandEnd = 0x8, kCommandCursor = 0x10;
constexpr u64 kFlushEvery = 256;
constexpr auto kReportEvery = std::chrono::seconds(10);

std::atomic<bool> g_writing{false};
std::atomic<bool> g_stopped_logged{false};
std::atomic<u64> g_next_id{1};
std::unique_ptr<Slot[]> g_ring;
std::array<std::atomic<u64>, kCountWords> g_totals{};
std::atomic<long long> g_last_report{0};
Batch::Step* g_step = nullptr;
Mode g_mode = Mode::Off;

struct Writer {
    IdBlock ids;
    bool open = false;
    u64 id = 0;
    Counts counts;
    u64 unflushed = 0;
};
thread_local Writer t_writer;

struct Reader {
    Pending pending;
    Counts counts;
    u64 unflushed = 0;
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
    char line[1536];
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
}

void Start(bool records_on) {
    static std::atomic<bool> started{false};
    if (started.exchange(true, std::memory_order_relaxed)) return;
    g_mode = ModeOf(static_cast<int>(Lantern::Switches::Get().gx_tokens));
    if (g_mode == Mode::Off) return;
    if (g_mode == Mode::On) {
        host_log("GX tokens: LANTERN_GX_TOKENS=1 is not built yet; nothing is written (=2 compares the token ring with the record address lookup)");
        g_mode = Mode::Off;
        return;
    }
    if (!records_on) {
        host_log("GX tokens off: they need GX records (LANTERN_GX_RECORDS=1, 2 or 3)");
        g_mode = Mode::Off;
        return;
    }
    if (static_cast<int>(Lantern::Switches::Get().gx_body) != 0) {
        host_log("GX tokens off: LANTERN_GX_BODY writes its own tokens; run one of the two");
        g_mode = Mode::Off;
        return;
    }
    g_ring = std::make_unique<Slot[]>(kRingSlots);
    g_step = Batch::Register("gx-tokens (token id ring vs the record address lookup)", Batch::Compare);
    Batch::Box(g_step);
    g_writing.store(true, std::memory_order_release);
    host_log("GX tokens: on (LANTERN_GX_TOKENS=2), each GX draw with a record writes a %u-dword NOP token with a 64-bit id at its "
             "method's entry; its record goes into a ring of %llu slots, and stage A takes it by id and compares it with the "
             "record the address lookup takes",
             kTokenWords, static_cast<unsigned long long>(kRingSlots));
}

bool Writing() {
    if (!g_writing.load(std::memory_order_relaxed)) return false;
    if (!ProofBox::Closed()) return true;
    if (!g_stopped_logged.exchange(true, std::memory_order_relaxed)) {
        std::printf("GX tokens: compare window closed, no more tokens\n");
        Report(0.0);
    }
    return false;
}

void Enter(std::uint64_t context) {
    Writer& w = t_writer;
    if (w.open) ++w.counts.unstamped;
    w.open = false;
    ++w.counts.draws;
    if (GxTrace::On()) {
        ++w.counts.trace;
        Settle(w.counts, w.unflushed);
        return;
    }
    const u64 commands = context + kContextCommands;
    const u64 cursor = Peek<u64>(commands + kCommandCursor), end = Peek<u64>(commands + kCommandEnd);
    if (!Room(cursor, end)) {
        ++w.counts.no_room;
        Settle(w.counts, w.unflushed);
        return;
    }
    const u64 id = NextId(w.ids, g_next_id);
    const auto token = Token(id);
    std::memcpy(reinterpret_cast<void*>(cursor), token.data(), sizeof token);
    Poke<u64>(commands + kCommandCursor, cursor + sizeof token);
    ++w.counts.tokens;
    w.open = true;
    w.id = id;
}

void AtStamp(std::uint64_t record_address, std::uint64_t record, std::uint64_t sequence) {
    Writer& w = t_writer;
    if (!w.open) return;
    w.open = false;
    Packed packed;
    packed.record = record;
    packed.sequence = sequence;
    if (!BbNativeCalls::DecodeRecordNop(reinterpret_cast<const u32*>(record_address), packed.draw)) {
        ++w.counts.unstamped;
        Settle(w.counts, w.unflushed);
        return;
    }
    Slot& slot = SlotOf(w.id);
    if (!Claim(slot)) {
        ++w.counts.held;
        Settle(w.counts, w.unflushed);
        return;
    }
    Publish(slot, w.id, packed);
    ++w.counts.published;
    Settle(w.counts, w.unflushed);
}

bool StageAWanted() {
    return ModeOf(static_cast<int>(Lantern::Switches::Get().gx_tokens)) == Mode::Compare && static_cast<int>(Lantern::Switches::Get().gx_body) == 0;
}

void StageAPacket(const std::uint32_t* packet) {
    if (!g_ring) return;
    const u32 count = ((packet[0] >> 16) & 0x3fff) + 2;
    const std::span<const u32> words(packet, count);
    if (!IsToken(words)) return;
    Reader& r = t_reader;
    const u64 id = IdOf(words);
    Packed packed;
    const Lookup lookup = Take(SlotOf(id), id, packed);
    OnToken(r.pending, r.counts, lookup, packed);
}

void AtRecord(bool asked, std::uint64_t record, std::uint64_t sequence, const BbNativeCalls::DrawRecord& drawn) {
    if (!g_ring) return;
    Reader& r = t_reader;
    const Proof proof = OnRecord(r.pending, r.counts, Old{asked, record, sequence}, drawn);
    if (proof != Proof::Unjudged && g_step) Batch::Note(g_step, proof == Proof::Same);
    Settle(r.counts, r.unflushed);
}

void StageAEnd() {
    if (!g_ring) return;
    Reader& r = t_reader;
    OnEnd(r.pending, r.counts);
}
}
