// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "gpu/shim/bbport_native_calls.h"
#include "gpu/shim/engine/gx_whole.h"

namespace {
namespace N = BbNativeCalls;
namespace W = BbEngine::GxWhole;
namespace G = BbEngine::GxBindings;
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using Clock = std::chrono::steady_clock;

constexpr u32 kOpNop = 0x10, kOpIndexBase = 0x26, kOpIndexType = 0x2a, kOpNumInstances = 0x2f;
constexpr u32 kOpDmaData = 0x50, kOpSetContextReg = 0x69, kOpSetShReg = 0x76, kOpSetUconfigReg = 0x79;
constexpr u32 kContext = 0xA000, kSh = 0x2C00, kUconfig = 0xC000, kWords = 0xD000;
constexpr u32 kBindTag = 0xbb5e0000u, kTokenMagic = 0xbb70c0deu;
constexpr u32 kBlockWords = 32, kBlocks = kWords / kBlockWords;
constexpr u32 kColorBase = 0x318, kColorStride = 0xf, kDepthInfo = 0x010;
constexpr u32 kDrawsPerFrame = 1440;
constexpr u32 kRecords = 1024;
constexpr u32 kPackedBytes = 320;
constexpr std::size_t kEvictBytes = std::size_t(96) << 20;

volatile u64 g_sink = 0;
int g_failed = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++g_failed;
        std::printf("FAILED: %s\n", what);
    }
}

u32 Header(u32 opcode, u32 payload) {
    return (3u << 30) | ((payload - 1) << 16) | (opcode << 8);
}

struct Stream {
    std::vector<u32> words;
    u32 packets = 0;

    void Set(u32 opcode, u32 offset, u32 values, u32 seed) {
        words.push_back(Header(opcode, values + 1));
        words.push_back(offset);
        for (u32 v = 0; v < values; ++v) words.push_back(seed * 2654435761u + v);
        ++packets;
    }

    void Sets(u32 opcode, u32 first, u32 per_packet, u32 dwords, u32 seed) {
        u32 written = 0, offset = first;
        while (written < dwords) {
            const u32 remaining = dwords - written;
            const u32 values = std::clamp(remaining > 2 ? remaining - 2 : 1u, 1u, per_packet);
            Set(opcode, offset, values, seed + offset);
            written += values + 2;
            offset += values + 1;
        }
    }

    void Plain(u32 opcode, u32 payload, u32 seed) {
        words.push_back(Header(opcode, payload));
        for (u32 v = 0; v < payload; ++v) words.push_back(seed + v);
        ++packets;
    }

    void Bind(u32 vs_words, u32 ps_words, u32 seed) {
        words.push_back(Header(kOpNop, 3 + vs_words + ps_words));
        words.push_back(kBindTag);
        words.push_back(0x4c << 16 | vs_words);
        for (u32 v = 0; v < vs_words; ++v) words.push_back(seed + v);
        words.push_back(0x0c << 16 | ps_words);
        for (u32 v = 0; v < ps_words; ++v) words.push_back(seed ^ v);
        ++packets;
    }

    void Targets(u32 targets, u32 seed) {
        for (u32 t = 0; t < targets; ++t) {
            words.push_back(Header(kOpSetContextReg, 1 + 14));
            words.push_back(kColorBase + t * kColorStride);
            for (u32 v = 0; v < 12; ++v) words.push_back(seed + t * 16 + v);
            words.push_back(0xc0001000u);
            words.push_back(0x00780043u);
            ++packets;
        }
    }

    void Depth(u32 seed) {
        words.push_back(Header(kOpSetContextReg, 1 + 8));
        words.push_back(kDepthInfo);
        for (u32 v = 0; v < 8; ++v) words.push_back(seed + v);
        ++packets;
    }

    void Draw(u32 draw) {
        N::DrawRecord r;
        r.kind = N::DrawIndex;
        r.index_count = 300 + draw % 97;
        r.index_addr = 0x200000000ull + u64(draw % 4096) * 4096;
        u32 out[16];
        const u32 n = N::EncodeRecordNop(r, out);
        words.insert(words.end(), out, out + n);
        ++packets;
    }

