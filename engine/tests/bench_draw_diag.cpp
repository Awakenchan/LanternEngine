// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <xxhash.h>

#include "gpu/shim/lantern_switches.h"
#include "gpu/shim/engine/dynamic_state_skip.h"
#include "gpu/shim/engine/gx_whole_census.h"
#include "gpu/shim/engine/stageb_counts.h"
#include "gpu/shim/engine/texset_static.h"
#include "gpu/shim/engine/vertex_census.h"

namespace {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
namespace Counts = BbEngine::StageBCounts;
namespace Census = BbEngine::VertexCensus;
namespace Whole = BbEngine::GxWholeCensus;
namespace Dss = BbEngine::DynamicStateSkip;
namespace Static = BbEngine::TexsetStatic;

int failures = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

struct FakeEnv {
    std::vector<std::pair<std::string, std::string>> vars;
    std::vector<std::string> lines;
    std::vector<const char*> pointers;
    const char* Find(const char* name) const {
        for (const auto& [n, v] : vars) {
            if (n == name) return v.c_str();
        }
        return nullptr;
    }
    const char* const* Environment() {
        lines.clear();
        pointers.clear();
        for (const auto& [n, v] : vars) lines.push_back(n + "=" + v);
        for (const auto& l : lines) pointers.push_back(l.c_str());
        pointers.push_back(nullptr);
        return pointers.data();
    }
};

const char* FakeLookup(const char* name, void* context) {
    return static_cast<FakeEnv*>(context)->Find(name);
}

void Load(std::vector<std::pair<std::string, std::string>> vars) {
    FakeEnv env;
    env.vars = std::move(vars);
    Lantern::SwitchInput input;
    input.env = FakeLookup;
    input.context = &env;
    input.environment = env.Environment();
    Lantern::ReloadSwitches(input);
}

inline u64 Tsc() {
    return __builtin_ia32_rdtsc();
}

constexpr u32 kDraws = 1150;
constexpr u32 kUploadsA = 5;
constexpr u32 kPacketsPerDraw = 12;
constexpr u32 kConstantBuffers = 8192;
constexpr u32 kSizes[] = {64, 128, 256, 512, 1024, 384, 192, 768};
constexpr u32 kStreams = 3;
constexpr u32 kImages = 6;
constexpr u32 kBufferInfos = 8;
constexpr u32 kSetWrites = 14;
constexpr u32 kRegWords = 0xC000;

struct DescriptorBufferInfo {
    u64 buffer, offset, range;
};
struct ImageInfo {
    u64 sampler, view;
    u32 layout;
};
struct SetWrite {
    u32 binding, count, type;
};
struct VertexBinding {
    u32 binding, stride, rate, divisor;
};
struct VertexAttribute {
    u32 location, binding, format, offset;
};

struct Scene {
    std::vector<std::vector<u8>> constants;
    std::vector<u8> ring = std::vector<u8>(64u << 20);
    std::vector<u32> packets;
    std::vector<u32> regs = std::vector<u32>(kRegWords);
    std::vector<std::pair<u64, u64>> streams;
    std::vector<Dss::WordRange> ranges;
    Census::Buffers buffers;
    BbEngine::GxSealed::Registry registry{1u << 17};
    Scene() {
        constants.resize(kConstantBuffers);
        for (u32 i = 0; i < kConstantBuffers; ++i) {
            constants[i].resize(kSizes[i % std::size(kSizes)]);
            for (std::size_t b = 0; b < constants[i].size(); ++b) constants[i][b] = u8((i * 131u + b * 7u) & 0xff);
        }
        constexpr u32 kOps[] = {Whole::kOpSetContextReg, Whole::kOpSetShReg, Whole::kOpSetContextReg,
                                Whole::kOpSetUconfigReg, Whole::kOpIndexType, Whole::kOpNumInstances,
                                Whole::kOpSetShReg, Whole::kOpSetContextReg, Whole::kOpIndexBase,
                                Whole::kOpIndexBufferSize, Whole::kOpSetShReg, Whole::kOpDrawIndex2};
        static_assert(std::size(kOps) == kPacketsPerDraw);
        for (u32 op : kOps) packets.push_back((3u << 30) | (op << 8) | (((op == Whole::kOpDrawIndex2 ? 4u : 6u) - 1) << 16));
        constexpr u32 kBuffers = 40000;
        for (u32 i = 0; i < kBuffers; ++i) buffers.Add(0x100000000ull + u64(i) * 0x3000, 0x2000, (i & 7) == 0);
        registry.TrackRetired();
        for (u32 i = 0; i < kBuffers; ++i) {
            if (i & 7) registry.Seal(0x100000000ull + u64(i) * 0x3000, 0x2000);
        }
        for (u32 i = 0; i < kDraws * kStreams; ++i) {
            const u32 buffer = (i * 2654435761u) % kBuffers;
            streams.push_back({0x100000000ull + u64(buffer) * 0x3000 + (i % 3) * 0x100, 0x400});
        }
        constexpr u32 kRangeWords[] = {1, 1, 1, 2, 8, 1, 2, 2, 32, 1, 4, 1, 1, 1, 96, 1, 1, 1, 1, 1, 1, 1, 6, 1};
        u32 at = 0xA000;
        for (u32 words : kRangeWords) {
            ranges.push_back({at, words});
            at += words + 3;
        }
    }
};

struct StageA {
    bool diag = false;
    Counts::ShareTable share;
    Whole::Window census;
    u64 ring_at = 0, sink = 0;

