// SPDX-License-Identifier: GPL-3.0-or-later
#include "gx_dispatch_tokens_hooks.h"
#include "../lantern_switches.h"
#include "batch.h"
#include "engine_state.h"
#include "proof_box.h"

#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace BbEngine::GxDispatchTokens {
namespace {
constexpr u64 kCommandEnd = 0x8, kCommandCursor = 0x10;
constexpr u64 kFlushEvery = 256;
constexpr int kDifferLogs = 24;
constexpr auto kReportEvery = std::chrono::seconds(10);

struct Buffer {
    u64 program = 0;
    u64 indirect_base = 0;
};

std::atomic<bool> g_writing{false};
std::atomic<bool> g_stopped_logged{false};
std::atomic<u64> g_next_id{1};
std::unique_ptr<Slot[]> g_ring;
std::array<std::atomic<u64>, kCountWords> g_totals{};
std::atomic<long long> g_last_report{0};
std::atomic<int> g_differ_logs{0};
std::mutex g_cb_mu;
std::unordered_map<u64, Buffer> g_buffers;
Batch::Step* g_step = nullptr;
Mode g_mode = Mode::Off;

struct Writer {
    IdBlock ids;
    CsUser user;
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
        std::printf("GX dispatch tokens: compare window closed, no more tokens\n");
        Report(0.0);
    }
    return false;
}

void NoteProgram(u64 cb, u64 program) {
    const std::scoped_lock lock{g_cb_mu};
    if (g_buffers.size() > 4096) g_buffers.clear();
    g_buffers[cb].program = program;
}

void NoteBase(u64 cb, u64 base) {
    const std::scoped_lock lock{g_cb_mu};
    if (g_buffers.size() > 4096) g_buffers.clear();
    g_buffers[cb].indirect_base = base & ~u64(7);
}

Buffer BufferOf(u64 cb) {
    const std::scoped_lock lock{g_cb_mu};
    const auto it = g_buffers.find(cb);
    return it == g_buffers.end() ? Buffer{} : it->second;
}

void NoteUserData(u32 stage, u32 sgpr, u64 data, u32 count) {
    if (stage != 0 || !data || !count || count > kUserRegs) return;
    u32 words[kUserRegs];
    std::memcpy(words, reinterpret_cast<const void*>(data), std::size_t(count) * 4);
    NoteData(t_writer.user, stage, sgpr, words, count);
}

void Emit(u64 cb, bool indirect, u32 x, u32 y, u32 z, u32 offset, u64 caller) {
    Writer& w = t_writer;
    ++w.counts.emits;
    const Buffer b = BufferOf(cb);
    if (!b.program) {
        ++w.counts.no_program;
        Settle(w.counts, w.unflushed);
        return;
    }
    if (indirect && !b.indirect_base) {
        ++w.counts.no_base;
        Settle(w.counts, w.unflushed);
        return;
    }
    const u64 cursor = Peek<u64>(cb + kCommandCursor), end = Peek<u64>(cb + kCommandEnd);
    if (!Room(cursor, end)) {
        ++w.counts.no_room;
        Settle(w.counts, w.unflushed);
        return;
    }
    u32 program[kProgramWords];
    std::memcpy(program, reinterpret_cast<const void*>(b.program), sizeof program);
    const Record record = Build(program, w.user, b.indirect_base, indirect, offset, x, y, z, caller);
    const u64 id = NextId(w.ids, g_next_id);
    Slot& slot = g_ring[SlotIndex(id)];
    if (!Claim(slot)) {
        ++w.counts.held;
        Settle(w.counts, w.unflushed);
        return;
    }
    Publish(slot, id, record);
    ++w.counts.published;
    const auto token = Token(id);
    std::memcpy(reinterpret_cast<void*>(cursor), token.data(), sizeof token);
    const u64 next = cursor + sizeof token;
    std::memcpy(reinterpret_cast<void*>(cb + kCommandCursor), &next, sizeof next);
    ++w.counts.tokens;
    Settle(w.counts, w.unflushed);
}
}

Site SiteAt(std::uint64_t offset) {
    switch (offset) {
    case 0x1075840:
    case 0x108a870: return Site::SetCs;
    case 0x10742f0: return Site::SetBase;
    case 0x10764a0: return Site::UserData;
    case 0x10761a0:
    case 0x10762f0: return Site::UserData4;
    case 0x1076240: return Site::UserData8;
    case 0x1076420: return Site::UserValue1;
    case 0x1076390: return Site::UserPointer;
    case 0x108ad00: return Site::CsUserN;
    case 0x108ac00:
    case 0x108aad0: return Site::CsUser4;
    case 0x108ab60: return Site::CsUser8;
    case 0x108ada0: return Site::CsValue1;
    case 0x108ac90: return Site::CsPointer;
    case 0x1074c50: return Site::Dispatch;
    case 0x1074de0: return Site::DispatchIndirect;
    default: return Site::None;
    }
}