    void Token(u64 id) {
        words.push_back(Header(kOpNop, 3));
        words.push_back(kTokenMagic);
        words.push_back(u32(id));
        words.push_back(u32(id >> 32));
        ++packets;
    }
};

enum class Shape : u8 { Same, Buffer, State, Shader, Pass };
constexpr std::array<const char*, 5> kShapeNames = {"same state (bind + draw)", "new buffer (+ index base, vertex)", "new state (+ raster, blend/depth)",
                                                    "new shader (+ VS, PS, semantics, IA, prefetch)", "new pass, every writer at its worst"};

void AddDraw(Stream& s, Shape shape, u32 draw) {
    const u32 seed = draw * 7919u;
    if (shape == Shape::Pass) {
        s.Plain(kOpIndexBase, 2, seed);
        s.Plain(kOpIndexType, 1, 1);
        s.Plain(kOpNumInstances, 1, 1);
        s.Sets(kOpSetContextReg, 0x080, 6, 61, seed);
        s.Sets(kOpSetContextReg, 0x1e0, 8, 50, seed);
        s.Targets(8, seed);
        s.Depth(seed);
        s.Sets(kOpSetShReg, 0x050, 8, 36, seed);
        s.Sets(kOpSetShReg, 0x048, 7, 29, seed);
        s.Sets(kOpSetShReg, 0x008, 12, 40, seed);
        s.Sets(kOpSetContextReg, 0x191, 16, 34, seed);
        s.Set(kOpSetContextReg, 0x2d5, 1, seed);
        s.Sets(kOpSetContextReg, 0x290, 2, 6, seed);
        s.Set(kOpSetUconfigReg, 0x242, 1, seed);
        s.Plain(kOpDmaData, 6, seed);
        s.Bind(16, 16, seed);
        s.Draw(draw);
        return;
    }
    if (shape == Shape::Shader) {
        s.Sets(kOpSetShReg, 0x048, 7, 29, seed);
        s.Sets(kOpSetShReg, 0x008, 12, 40, seed);
        s.Sets(kOpSetContextReg, 0x191, 16, 34, seed);
        s.Set(kOpSetContextReg, 0x2d5, 1, seed);
        s.Set(kOpSetUconfigReg, 0x242, 1, seed);
        s.Plain(kOpDmaData, 6, seed);
    }
    if (shape == Shape::State || shape == Shape::Shader) {
        s.Sets(kOpSetContextReg, 0x200, 3, 34, seed);
        s.Sets(kOpSetContextReg, 0x1e0, 2, 20, seed);
    }
    if (shape != Shape::Same) {
        s.Plain(kOpIndexBase, 2, seed);
        s.Set(kOpSetShReg, 0x050, 2, seed);
    }
    s.Bind(12, 8, seed);
    s.Draw(draw);
}

struct Frame {
    Stream stream;
    double packets = 0, dwords = 0;
};

Frame MakeFrame(std::span<const std::pair<Shape, u32>> weights) {
    Frame f;
    u32 total = 0;
    for (const auto& w : weights) total += w.second;
    for (u32 draw = 0; draw < kDrawsPerFrame; ++draw) {
        const u32 at = u32((u64(draw) * 2654435761u >> 7) % total);
        u32 acc = 0;
        Shape pick = weights.back().first;
        for (const auto& [shape, weight] : weights) {
            acc += weight;
            if (at < acc) {
                pick = shape;
                break;
            }
        }
        AddDraw(f.stream, pick, draw);
    }
    f.packets = double(f.stream.packets) / kDrawsPerFrame;
    f.dwords = double(f.stream.words.size()) / kDrawsPerFrame;
    return f;
}

struct Regs {
    std::array<u32, kWords> file{};
    std::array<u32, kWords> pipe{};
    std::array<u64, (kBlocks + 63) / 64> dirty{};
    u64 checksum = 0;
    u32 cb_extent[8]{};
    u32 db_extent = 0;
    u64 draws = 0;