    void Draw(Scene& s, u32 draw) {
        if (diag) {
            Counts::NewDraw(share);
            Counts::MaybePublish(share, Counts::g_totals.share_a);
        }
        for (u32 p = 0; p < kPacketsPerDraw; ++p) {
            const u32 header = s.packets[p];
            sink += header;
            if (diag) {
                const u32 opcode = (header >> 8) & 0xff;
                const u32 count = ((header >> 16) & 0x3fff) + 1;
                Whole::NotePm4(census, opcode, count + 1, false, false);
            }
        }
        for (u32 k = 0; k < kUploadsA; ++k) {
            const auto& source = s.constants[(draw * 37u + k * 1031u) % kConstantBuffers];
            const u64 size = source.size();
            if (ring_at + size > s.ring.size()) ring_at = 0;
            const auto copy = [&] {
                std::memcpy(s.ring.data() + ring_at, source.data(), size);
                ring_at = (ring_at + size + 255) & ~u64(255);
            };
            if (!diag) {
                copy();
                continue;
            }
            const u64 start = Tsc();
            copy();
            const u64 copied = Tsc() - start;
            const u64 hash_start = Tsc();
            const u64 hash = XXH3_64bits(source.data(), size);
            Counts::NoteUpload(share, hash, size, copied, Tsc() - hash_start);
            Counts::MaybePublish(share, Counts::g_totals.share_a);
        }
        if (diag) {
            Whole::DrawFacts facts;
            facts.token = true;
            facts.records_on = true;
            facts.records_used = true;
            facts.record = (draw & 1) != 0;
            Whole::NoteToken(census, facts);
        }
    }
};

struct StageB {
    bool diag = false;
    Counts::ShareTable share;
    Counts::BindState binds;
    std::unique_ptr<Census::Memo> memo = std::make_unique<Census::Memo>();
    Census::Ring ring{0x900000000ull, 64ull << 20};
    Dss::Snapshot dss;
    Dss::Totals dss_totals;
    Dss::ThreadTally dss_tally{&dss_totals};
    Static::Tally texsets;
    std::vector<u8> stream = std::vector<u8>(16u << 20);
    u64 stream_at = 0, sink = 0;
    std::array<u64, kStreams> host_buffers{}, host_offsets{}, host_sizes{}, host_strides{};
    std::array<VertexBinding, kStreams> bindings{};
    std::array<VertexAttribute, 6> attributes{};
    std::array<DescriptorBufferInfo, kBufferInfos> buffer_infos{};
    std::array<ImageInfo, kImages> image_infos{};
    std::array<SetWrite, kSetWrites> set_writes{};
    std::array<u32, 16> ud_regs{};
    std::array<u8, 32> buf_offsets{};
    std::array<u32, 16> flat{};

