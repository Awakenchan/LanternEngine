// SPDX-License-Identifier: GPL-3.0-or-later
#include "gx_copy_tokens_hooks.h"
#include "../lantern_switches.h"
#include "batch.h"
#include "engine_hooks.h"
#include "engine_state.h"
#include "hook_entries.h"
#include "proof_box.h"

#include <chrono>
#include <cstdio>
#include <memory>

namespace BbEngine::GxCopyTokens {
namespace {
constexpr std::size_t kCopyBuffer = 0x26b2670, kFillPrimitive = 0x26b5380;
constexpr u64 kContextCommands = 0x10, kCommandEnd = 0x8, kCommandCursor = 0x10, kResourceMemory = 0x8;
constexpr u64 kFlushEvery = 256;
constexpr int kDifferLogs = 24;
constexpr auto kReportEvery = std::chrono::seconds(10);

std::atomic<bool> g_writing{false};
std::atomic<bool> g_stopped_logged{false};
std::atomic<u64> g_next_id{1};
std::unique_ptr<Slot[]> g_ring;
std::array<std::atomic<u64>, kCountWords> g_totals{};
std::atomic<long long> g_last_report{0};
std::atomic<int> g_differ_logs{0};
Batch::Step* g_step = nullptr;
Mode g_mode = Mode::Off;
u64 g_image = 0;

struct Writer {
    IdBlock ids;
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

bool Writing() {
    if (!g_writing.load(std::memory_order_relaxed)) return false;
    if (!ProofBox::Closed()) return true;
    if (!g_stopped_logged.exchange(true, std::memory_order_relaxed)) {
        std::printf("GX copy tokens: compare window closed, no more tokens\n");
        Report(0.0);
    }
    return false;
}

void Emit(u64 commands, const Record& record) {
    Writer& w = t_writer;
    const u64 cursor = Peek<u64>(commands + kCommandCursor), end = Peek<u64>(commands + kCommandEnd);
    if (!Room(cursor, end)) {
        ++w.counts.no_room;
        return;
    }
    const u64 id = NextId(w.ids, g_next_id);
    Slot& slot = g_ring[SlotIndex(id)];
    if (!Claim(slot)) {
        ++w.counts.held;
        return;
    }
    Publish(slot, id, record);
    ++w.counts.published;
    const auto token = Token(id);
    std::memcpy(reinterpret_cast<void*>(cursor), token.data(), sizeof token);
    const u64 next = cursor + sizeof token;
    std::memcpy(reinterpret_cast<void*>(commands + kCommandCursor), &next, sizeof next);
    ++w.counts.tokens;
}

u64 CallerOf(const std::uint64_t* saved) {
    return saved[Saved::kEntryReturn] - g_image;
}

std::int64_t __attribute__((sysv_abi)) OnCopy(std::uint64_t, std::uint64_t* saved) noexcept {
    if (!Writing()) return 0;
    Writer& w = t_writer;
    ++w.counts.calls[std::size_t(Kind::Copy)];
    const u64 commands = saved[Saved::kRdi];
    Emit(commands, Copy(saved[Saved::kRsi], saved[Saved::kRcx], saved[Saved::kR9], CallerOf(saved)));
    Settle(w.counts, w.unflushed);
    return 0;
}

std::int64_t __attribute__((sysv_abi)) OnFill(std::uint64_t, std::uint64_t* saved) noexcept {
    if (!Writing()) return 0;
    Writer& w = t_writer;
    ++w.counts.calls[std::size_t(Kind::Fill)];
    const u64 context = saved[Saved::kRdi], resource = saved[Saved::kRsi], value = saved[Saved::kR8];
    const u64 memory = resource ? Peek<u64>(resource + kResourceMemory) : 0;
    if (!memory || !value) {
        ++w.counts.no_resource;
        Settle(w.counts, w.unflushed);
        return 0;
    }
    u32 words[kValueWords];
    std::memcpy(words, reinterpret_cast<const void*>(value), sizeof words);
    Emit(context + kContextCommands, Fill(memory, saved[Saved::kRdx], saved[Saved::kRcx], words, CallerOf(saved)));
    Settle(w.counts, w.unflushed);
    return 0;
}
}

void Install(std::uint8_t* image, std::size_t size) {
    g_mode = ModeOf(static_cast<int>(Lantern::Switches::Get().gx_copy_tokens));
    if (g_mode == Mode::Off) return;
    if (g_mode == Mode::On) {
        host_log("GX copy tokens: LANTERN_GX_COPY_TOKENS=1 is not built yet; nothing is written (=2 compares each copy and fill token "
                 "with its pass's dispatch)");
        g_mode = Mode::Off;
        return;
    }
    std::array<Hook, 2> hooks;
    if (!Prepare(hooks[0], image, size, kCopyBuffer, SiteKind::Entry, HookEntries::kGxCopyTokensCopyEntry, OnCopy) ||
        !Prepare(hooks[1], image, size, kFillPrimitive, SiteKind::Entry, HookEntries::kGxCopyTokensFillEntry, OnFill)) {
        for (Hook& hook : hooks) Discard(hook);
        host_log("GX copy tokens off: GX's copy and fill passes differ from 1.09");
        g_mode = Mode::Off;
        return;
    }
    g_image = reinterpret_cast<u64>(image);
    g_ring = std::make_unique<Slot[]>(kRingSlots);
    if (const WriteResult result = Commit(std::span<Hook>(hooks)); result != WriteResult::Applied) {
        host_log("GX copy tokens off: the copy and fill passes could not be written (%s)", Describe(result));
        g_ring.reset();
        g_mode = Mode::Off;
        return;
    }
    g_step = Batch::Register("gx-copy-tokens (copy and fill token vs the pass's dispatch)", Batch::Compare);
    Batch::Box(g_step);
    g_writing.store(true, std::memory_order_release);
    host_log("GX copy tokens: on (LANTERN_GX_COPY_TOKENS=2), each GX buffer copy and fill writes a %u-dword NOP token with a 64-bit id "
             "before its pass; the record (destination, source, bytes, workgroups, fill value) goes into a ring of %llu slots, and the "
             "graphics walk compares it with the pass's dispatch (its workgroup counts and buffer descriptors)",
             kTokenWords, static_cast<unsigned long long>(kRingSlots));
}

bool Comparing() {
    return g_writing.load(std::memory_order_relaxed);
}

void AtPacket(const std::uint32_t* packet) {
    if (!g_ring) return;
    const std::span<const u32> words(packet, kTokenWords);
    if (!IsToken(words)) return;
    Reader& r = t_reader;
    const u64 id = IdOf(words);
    Record record;
    const Lookup lookup = Take(g_ring[SlotIndex(id)], id, record);
    OnToken(r.pending, r.counts, lookup, record);
    Settle(r.counts, r.unflushed);
}

void AtDispatch(Partner& partner) {
    if (!g_ring) return;
    Reader& r = t_reader;
    if (!r.pending.open) return;
    if (r.pending.record.kind == Kind::Fill) {
        for (u32 i = 0; i < std::min(partner.count, kPartnerBuffers); ++i) {
            Buffer& b = partner.buffers[i];
            if (b.written || b.size != kValueBytes || !b.base) continue;
            std::memcpy(b.head.data(), reinterpret_cast<const void*>(b.base), sizeof b.head);
            b.head_known = true;
        }
    }
    const Record token = r.pending.record;
    Verdict v;
    const Proof proof = OnDispatch(r.pending, r.counts, partner, &v);
    if (proof != Proof::Unjudged && g_step) Batch::Note(g_step, proof == Proof::Same);
    if (proof == Proof::Differs && g_differ_logs.fetch_add(1, std::memory_order_relaxed) < kDifferLogs) {
        char line[1536];
        FormatDiffer(line, sizeof line, token, partner, v);
        std::printf("%s\n", line);
    }
    Settle(r.counts, r.unflushed);
}
}