    void Mark(u32 word, u32 count) {
        if (!count || word >= kWords) return;
        const u32 last = std::min(word + count, kWords) - 1;
        for (u32 b = word / kBlockWords; b <= last / kBlockWords; ++b) dirty[b / 64] |= u64(1) << (b % 64);
    }
};

u64 HashPacket(u64 checksum, const u32* words, u32 count) {
    for (u32 i = 0; i < count; ++i) {
        checksum = (checksum ^ words[i]) * 0x9E3779B97F4A7C15ull;
        checksum ^= checksum >> 29;
    }
    return checksum;
}

enum Level : int { Walk = 0, Apply = 1, Checksum = 2, PostDraw = 3 };

template <int L>
void ApplyPacket(Regs& r, const u32* p, u32 count, u32 opcode) {
    const u32* payload = p + 2;
    switch (opcode) {
    case kOpSetContextReg:
    case kOpSetShReg:
    case kOpSetUconfigReg: {
        const u32 base = opcode == kOpSetContextReg ? kContext : opcode == kOpSetShReg ? kSh : kUconfig;
        const u32 at = base + p[1];
        const u32 n = std::min(count - 1, at < kWords ? kWords - at : 0u);
        std::memcpy(&r.file[at], payload, n * sizeof(u32));
        r.Mark(at, n);
        break;
    }
    case kOpIndexBase:
        r.file[kUconfig + 0x1f9] = p[1];
        r.file[kUconfig + 0x1fa] = p[2];
        r.Mark(kUconfig + 0x1f9, 2);
        break;
    case kOpIndexType:
    case kOpNumInstances:
        r.file[kUconfig + (opcode == kOpIndexType ? 0x243 : 0x24d)] = p[1];
        r.Mark(kUconfig + 0x243, 11);
        break;
    case kOpNop: {
        if (count > 1 && p[1] == kBindTag) {
            const u32* end = p + 1 + count;
            for (const u32* at = p + 2; at < end;) {
                const u32 offset = at[0] >> 16, words = at[0] & 0xffff;
                std::memcpy(&r.file[kSh + offset], at + 1, words * sizeof(u32));
                r.Mark(kSh + offset, words);
                at += words + 1;
            }
            break;
        }
        N::DrawRecord record;
        if (!N::DecodeRecordNop(p, record)) return;
        u32 words[8];
        N::EncodeDrawPacket(record, words);
        r.file[kUconfig + 0x24c] = words[1];
        r.file[kUconfig + 0x1f9] = words[2];
        r.file[kUconfig + 0x1fa] = words[3];
        r.Mark(kUconfig + 0x1f9, 2);
        r.Mark(kUconfig + 0x24c, 1);
        if constexpr (L >= Checksum) r.checksum = HashPacket(r.checksum, words, 6);
        return;
    }
    default:
        return;
    }
    if constexpr (L >= Checksum) r.checksum = HashPacket(r.checksum, p, count + 1);
}

void Hints(Regs& r, const u32* p, u32 count) {
    const u32 reg = p[1];
    const u32* payload = p + 2;
    if (reg >= kColorBase && reg < kColorBase + 8 * kColorStride && (reg - kColorBase) % kColorStride == 0) {
        const u32 slot = (reg - kColorBase) / kColorStride;
        const u32 nop = count - 1;
        r.cb_extent[slot] = nop >= 2 && payload[nop - 2] == 0xc0001000u ? payload[nop - 1] : 0;
    } else if (reg == kDepthInfo) {
        r.db_extent = count == 9 ? payload[7] : 0;
    }
}