    void NoteDrawBinds(Counts::BindSample& sample, u32 draw) {
        u64 vertex = XXH3_64bits_withSeed(host_buffers.data(), sizeof host_buffers, kStreams);
        vertex = XXH3_64bits_withSeed(host_offsets.data(), sizeof host_offsets, vertex);
        vertex = XXH3_64bits_withSeed(host_sizes.data(), sizeof host_sizes, vertex);
        vertex = XXH3_64bits_withSeed(host_strides.data(), sizeof host_strides, vertex);
        for (const auto& b : bindings) vertex = XXH3_64bits_withSeed(&b, sizeof b, vertex);
        for (const auto& a : attributes) vertex = XXH3_64bits_withSeed(&a, sizeof a, vertex);
        sample.key[Counts::BindVertex] = vertex;
        sample.known[Counts::BindVertex] = sample.bound[Counts::BindVertex] = true;
        const u64 index[3] = {0x1234, u64(draw & 3) * 256, 1};
        sample.key[Counts::BindIndex] = XXH3_64bits(index, sizeof index);
        sample.known[Counts::BindIndex] = sample.bound[Counts::BindIndex] = true;
        u64 descriptors = XXH3_64bits_withSeed(buffer_infos.data(), sizeof buffer_infos, sample.key[Counts::BindDescriptors]);
        for (const auto& image : image_infos) descriptors = XXH3_64bits_withSeed(&image, sizeof image, descriptors);
        for (const auto& write : set_writes) descriptors = XXH3_64bits_withSeed(&write, sizeof write, descriptors);
        sample.key[Counts::BindDescriptors] = descriptors;
        sample.known[Counts::BindDescriptors] = sample.bound[Counts::BindDescriptors] = true;
        const float scale[4] = {0.0f, 0.0f, 1.0f, 1.0f};
        u64 pushed = XXH3_64bits(scale, sizeof scale);
        pushed = XXH3_64bits_withSeed(ud_regs.data(), sizeof ud_regs, pushed);
        pushed = XXH3_64bits_withSeed(buf_offsets.data(), sizeof buf_offsets, pushed);
        const u32 tail[2] = {draw & 1, 1920};
        sample.key[Counts::BindPush] = XXH3_64bits_withSeed(tail, sizeof tail, pushed);
        sample.known[Counts::BindPush] = sample.bound[Counts::BindPush] = true;
        sample.key[Counts::BindPipeline] = 0x5000 + (draw % 40);
        sample.known[Counts::BindPipeline] = sample.bound[Counts::BindPipeline] = true;
        Counts::NoteDraw(binds, sample, Counts::ScopeOf(draw / 200, 0, binds.breaks));
        Counts::MaybePublish(binds);
    }

    void VertexCensus(Scene& s, u32 draw) {
        Census::Draw counted(*memo);
        for (u32 k = 0; k < kStreams; ++k) {
            const auto& [a, size] = s.streams[draw * kStreams + k];
            const Census::Class kind = Census::Classify(&s.buffers, *memo, ring, a, size);
            counted.Stream(kind, Census::Arena, ring.Holds(a, size));
            counted.Sorted(Census::Sort(&s.registry, *memo, kind, a, size, Census::Arena, 1));
        }
        counted.Finish();
        const u64 index = s.streams[draw * kStreams].first + 0x1000;
        const Census::Class kind = Census::Classify(&s.buffers, *memo, ring, index, 0x300);
        Census::Index(*memo, kind, Census::Arena);
        Census::IndexFate(*memo, Census::Sort(&s.registry, *memo, kind, index, 0x300, Census::Arena, 1));
        Census::Flush(*memo);
    }

