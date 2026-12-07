// SPDX-License-Identifier: GPL-3.0-or-later
#include "gx_body_hooks.h"
#include "gx_body.h"
#include "../lantern_switches.h"
#include "batch.h"
#include "bbport_native_calls.h"
#include "engine_state.h"
#include "gx_records.h"
#include "gx_trace.h"
#include "proof_box.h"

#include <chrono>
#include <cstring>
#include <memory>

namespace BbEngine::GxBody {
namespace {
constexpr std::size_t kContextCommands = 0x10, kCommandEnd = 0x8, kCommandCursor = 0x10;
constexpr u64 kFlushEvery = 256;
constexpr auto kReportEvery = std::chrono::seconds(10);

std::atomic<bool> g_shadow{false};
std::atomic<bool> g_stopped_logged{false};
std::atomic<u64> g_next_id{1};
std::array<std::atomic<u64>, kCountWords> g_totals{};
std::atomic<long long> g_last_report{0};
std::atomic<bool> g_difference_logged{false};
Batch::Step* g_step = nullptr;
Mode g_mode = Mode::Off;

std::atomic<bool> g_replace{false};
std::atomic<bool> g_stageb_off{false};
std::atomic<bool> g_drop_logged{false};
std::array<std::atomic<u64>, sizeof(BodyCounts) / sizeof(u64)> g_gate_totals{};
std::atomic<long long> g_last_gate_report{0};

struct Pending {
    u64 token = 0;
    u64 split = 0;
    bool open = false;
    bool skipped = false;
};

struct ThreadState {
    IdBlock ids;
    Pending pending;
    Counts counts;
    u64 unflushed = 0;
    std::unique_ptr<Body> body;
    std::unique_ptr<Skip::Cover> cover;
    BodyCounts gates;
    u64 gates_unflushed = 0;
};
thread_local ThreadState t_state;

struct StageA {
    Order order;
    bool skipped_record = false;
    Counts counts;
    u64 unflushed = 0;
};
StageA g_stage_a;

template <typename T> T Peek(u64 address) {
    T value{};
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof value);
    return value;
}

template <typename T> void Poke(u64 address, T value) {
    std::memcpy(reinterpret_cast<void*>(address), &value, sizeof value);
}

void Flush(Counts& counts) {
    u64 words[kCountWords];
    std::memcpy(words, &counts, sizeof words);
    for (std::size_t i = 0; i < kCountWords; ++i) {
        if (words[i]) g_totals[i].fetch_add(words[i], std::memory_order_relaxed);
    }
    counts = {};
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

void MaybeReport() {
    const long long now = NowSeconds();
    long long last = g_last_report.load(std::memory_order_relaxed);
    if (last == 0) {
        g_last_report.compare_exchange_strong(last, now, std::memory_order_relaxed);
        return;
    }
    if (now - last < kReportEvery.count()) return;
    if (!g_last_report.compare_exchange_strong(last, now, std::memory_order_relaxed)) return;
    char line[1536];
    FormatLine(line, sizeof line, g_mode, Totals(), double(now - last));
    std::printf("%s\n", line);
}

void Refuse(ThreadState& t, Refusal why) {
    ++t.counts.refused[static_cast<u32>(why)];
}

void Note(bool same) {
    if (g_step) Batch::Note(g_step, same);
}

void Settle(ThreadState& t) {
    if (++t.unflushed < kFlushEvery) return;
    t.unflushed = 0;
    Flush(t.counts);
    MaybeReport();
}
}

void Start(bool records_on) {
    static std::atomic<bool> started{false};
    if (started.exchange(true, std::memory_order_relaxed)) return;
    g_mode = ModeOf(static_cast<int>(Lantern::Switches::Get().gx_body));
    if (g_mode == Mode::Off) return;
    if (!records_on) {
        host_log("GX body off: it needs GX records (LANTERN_GX_RECORDS=1, 2 or 3; =1 needs LANTERN_GX_RECORDS=3)");
        return;
    }
    if (g_mode == Mode::Body) {
        g_replace.store(true, std::memory_order_relaxed);
        host_log("GX body: on (LANTERN_GX_BODY=1), a GX draw that passes the gate skips its output-merger, input-assembly and "
                 "rasterizer flushes and takes that state from its record (needs LANTERN_GX_RECORDS=3 and LANTERN_GX_WHOLE=1); "
                 "its commit, draw and post-draw still run");
        return;
    }
    g_step = Batch::Register("gx-body (record vs the draw body's packets, token order)", Batch::Compare);
    Batch::Box(g_step);
    g_shadow.store(true, std::memory_order_relaxed);
    host_log("GX body shadow: on (LANTERN_GX_BODY=2), each GX draw writes a %u-dword NOP token before its body, which still runs; "
             "the body's packets are compared with the record and stage A checks every token meets its own record",
             kTokenWords);
}

bool Shadowing() {
    if (!g_shadow.load(std::memory_order_relaxed)) return false;
    if (!ProofBox::Closed()) return true;
    if (!g_stopped_logged.exchange(true, std::memory_order_relaxed)) {
        Counts c = Totals();
        char line[1536];
        FormatLine(line, sizeof line, g_mode, c, 0.0);
        std::printf("GX body shadow: compare window closed, no more tokens (=1 skips the flushes the shadow judged covered)\n%s\n", line);
    }
    return false;
}

bool Capturing() {
    return g_shadow.load(std::memory_order_relaxed);
}

bool Replacing() {
    return g_replace.load(std::memory_order_relaxed);
}

void NoteGate(Gate gate) {
    ThreadState& t = t_state;
    ++t.gates.entries;
    ++t.gates.gates[static_cast<u32>(gate)];
    if (++t.gates_unflushed < kFlushEvery) return;
    t.gates_unflushed = 0;
    u64 words[sizeof(BodyCounts) / sizeof(u64)];
    std::memcpy(words, &t.gates, sizeof words);
    for (std::size_t i = 0; i < std::size(words); ++i) {
        if (words[i]) g_gate_totals[i].fetch_add(words[i], std::memory_order_relaxed);
    }
    t.gates = {};
    const long long now = NowSeconds();
    long long last = g_last_gate_report.load(std::memory_order_relaxed);
    if (last == 0) {
        g_last_gate_report.compare_exchange_strong(last, now, std::memory_order_relaxed);
        return;
    }
    if (now - last < kReportEvery.count() || !g_last_gate_report.compare_exchange_strong(last, now, std::memory_order_relaxed)) return;
    for (std::size_t i = 0; i < std::size(words); ++i) words[i] = g_gate_totals[i].load(std::memory_order_relaxed);
    BodyCounts c;
    std::memcpy(&c, words, sizeof c);
    char line[1024];
    FormatBodyLine(line, sizeof line, g_mode, c, double(now - last));
    std::printf("%s\n", line);
    if (g_mode == Mode::Body) {
        char tokens[1536];
        FormatLine(tokens, sizeof tokens, g_mode, Totals(), double(now - last));
        std::printf("%s\n", tokens);
    }
}

void Split(std::uint64_t cursor) {
    ThreadState& t = t_state;
    if (t.pending.open) t.pending.split = cursor;
}

void Enter(std::uint64_t context, Gate gate) {
    ThreadState& t = t_state;
    if (t.pending.open) {
        t.pending.open = false;
        Refuse(t, Refusal::NotStamped);
    }
    NoteGate(gate);
    if (gate != Gate::Take) return;
    ++t.counts.draws;
    if (GxTrace::On()) {
        Refuse(t, Refusal::Trace);
        Settle(t);
        return;
    }
    const u64 commands = context + kContextCommands;
    const u64 cursor = Peek<u64>(commands + kCommandCursor), end = Peek<u64>(commands + kCommandEnd);
    if (!Room(cursor, end)) {
        Refuse(t, Refusal::NoRoom);
        Settle(t);
        return;
    }
    const auto token = Token(NextId(t.ids, g_next_id), 0);
    std::memcpy(reinterpret_cast<void*>(cursor), token.data(), sizeof token);
    Poke<u64>(commands + kCommandCursor, cursor + sizeof token);
    ++t.counts.tokens;
    t.pending = {cursor, 0, true, false};
}

void AtRecord(std::uint64_t record_address, std::uint32_t key, bool stamped, const GxBindings::State* state) {
    ThreadState& t = t_state;
    if (!t.pending.open) return;
    t.pending.open = false;
    const u64 token = t.pending.token;
    const u64 body_start = token + kTokenWords * 4;
    if (record_address < body_start || record_address - body_start > kMaxBodyBytes || (record_address - body_start) % 4) {
        Refuse(t, Refusal::ChunkSwitch);
        Settle(t);
        return;
    }
    if (!stamped || key == 0) {
        Refuse(t, Refusal::NoStamp);
        Settle(t);
        return;
    }
    Poke<u32>(token + 12, key);
    if (t.pending.skipped) {
        Settle(t);
        return;
    }
    if (!t.body) {
        t.body = std::make_unique<Body>();
        t.cover = std::make_unique<Skip::Cover>();
    }
    const u64 split = t.pending.split;
    if (split < body_start || split > record_address || (split - body_start) % 4) {
        Refuse(t, Refusal::NoSplit);
        Settle(t);
        return;
    }
    const std::span<const u32> words(reinterpret_cast<const u32*>(body_start), (split - body_start) / 4);
    const Walked walked = WalkBody(words, *t.body);
    if (walked != Walked::Ok) {
        Refuse(t, RefusalOf(walked));
        Settle(t);
        return;
    }
    if (!state) {
        Refuse(t, Refusal::NoPayload);
        Settle(t);
        return;
    }
    if (!state->whole.captured) {
        Refuse(t, Refusal::NotCaptured);
        Settle(t);
        return;
    }
    BbNativeCalls::DrawRecord record;
    const bool indexed = BbNativeCalls::DecodeRecordNop(reinterpret_cast<const u32*>(record_address), record) &&
                         (record.kind == BbNativeCalls::DrawIndex || record.kind == BbNativeCalls::DrawIndexOffset);
    std::array<GxWhole::Value, GxWhole::kMaxValues> values;
    const u32 count = GxWhole::RegistersFromRecord(*state, indexed, std::span<GxWhole::Value, GxWhole::kMaxValues>(values));
    t.cover->Build(std::span<const GxWhole::Value>(values.data(), count));
    const Judgement judged = JudgeBody(*t.body, *t.cover, state->reason == GxBindings::Covered);
    ++t.counts.refused[static_cast<u32>(Refusal::Judged)];
    CountJudged(t.counts, judged);
    Note(!judged.differs);
    if (judged.differs && !g_difference_logged.exchange(true, std::memory_order_relaxed)) {
        char line[256];
        FormatDifference(line, sizeof line, judged.first);
        std::printf("%s\n", line);
    }
    Settle(t);
}

bool StageAWanted() {
    return ModeOf(static_cast<int>(Lantern::Switches::Get().gx_body)) != Mode::Off;
}

void StageAPacket(const std::uint32_t* packet, bool record_draw) {
    StageA& s = g_stage_a;
    const u32 header = packet[0];
    const u32 opcode = (header >> 8) & 0xff;
    const u32 count = ((header >> 16) & 0x3fff) + 2;
    Paired paired = Paired::None;
    s.skipped_record = false;
    if (opcode == Skip::kOpNop && IsToken(std::span<const u32>(packet, count))) {
        ++s.counts.stage_tokens;
        paired = OnToken(s.order, Decode(std::span<const u32>(packet, count)));
    } else if (record_draw) {
        u32 stamp = 0;
        const bool has_stamp = BbNativeCalls::RecordStamp(packet, stamp);
        s.skipped_record = RecordAfterSkipped(s.order);
        const bool keyed = s.order.pending && s.order.token.key != 0;
        paired = OnRecord(s.order, has_stamp, stamp);
        if (keyed && paired == Paired::Matched && !GxRecords::WouldTake(reinterpret_cast<u64>(packet))) {
            ++s.counts.take_misses;
            Note(false);
        }
    } else {
        return;
    }
    CountPaired(s.counts, paired);
    if (paired == Paired::Matched || paired == Paired::Mismatched || paired == Paired::Orphan) Note(paired == Paired::Matched);
    if (++s.unflushed >= kFlushEvery) {
        s.unflushed = 0;
        Flush(s.counts);
    }
}

void StageAEnd() {
    StageA& s = g_stage_a;
    const Paired paired = OnEnd(s.order);
    if (paired == Paired::None) return;
    CountPaired(s.counts, paired);
    Note(false);
}

bool MarkSkipped(std::uint64_t context) {
    ThreadState& t = t_state;
    if (t.pending.open) {
        t.pending.open = false;
        Refuse(t, Refusal::NotStamped);
    }
    const u64 commands = context + kContextCommands;
    const u64 cursor = Peek<u64>(commands + kCommandCursor), end = Peek<u64>(commands + kCommandEnd);
    if (!Room(cursor, end)) return false;
    const auto token = Token(NextId(t.ids, g_next_id), 0, true);
    std::memcpy(reinterpret_cast<void*>(cursor), token.data(), sizeof token);
    Poke<u64>(commands + kCommandCursor, cursor + sizeof token);
    ++t.counts.draws;
    ++t.counts.tokens;
    t.pending = {cursor, 0, true, true};
    return true;
}

void NoteTakeOff() {
    g_stageb_off.store(true, std::memory_order_seq_cst);
}

bool StageBTakenOff() {
    return g_stageb_off.load(std::memory_order_seq_cst);
}

bool SkippedRecord() {
    return g_stage_a.skipped_record;
}

bool DropSkippedDraw(bool taken, bool carried) {
    StageA& s = g_stage_a;
    const bool drop = DropDraw(s.skipped_record, taken, carried);
    s.skipped_record = false;
    if (!drop) return false;
    ++s.counts.dropped;
    Note(false);
    if (!g_drop_logged.exchange(true, std::memory_order_relaxed)) {
        std::printf("GX body: a draw whose flushes were skipped missed its record or its carried state at stage A and was dropped, not drawn from stale registers\n");
    }
    return true;
}
}