template <int L>
u64 WalkFrame(const Stream& s, Regs& r) {
    const u32* p = s.words.data();
    const u32* const end = p + s.words.size();
    u64 records = 0;
    while (p < end) {
        const u32 header = p[0];
        const u32 type = header >> 30;
        if (type == 2) {
            ++p;
            continue;
        }
        const u32 count = ((header >> 16) & 0x3fff) + 1;
        const u32 opcode = (header >> 8) & 0xff;
        N::DrawRecord record;
        const bool draw = opcode == kOpNop && N::DecodeRecordNop(p, record);
        if constexpr (L >= Apply) ApplyPacket<L>(r, p, count, opcode);
        if (opcode == kOpSetContextReg) Hints(r, p, count);
        if (draw) {
            records += record.index_count;
            ++r.draws;
            if constexpr (L >= PostDraw) {
                for (u32 w = 0; w < r.dirty.size(); ++w) {
                    for (u64 bits = r.dirty[w]; bits; bits &= bits - 1) {
                        const u32 b = w * 64 + u32(std::countr_zero(bits));
                        std::memcpy(&r.pipe[b * kBlockWords], &r.file[b * kBlockWords], kBlockWords * sizeof(u32));
                    }
                    r.dirty[w] = 0;
                }
            }
        }
        p += count + 1;
    }
    return records + r.checksum + r.cb_extent[0];
}

struct Slot {
    std::atomic<u32> state{0};
    u8 packed[kPackedBytes];
};

struct Records {
    std::vector<std::unique_ptr<G::State>> states;
    std::vector<Slot> slots;
    Records() : slots(kRecords) {}
};

std::unique_ptr<G::State> MakeState(u32 i) {
    auto state = std::make_unique<G::State>();
    std::memset(static_cast<void*>(state.get()), 0, sizeof *state);
    G::Render& r = state->render;
    r.blend[0] = 0x0000000f;
    for (u32 k = 0; k < 8; ++k) r.blend[1 + k] = 0x0000e000u | (0x10 + k + i);
    r.blend_factor[3] = 1.0f;
    r.depth_stencil[0] = 0xffffffff;
    r.depth_stencil[1] = 0xab123456 ^ i;
    r.stencil_ref = 0x1a5;
    r.raster[0] = 0xffffffff;
    r.raster[1] = 0xffffffff;
    r.raster[5] = 0x0101;
    r.viewports = 1;
    const float viewport[6] = {0.0f, 0.0f, 1920.0f, 1080.0f, 0.0f, 1.0f};
    std::memcpy(r.viewport, viewport, sizeof viewport);
    r.scissors = 1;
    const std::int32_t scissor[4] = {0, 0, 1920, 1080};
    std::memcpy(r.scissor, scissor, sizeof scissor);
    r.color_valid = 0b111;
    for (u32 t = 0; t < 3; ++t) {
        for (u32 w = 0; w < 11; ++w) r.targets[t][w] = 0x1000 * (t + 1) + w + i;
    }
    r.depth_valid = 1;
    for (u32 w = 0; w < 12; ++w) r.depth_target[w] = 0x5000 + w;
    r.index_known = 1;
    r.index_format = 0x2a;
    r.index_base = 0x123456789aull + i * 4096;
    G::Whole& w = state->whole;
    w.captured = 1;
    w.topology = 4;
    w.depth_bounds[1] = 1.0f;
    w.index_bound = 1;
    w.vs_bound = 1;
    const u32 vs[7] = {0x100 + i, 0, 0x00c003c1, 0x14, 0x2, 0x4, 0x101};
    std::memcpy(w.vs_registers, vs, sizeof vs);
    w.vs_modifier = 0x01000040;
    w.ps_bound = 1;
    for (u32 k = 0; k < 12; ++k) w.ps_registers[k] = 0x700 + k + i;
    w.semantics_valid = 1;
    w.vertex_semantics_count = 4;
    for (u32 k = 0; k < 4; ++k) {
        w.vertex_semantics[k][0] = u8(5 + 2 * k);
        w.vertex_semantics[k][1] = u8(k);
    }
    w.pixel_semantics_count = 4;
    for (u32 k = 0; k < 4; ++k) w.pixel_semantics[k] = std::uint16_t(0x0100 + k);
    return state;
}