    void Draw(Scene& s, u32 draw) {
        Counts::BindSample sample{};
        if (diag) {
            Counts::NewDrawIn(share, draw / 200);
            Counts::MaybePublish(share, Counts::g_totals.share_b);
        }
        const u64 bind_start = diag ? Tsc() : 0;
        const u64 vertex_start = diag ? Tsc() : 0;
        for (u32 k = 0; k < kStreams; ++k) sink += s.streams[draw * kStreams + k].first;
        if (diag) {
            const u64 vertex = Tsc();
            sample.cycles[Counts::BindVertex] += vertex - vertex_start;
            sample.cycles[Counts::BindIndex] += Tsc() - vertex;
            VertexCensus(s, draw);
        }
        flat[0] = draw;
        const u64 upload_start = diag ? Tsc() : 0;
        if (stream_at + sizeof flat > stream.size()) stream_at = 0;
        std::memcpy(stream.data() + stream_at, flat.data(), sizeof flat);
        stream_at += 256;
        if (diag) {
            const u64 copied = Tsc() - upload_start;
            const u64 hash_start = Tsc();
            const u64 hash = XXH3_64bits(flat.data(), sizeof flat);
            Counts::NoteUpload(share, hash, sizeof flat, copied, Tsc() - hash_start);
            Counts::MaybePublish(share, Counts::g_totals.share_b);
            const u64 spent = Tsc() - bind_start;
            sample.cycles[Counts::BindDescriptors] += spent;
            const u64 descriptors_start = Tsc();
            sample.cycles[Counts::BindDescriptors] += Tsc() - descriptors_start;
            std::array<Static::ImageFacts, kImages> facts{};
            for (u32 i = 0; i < kImages; ++i) {
                facts[i].held = true;
                facts[i].target = i == 0 && (draw & 7) == 0;
            }
            Static::Add(texsets, Static::ClassifySet(std::span(facts.data(), kImages), true));
        }
        if (diag) {
            if ((draw & 3) == 0) s.regs[s.ranges[14].first + (draw & 15)] = draw;
            std::array<u32, 18> extras{};
            extras[0] = draw & 1;
            const Dss::Facts facts =
                Dss::Observe(dss, Dss::Off, this, false, s.regs.data(), s.ranges, extras);
            const Dss::Action action = Dss::Decide(facts);
            Dss::Settle(dss, action, this);
            Dss::Count(dss_tally, facts.reason, action, draw / kDraws);
            NoteDrawBinds(sample, draw);
        }
    }
};

template <typename Stage>
double UsPerDraw(Scene& scene, Stage& stage, int frames) {
    double best = 1e30;
    for (int round = 0; round < 5; ++round) {
        const auto start = std::chrono::steady_clock::now();
        for (int f = 0; f < frames; ++f) {
            for (u32 d = 0; d < kDraws; ++d) stage.Draw(scene, d);
        }
        const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
        best = std::min(best, us / (double(frames) * kDraws));
    }
    return best;
}

u64 Uploads(const Counts::ShareTable& t) {
    return t.tally[Counts::Uploads] + Counts::g_totals.share_a[Counts::Uploads].load() +
           Counts::g_totals.share_b[Counts::Uploads].load();
}

void Bench(bool timed) {
    Scene scene;
    const int frames = timed ? 40 : 1;

    Load({{"BB_FRAME_STATS", "1"}});
    Expect(Lantern::Switches::Get().frame_stats && !Lantern::DrawDiag(), "BB_FRAME_STATS=1 alone keeps the draw diagnostics off");
    StageA a_off;
    StageB b_off;
    a_off.diag = b_off.diag = Lantern::DrawDiag();
    const double a_off_us = UsPerDraw(scene, a_off, frames);
    const double b_off_us = UsPerDraw(scene, b_off, frames);
    Expect(Uploads(a_off.share) == 0 && Whole::Total(a_off.census) == 0, "stats alone: no constant hashing, no GX whole census on stage A");
    Expect(Uploads(b_off.share) == 0 && b_off.memo->counts.lookups == 0 && b_off.texsets.hits == 0 &&
               b_off.dss_tally.counts[Dss::Draws] == 0 && b_off.binds.tally[Counts::BindDraws] == 0,
           "stats alone: no vertex census, bind hashing, texture set or dynamic state census on stage B");

    Load({{"BB_FRAME_STATS", "1"}, {"BB_DRAW_DIAG", "1"}});
    Expect(Lantern::DrawDiag(), "BB_FRAME_STATS=1 with BB_DRAW_DIAG=1 turns the draw diagnostics on");
    StageA a_on;
    StageB b_on;
    a_on.diag = b_on.diag = Lantern::DrawDiag();
    const double a_on_us = UsPerDraw(scene, a_on, frames);
    const double b_on_us = UsPerDraw(scene, b_on, frames);
    Expect(Uploads(a_on.share) > 0 && Whole::Total(a_on.census) > 0, "draw diagnostics: stage A hashes constants and counts packets");
    Expect(b_on.memo->counts.lookups > 0 && b_on.texsets.hits > 0 && b_on.dss_tally.counts[Dss::Draws] +
               b_on.dss_totals.published[Dss::Draws].load() > 0 && Counts::g_totals.binds[Counts::BindDraws].load() +
               b_on.binds.tally[Counts::BindDraws] > 0,
           "draw diagnostics: stage B runs every census");

    if (!timed) return;
    const auto ms = [](double us) { return us * kDraws / 1000.0; };
    std::printf("draw-diag bench (model, %u draws a frame): stage A %.3f us a draw with BB_FRAME_STATS=1 only, %.3f with "
                "BB_DRAW_DIAG=1 (+%.3f us, +%.2f ms a frame); stage B %.3f only, %.3f with it (+%.3f us, +%.2f ms a frame)\n",
                kDraws, a_off_us, a_on_us, a_on_us - a_off_us, ms(a_on_us - a_off_us), b_off_us, b_on_us,
                b_on_us - b_off_us, ms(b_on_us - b_off_us));
    std::printf("draw-diag bench sinks: %llu %llu %llu %llu\n", (unsigned long long)a_off.sink,
                (unsigned long long)a_on.sink, (unsigned long long)b_off.sink, (unsigned long long)b_on.sink);
}
}

int main(int argc, char** argv) {
    const bool timed = argc > 1 && std::strcmp(argv[1], "--bench") == 0;
    Bench(timed);
    if (failures) {
        std::printf("draw-diag-test: %d failed\n", failures);
        return 1;
    }
    std::printf("draw-diag-test: ok\n");
    return 0;
}