bool Wanted() {
    return ModeOf(static_cast<int>(Lantern::Switches::Get().gx_dispatch_tokens)) != Mode::Off;
}

bool Start() {
    static std::atomic<bool> started{false};
    if (started.exchange(true, std::memory_order_relaxed)) return g_writing.load(std::memory_order_relaxed);
    g_mode = ModeOf(static_cast<int>(Lantern::Switches::Get().gx_dispatch_tokens));
    if (g_mode == Mode::Off) return false;
    if (g_mode == Mode::On) {
        host_log("GX dispatch tokens: LANTERN_GX_DISPATCH_TOKENS=1 is not built yet; nothing is written (=2 compares each token with "
                 "the compute registers at its dispatch packet)");
        g_mode = Mode::Off;
        return false;
    }
    g_ring = std::make_unique<Slot[]>(kRingSlots);
    g_step = Batch::Register("gx-dispatch-tokens (token vs the compute registers over the user data read)", Batch::Compare);
    Batch::Box(g_step);
    g_writing.store(true, std::memory_order_release);
    host_log("GX dispatch tokens: on (LANTERN_GX_DISPATCH_TOKENS=2), each graphics-ring dispatch call writes a %u-dword NOP token with "
             "a 64-bit id before its packet; the record (program, RSRC1/2, thread counts, user data in call order, workgroup counts) "
             "goes into a ring of %llu slots, and the graphics walk compares it at the dispatch packet over the user data the program reads",
             kTokenWords, static_cast<unsigned long long>(kRingSlots));
    return true;
}

bool Comparing() {
    return g_ring != nullptr;
}

void OnCall(Site site, const std::uint64_t* a, std::uint64_t caller) {
    if (!g_ring) return;
    const u64 cb = a[0];
    const auto u = [&](int i) { return static_cast<u32>(a[i]); };
    switch (site) {
    case Site::SetCs: NoteProgram(cb, a[1]); return;
    case Site::SetBase: NoteBase(cb, a[1]); return;
    case Site::UserData: NoteUserData(u(1), u(2), a[3], u(4)); return;
    case Site::UserData4: NoteUserData(u(1), u(2), a[3], 4); return;
    case Site::UserData8: NoteUserData(u(1), u(2), a[3], 8); return;
    case Site::UserValue1: NoteValue(t_writer.user, u(1), u(2), a[3], 1); return;
    case Site::UserPointer: NoteValue(t_writer.user, u(1), u(2), a[3], 2); return;
    case Site::CsUserN: NoteUserData(0, u(1), a[2], u(3)); return;
    case Site::CsUser4: NoteUserData(0, u(1), a[2], 4); return;
    case Site::CsUser8: NoteUserData(0, u(1), a[2], 8); return;
    case Site::CsValue1: NoteValue(t_writer.user, 0, u(1), a[2], 1); return;
    case Site::CsPointer: NoteValue(t_writer.user, 0, u(1), a[2], 2); return;
    case Site::Dispatch:
        if (Writing()) Emit(cb, false, u(1), u(2), u(3), 0, caller);
        return;
    case Site::DispatchIndirect:
        if (Writing()) Emit(cb, true, 0, 0, 0, u(1), caller);
        return;
    default: return;
    }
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
}

void AtDispatch(const std::uint32_t* cs_registers, std::uint64_t indirect_va, std::uint32_t reads) {
    if (!g_ring) return;
    Reader& r = t_reader;
    const Record regs = FromRegisters(cs_registers, indirect_va);
    const Record token = r.pending.record;
    Verdict v;
    const Proof proof = OnDispatch(r.pending, r.counts, regs, reads, &v);
    if (proof != Proof::Unjudged && g_step) Batch::Note(g_step, proof == Proof::Same);
    if (proof == Proof::Differs && g_differ_logs.fetch_add(1, std::memory_order_relaxed) < kDifferLogs) {
        char line[1536];
        FormatDiffer(line, sizeof line, token, regs, v, reads);
        std::printf("%s\n", line);
    }
    Settle(r.counts, r.unflushed);
}
}