u64 RecordFrame(const Stream& s, Records& rec) {
    const u32* p = s.words.data();
    const u32* const end = p + s.words.size();
    std::array<W::Value, W::kMaxValues> values;
    u64 sum = 0;
    while (p < end) {
        const u32 count = ((p[0] >> 16) & 0x3fff) + 1;
        N::DrawRecord record;
        if (((p[0] >> 8) & 0xff) == kOpNop && N::DecodeRecordNop(p, record)) {
            const u32 key = u32(record.index_addr >> 12);
            const G::State& state = *rec.states[key % kRecords];
            const u32 n = W::RegistersFromRecord(state, true, values);
            sum += n + values[n - 1].value + record.index_count;
        }
        p += count + 1;
    }
    return sum;
}

u64 TokenFrame(const Stream& s, Records& rec) {
    const u32* p = s.words.data();
    const u32* const end = p + s.words.size();
    alignas(64) u8 local[kPackedBytes];
    u64 sum = 0;
    while (p < end) {
        const u32 count = ((p[0] >> 16) & 0x3fff) + 1;
        if (((p[0] >> 8) & 0xff) == kOpNop && count >= 3 && p[1] == kTokenMagic) {
            const u64 id = u64(p[3]) << 32 | p[2];
            Slot& slot = rec.slots[id % kRecords];
            u32 full = 2;
            if (slot.state.compare_exchange_strong(full, 3, std::memory_order_acq_rel)) {
                std::memcpy(local, slot.packed, kPackedBytes);
                slot.state.store(2, std::memory_order_release);
                u64 v;
                std::memcpy(&v, local + (id % 32) * 8, 8);
                sum += v;
            }
        }
        p += count + 1;
    }
    return sum;
}

double Median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

struct Timing {
    u32 warm_frames, cold_frames;
};

template <class Body>
std::pair<double, double> UsPerDraw(Body&& body, const Timing& t, std::vector<u8>& evict) {
    for (u32 i = 0; i < 8; ++i) g_sink = g_sink + body();
    std::vector<double> warm, cold;
    for (u32 i = 0; i < t.warm_frames; ++i) {
        const auto t0 = Clock::now();
        g_sink = g_sink + body();
        warm.push_back(double(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count()));
    }
    for (u32 i = 0; i < t.cold_frames; ++i) {
        for (std::size_t at = 0; at < evict.size(); at += 64) evict[at] = u8(evict[at] + 1);
        const auto t0 = Clock::now();
        g_sink = g_sink + body();
        cold.push_back(double(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count()));
    }
    return {Median(warm) / 1000.0 / kDrawsPerFrame, Median(cold) / 1000.0 / kDrawsPerFrame};
}

void CheckWalk() {
    Stream s;
    AddDraw(s, Shape::Shader, 1);
    AddDraw(s, Shape::Same, 2);
    auto r = std::make_unique<Regs>();
    WalkFrame<PostDraw>(s, *r);
    Expect(r->draws == 2, "the walk finds both draw records");
    Expect(r->file[kSh + 0x4c] == 2 * 7919u && r->pipe[kSh + 0x4c] == 2 * 7919u, "the bind's VS user data reach the file and the stage B copy");
    Expect(r->file[kContext + 0x2d5] != 0, "a context register set by the shader change is applied");
    Expect(r->checksum != 0 && std::all_of(r->dirty.begin(), r->dirty.end(), [](u64 w) { return w == 0; }), "the checksum moved and the draw handed the dirty blocks over");
    Stream t;
    AddDraw(t, Shape::Pass, 3);
    auto q = std::make_unique<Regs>();
    WalkFrame<Apply>(t, *q);
    Expect(q->cb_extent[7] == 0x00780043u && q->db_extent != 0, "the target hints are read");
    Records rec;
    for (u32 i = 0; i < kRecords; ++i) rec.states.push_back(MakeState(i));
    std::array<W::Value, W::kMaxValues> values;
    const u32 n = W::RegistersFromRecord(*rec.states[5], true, values);
    Expect(n > 60 && n < W::kMaxValues, "a record gives its register values");
    for (Slot& slot : rec.slots) {
        std::memset(slot.packed, 0x11, kPackedBytes);
        slot.state.store(2);
    }
    Stream tokens;
    tokens.Token(7);
    tokens.Token(8);
    Expect(TokenFrame(tokens, rec) == 2 * 0x1111111111111111ull, "both tokens take their slot and read the packed record");
    Expect(RecordFrame(s, rec) != 0, "the record route reads both draws");
}
}

int main(int argc, char** argv) {
    const bool quick = argc > 1 && std::strcmp(argv[1], "--quick") == 0;
    CheckWalk();
    if (g_failed) {
        std::printf("packet-walk lab: %d checks failed\n", g_failed);
        return 1;
    }
    const Timing timing = quick ? Timing{6, 2} : Timing{300, 40};
    std::vector<u8> evict(quick ? std::size_t(1) << 20 : kEvictBytes, 1);

    struct Mix {
        const char* name;
        std::vector<std::pair<Shape, u32>> weights;
    };
    std::vector<Mix> mixes;
    for (u32 s = 0; s < kShapeNames.size(); ++s) mixes.push_back({kShapeNames[s], {{Shape(s), 1}}});
    mixes.push_back({"frame mix [E] 70/22/5/2/1", {{Shape::Same, 70}, {Shape::Buffer, 22}, {Shape::State, 5}, {Shape::Shader, 2}, {Shape::Pass, 1}}});

    std::printf("Packet-walk lab: %u draws a frame; warm = the frame's packets in cache, cold = %zu MiB written between frames; median of %u warm and %u cold frames\n",
                kDrawsPerFrame, evict.size() >> 20, timing.warm_frames, timing.cold_frames);
    std::printf("PM4 route, us/draw (warm / cold):\n");
    std::printf("| draw shape | packets/draw | dwords/draw | walk | +apply | +checksum | +stage B copy |\n|---|---|---|---|---|---|---|\n");
    for (const Mix& m : mixes) {
        const Frame f = MakeFrame(m.weights);
        auto regs = std::make_unique<Regs>();
        std::array<std::pair<double, double>, 4> us{};
        us[0] = UsPerDraw([&] { return WalkFrame<Walk>(f.stream, *regs); }, timing, evict);
        us[1] = UsPerDraw([&] { return WalkFrame<Apply>(f.stream, *regs); }, timing, evict);
        us[2] = UsPerDraw([&] { return WalkFrame<Checksum>(f.stream, *regs); }, timing, evict);
        us[3] = UsPerDraw([&] { return WalkFrame<PostDraw>(f.stream, *regs); }, timing, evict);
        std::printf("| %s | %.2f | %.1f |", m.name, f.packets, f.dwords);
        for (const auto& [warm, cold] : us) std::printf(" %.3f / %.3f |", warm, cold);
        std::printf("\n");
    }

    Records rec;
    for (u32 i = 0; i < kRecords; ++i) rec.states.push_back(MakeState(i));
    for (u32 i = 0; i < kRecords; ++i) {
        std::memcpy(rec.slots[i].packed, &rec.states[i]->render, kPackedBytes);
        rec.slots[i].state.store(2);
    }
    Stream records, tokens;
    for (u32 d = 0; d < kDrawsPerFrame; ++d) {
        records.Draw(d);
        tokens.Token(d);
    }
    const auto record_us = UsPerDraw([&] { return RecordFrame(records, rec); }, timing, evict);
    const auto token_us = UsPerDraw([&] { return TokenFrame(tokens, rec); }, timing, evict);
    std::printf("Token route, us/draw (warm / cold):\n| route | us/draw |\n|---|---|\n");
    std::printf("| sealed record NOP + GX record read as register values (%zu-byte State, %u records) | %.3f / %.3f |\n", sizeof(G::State), kRecords,
                record_us.first, record_us.second);
    std::printf("| 4-dword token + slot CAS + %u-byte packed record copy | %.3f / %.3f |\n", kPackedBytes, token_us.first, token_us.second);
    std::printf("packet-walk lab: checks passed (sink %llu)\n", static_cast<unsigned long long>(g_sink & 1));
    return 0;
}
