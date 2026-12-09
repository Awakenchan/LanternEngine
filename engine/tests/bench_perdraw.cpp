// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <random>
#include <unordered_map>
#include <vector>

#include <vulkan/vulkan_core.h>

#include "gpu/shim/engine/gx_bindings.h"
#include "gpu/shim/engine/gx_fill_runs.h"
#include "gpu/shim/engine/gx_sealed.h"
#include "gpu/shim/engine/ring_constants.h"

namespace {
namespace Gx = BbEngine::GxBindings;
namespace Runs = BbEngine::GxFillRuns;
using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using Clock = std::chrono::steady_clock;

constexpr u32 kDrawsPerFrame = 1150;
constexpr u32 kFrames = 200;
constexpr u32 kRuns = 7;
constexpr u32 kShaders = 160;
constexpr u32 kFirstFlat = 16;

volatile u64 g_sink = 0;

double Median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

template <class Body>
double NsPerDraw(Body&& body) {
    std::vector<double> runs;
    body(kDrawsPerFrame * 4);
    for (u32 r = 0; r < kRuns; ++r) {
        const auto t0 = Clock::now();
        body(kDrawsPerFrame * kFrames);
        const double ns = double(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
        runs.push_back(ns / (kDrawsPerFrame * kFrames));
    }
    return Median(runs);
}

struct Shader {
    u64 hash;
    u32 flat_size;
    std::vector<u32> inputs;
    std::vector<Gx::Entry> entries;
    std::vector<u32> flat;
};

u32 Input(u32 kind, u32 reg, u32 slot, u32 extra = 0) {
    return kind | reg << 8 | slot << 16 | extra << 24;
}

Shader MakeVs(u32 id, std::mt19937& rng) {
    Shader s;
    s.hash = 0x1000 + id;
    s.inputs = {Input(Gx::Constant, 0, 0), Input(Gx::Constant, 4, 1), Input(Gx::ConstantTable, 8, 0)};
    const u32 tables = 1 + rng() % 2;
    for (u32 t = 0; t < tables; ++t) {
        for (u32 w = 0; w < 4; ++w) s.entries.push_back({8, 0, (2 + t) * 4 + w});
    }
    s.flat_size = kFirstFlat + u32(s.entries.size());
    s.flat.assign(s.flat_size, 0);
    return s;
}

Shader MakePs(u32 id, std::mt19937& rng) {
    Shader s;
    s.hash = 0x2000 + id;
    s.inputs = {Input(Gx::Constant, 0, 0), Input(Gx::ViewTable, 4, 0), Input(Gx::SamplerTable, 6, 0),
                Input(Gx::Constant, 8, 1)};
    const u32 views = 4 + rng() % 6;
    for (u32 v = 0; v < views; ++v) {
        for (u32 w = 0; w < 8; ++w) s.entries.push_back({4, 0, v * 8 + w});
    }
    for (u32 v = 0; v < views; ++v) {
        for (u32 w = 0; w < 4; ++w) s.entries.push_back({6, 0, v * 4 + w});
    }
    s.flat_size = kFirstFlat + u32(s.entries.size());
    s.flat.assign(s.flat_size, 0);
    return s;
}

void FillState(Gx::State& state, const Shader& vs, const Shader& ps, std::mt19937& rng) {
    std::memset(&state, 0, sizeof state);
    state.record = rng() | 1;
    for (u32 s = 0; s < Gx::kStages; ++s) {
        Gx::Stage& stage = state.stages[s];
        Gx::Clear(stage);
        const Shader& sh = s == 0 ? vs : ps;
        stage.shader = sh.hash;
        stage.count = u32(sh.inputs.size());
        std::copy(sh.inputs.begin(), sh.inputs.end(), stage.inputs);
        stage.inputs_hash = Gx::InputsHash(stage.inputs, stage.count);
        u32 words[8];
        for (u32 c = 0; c < 4; ++c) {
            for (u32& w : words) w = rng();
            stage.constants[c] = Gx::Add(state, words, 4);
        }
        if (s == 1) {
            for (u32 v = 0; v < 10; ++v) {
                for (u32& w : words) w = rng();
                stage.views[v] = Gx::Add(state, words, 8);
            }
            for (u32 v = 0; v < 10; ++v) {
                for (u32& w : words) w = rng();
                stage.samplers[v] = Gx::Add(state, words, 4);
            }
        }
    }
    state.render.blend[0] = rng();
    state.render.color_valid = 0x3;
    state.render.depth_valid = 1;
    state.render.viewports = 1;
    state.render.viewport[2] = 1920;
    state.render.viewport[3] = 1080;
    state.render.viewport[5] = 1;
    for (auto& t : state.render.targets) {
        for (u32& w : t) w = rng();
    }
}

struct FillOp {
    u16 flat;
    u8 dynamic;
    Gx::Fill fill;
    u32 offset;
};
struct FillPlan {
    const Shader* info = nullptr;
    u64 shader = 0;
    u64 inputs_hash = 0;
    u32 size = 0;
    std::vector<FillOp> ops;
    Gx::Reason reason = Gx::Covered;
    Runs::Program runs;
};

struct Scene {
    std::vector<Shader> vs, ps;
    std::vector<Gx::State> states;
    std::vector<std::pair<u32, u32>> pairs;
    Scene() {
        std::mt19937 rng(7);
        for (u32 i = 0; i < kShaders; ++i) {
            vs.push_back(MakeVs(i, rng));
            ps.push_back(MakePs(i, rng));
        }
        states.resize(kDrawsPerFrame);
        for (u32 d = 0; d < kDrawsPerFrame; ++d) {
            const u32 a = rng() % kShaders, b = rng() % kShaders;
            pairs.push_back({a, b});
            FillState(states[d], vs[a], ps[b], rng);
        }
    }
};

template <bool UseRuns>
Gx::Reason Fill(Scene& scene, u32 draw, std::unordered_map<u64, FillPlan>& plans, std::vector<Gx::Fill>& fills) {
    const Gx::State* state = &scene.states[draw % kDrawsPerFrame];
    const auto [a, b] = scene.pairs[draw % kDrawsPerFrame];
    Shader* stages[2] = {&scene.vs[a], &scene.ps[b]};
    Gx::Reason bindings = Gx::Covered;
    for (u32 s = 0; s < Gx::kStages; ++s) {
        Shader* info = stages[s];
        const Gx::Stage& stage = state->stages[s];
        auto& flat = info->flat;
        const u32 size = u32(flat.size());
        if (plans.size() > 8192) {
            plans.clear();
        }
        FillPlan& plan = plans[reinterpret_cast<u64>(info) * 0x9E3779B97F4A7C15ull ^ stage.shader];
        if (plan.info != info || plan.shader != stage.shader || plan.inputs_hash != stage.inputs_hash || plan.size != size) {
            plan.info = info;
            plan.shader = stage.shader;
            plan.inputs_hash = stage.inputs_hash;
            plan.size = size;
            plan.ops.clear();
            fills.assign(size, Gx::Fill{});
            const Gx::Plan entries{info->entries.data(), u32(info->entries.size()), true};
            plan.reason = size > 0xffff ? Gx::Outside : Gx::Prepare(stage, entries, size, fills.data());
            for (u32 f = 0; f < size && plan.reason == Gx::Covered; ++f) {
                if (fills[f].from == Gx::FromNone) {
                    continue;
                }
                const bool table = f >= kFirstFlat;
                const auto* entry = table ? &info->entries[f - kFirstFlat] : nullptr;
                plan.ops.push_back({u16(f), u8(entry && entry->expr_len), fills[f], entry ? entry->offset : 0});
            }
            if constexpr (UseRuns) {
                std::vector<Runs::Op> ops;
                for (const FillOp& op : plan.ops) ops.push_back({op.flat, op.dynamic, op.fill, op.offset});
                Runs::Build(ops.data(), u32(ops.size()), plan.runs);
            }
        }
        Gx::Reason reason = state->reason != Gx::Covered ? static_cast<Gx::Reason>(state->reason) : plan.reason;
        u32* out = flat.data();
        if constexpr (UseRuns) {
            if (reason == Gx::Covered) {
                reason = Runs::Run(plan.runs, *state, s, out, [](const Runs::Op&, const u32*) { return 0u; });
            }
        } else {
            for (const FillOp& op : plan.ops) {
                if (reason != Gx::Covered) {
                    break;
                }
                reason = Gx::Value(*state, s, op.fill, op.offset, out[op.flat]);
            }
        }
        if (reason != Gx::Covered) {
            bindings = bindings == Gx::Covered ? reason : bindings;
        }
    }
    return bindings;
}

struct RegisterSide {
    std::vector<u32> reg_array = std::vector<u32>(0x10000);
    std::array<std::pair<u16, u32>, 256> out{};
    Gx::RenderMemo last;
    u64 registers = 0, differ = 0;
};

u32 Registers(const Gx::State& state, RegisterSide& side) {
    std::array<Gx::Register, Gx::kMaxRegisters> list;
    const bool unchanged = Gx::Unchanged(side.last, state.render);
    const u32 count = !unchanged ? Gx::Registers(state.render, list.data()) : 0;
    u32 differing = 0;
    for (u32 i = 0; i < count; ++i) {
        const u32 old = side.reg_array[0xa000 + list[i].index];
        ++side.registers;
        side.differ += old != list[i].value;
        if (old != list[i].value && differing < side.out.size()) {
            side.out[differing++] = {list[i].index, list[i].value};
        }
    }
    if (count) {
        Gx::Keep(side.last, state.render, differing == 0);
    }
    return count;
}

struct PendingReads {
    static constexpr u64 Shifts[3] = {8, 14, 20};
    static constexpr u64 Limits[2] = {4096, 256 * 1024};
    static constexpr u32 Bits = 16;
    std::array<std::vector<u64>, 3> tables{std::vector<u64>(1u << Bits), std::vector<u64>(1u << Bits),
                                           std::vector<u64>(1u << Bits)};
    std::array<std::vector<u64>, 2> rollups{std::vector<u64>(1u << Bits), std::vector<u64>(1u << Bits)};
    static u64 Slot(u64 granule, u32 level) {
        return ((granule * 4 + level) * 0x9E3779B97F4A7C15ull) >> (64 - Bits);
    }
    static void Raise(std::vector<u64>& table, u32 level, u32 shift, u64 address, u64 size, u64 packet) {
        for (u64 g = address >> shift; g <= (address + size - 1) >> shift; ++g) {
            u64& slot = table[Slot(g, level)];
            slot = std::max(slot, packet);
        }
    }
    void Note(u64 address, u64 size, u64 packet) {
        const u32 level = size <= Limits[0] ? 0 : size <= Limits[1] ? 1 : 2;
        Raise(tables[level], level, Shifts[level], address, size, packet);
        if (level == 0) Raise(rollups[0], 0, Shifts[1], address, size, packet);
        if (level <= 1) Raise(rollups[1], 1, Shifts[2], address, size, packet);
    }
};

struct WriteSide {
    BbEngine::GxSealed::Registry sealed{1u << 16};
    BbEngine::RingConstants::QueuedWrites<BbEngine::RingConstants::kQueuedWrites> ring;
    PendingReads table;
    std::vector<u64> granules = std::vector<u64>(1u << 14);
    u64 ring_base = 0x1100000000ull, ring_end = 0x1100000000ull + (64u << 20);
    u64 packet = 0;
    WriteSide() {
        for (u32 i = 0; i < 1300; ++i) sealed.Seal(0x1000000000ull + u64(i) * 0x40000, 0x20000);
    }
    void Note(u64 address, u64 size, u8 writer) {
        sealed.RetireRange(address, size, BbEngine::GxSealed::ByGpuWrite);
        if (BbEngine::RingConstants::Overlaps(address, size, ring_base, ring_end - ring_base)) {
            ring.Push({address, size, packet, static_cast<BbEngine::RingConstants::Writer>(writer)},
                      [this](u64 p) { return p + 64 < packet; });
        }
        ++packet;
        table.Note(address, size, packet);
        const u64 first = address >> 20, last = (address + size - 1) >> 20;
        for (u64 g = first; g <= last && g - first < 64; ++g) {
            const u64 at = std::min<u64>(g, granules.size() * 64 - 1);
            granules[at >> 6] |= u64(1) << (at & 63);
        }
    }
};

class Chunk {
public:
    static constexpr size_t Capacity = 128 * 1024;
    struct Base {
        Base* next = nullptr;
        virtual ~Base() = default;
        virtual void Execute(VkCommandBuffer) = 0;
    };
    template <class F>
    struct Typed final : Base {
        explicit Typed(F&& f) : func(std::move(f)) {}
        void Execute(VkCommandBuffer cmd) override { func(cmd); }
        F func;
    };
    template <class F>
    void Push(F&& func) {
        using C = Typed<std::decay_t<F>>;
        size_t offset = (used + alignof(C) - 1) & ~(alignof(C) - 1);
        if (offset + sizeof(C) > Capacity) {
            Reset();
            offset = 0;
        }
        auto* c = new (storage + offset) C(std::forward<F>(func));
        if (last) last->next = c; else first = c;
        last = c;
        used = offset + sizeof(C);
    }
    void Reserve(size_t bytes) {
        if (Capacity - used < bytes + 1024) Reset();
    }
    template <class T>
    const T* Data(const T* data, size_t count) {
        const size_t offset = (used + alignof(T) - 1) & ~(alignof(T) - 1);
        T* dst = reinterpret_cast<T*>(storage + offset);
        std::memcpy(dst, data, count * sizeof(T));
        used = offset + count * sizeof(T);
        return dst;
    }
    void Reset() {
        for (Base* c = first; c;) {
            Base* next = c->next;
            g_sink += reinterpret_cast<std::uintptr_t>(c) & 1;
            c->~Base();
            c = next;
        }
        first = last = nullptr;
        used = 0;
    }

private:
    alignas(64) std::byte storage[Capacity];
    size_t used = 0;
    Base* first = nullptr;
    Base* last = nullptr;
};

struct DescriptorDraw {
    u32 buffers, images, samplers;
};

struct DescriptorSide {
    std::unique_ptr<Chunk> chunk = std::make_unique<Chunk>();
    std::vector<VkWriteDescriptorSet> writes = std::vector<VkWriteDescriptorSet>(64);
    std::vector<VkDescriptorBufferInfo> buffer_infos;
    std::vector<VkDescriptorImageInfo> image_infos;
    std::array<u8, 128> push{};
    u64 ring_offset = 0;
    void Draw(const DescriptorDraw& d, u32 draw) {
        buffer_infos.clear();
        image_infos.clear();
        u32 w = 0;
        for (u32 b = 0; b < d.buffers; ++b) {
            ring_offset += 256;
            buffer_infos.push_back({reinterpret_cast<VkBuffer>(u64(0x1000 + b)), ring_offset, 256});
            auto& write = writes[w++];
            write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, b, 0, 1,
                     VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &buffer_infos.back(), nullptr};
        }
        for (u32 i = 0; i < d.images; ++i) {
            image_infos.push_back({VK_NULL_HANDLE, reinterpret_cast<VkImageView>(u64(0x2000 + i + draw % 7)),
                                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
            auto& write = writes[w++];
            write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, d.buffers + i, 0, 1,
                     VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &image_infos.back(), nullptr, nullptr};
        }
        for (u32 i = 0; i < d.samplers; ++i) {
            image_infos.push_back({reinterpret_cast<VkSampler>(u64(0x3000 + i)), VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED});
            auto& write = writes[w++];
            write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, d.buffers + d.images + i, 0, 1,
                     VK_DESCRIPTOR_TYPE_SAMPLER, &image_infos.back(), nullptr, nullptr};
        }
        std::memcpy(push.data(), &draw, sizeof draw);
        chunk->Push([p = push](VkCommandBuffer) { g_sink += p[0]; });
        const size_t bytes = w * sizeof(VkWriteDescriptorSet) + image_infos.size() * sizeof(VkDescriptorImageInfo) +
                             buffer_infos.size() * sizeof(VkDescriptorBufferInfo) + 256;
        chunk->Reserve(bytes);
        const auto* ws = chunk->Data(writes.data(), w);
        const auto* is = chunk->Data(image_infos.data(), image_infos.size());
        const auto* bs = chunk->Data(buffer_infos.data(), buffer_infos.size());
        auto* patched = const_cast<VkWriteDescriptorSet*>(ws);
        for (u32 i = 0; i < w; ++i) {
            if (patched[i].pImageInfo) patched[i].pImageInfo = is + (patched[i].pImageInfo - image_infos.data());
            if (patched[i].pBufferInfo) patched[i].pBufferInfo = bs + (patched[i].pBufferInfo - buffer_infos.data());
        }
        chunk->Push([ws, w](VkCommandBuffer) { g_sink += ws[w - 1].dstBinding; });
    }
};

struct GuestBuffer {
    u64 base_address;
    u64 size;
    u32 stride;
};

struct VertexSide {
    std::unique_ptr<Chunk> chunk = std::make_unique<Chunk>();
    std::unordered_map<u64, std::pair<u64, u64>> memo;
    std::vector<VkVertexInputBindingDescription2EXT> bindings;
    std::vector<VkVertexInputAttributeDescription2EXT> attributes;
    std::vector<VkBuffer> host_buffers;
    std::vector<VkDeviceSize> host_offsets;
    std::array<u64, 8> vkeys{};
    std::array<GuestBuffer, 8> vsharps{};
    struct Range {
        u64 base, end, buffer, offset;
    };
    void Draw(const GuestBuffer* guest, u32 streams) {
        for (u32 j = 0; j < streams; ++j) {
            vsharps[j] = guest[j];
            vkeys[j] = guest[j].base_address * 0x9E3779B97F4A7C15ull | 1;
        }
        std::array<Range, 8> ranges{}, merged{};
        u32 n = 0, m = 0;
        for (u32 i = 0; i < streams; ++i) ranges[n++] = {guest[i].base_address, guest[i].base_address + guest[i].size, 0, 0};
        std::sort(ranges.begin(), ranges.begin() + n, [](const Range& a, const Range& b) { return a.base < b.base; });
        merged[m++] = ranges[0];
        for (u32 i = 0; i < n; ++i) {
            if (merged[m - 1].end < ranges[i].base) merged[m++] = ranges[i];
            else merged[m - 1].end = std::max(merged[m - 1].end, ranges[i].end);
        }
        const auto key_of = [&](u64 base) -> u64 {
            for (u32 j = 0; j < streams; ++j) {
                if (vsharps[j].base_address == base) return vkeys[j];
            }
            return 0;
        };
        for (u32 r = 0; r < m; ++r) {
            u64 key = 0x9E3779B97F4A7C15ull;
            for (u32 i = 0; i < streams && key; ++i) {
                if (guest[i].base_address < merged[r].base || guest[i].base_address >= merged[r].end) continue;
                const u64 part = key_of(guest[i].base_address);
                key = part ? (key ^ part) * 0x100000001B3ull | 1 : 0;
            }
            auto [it, fresh] = memo.try_emplace(key, std::pair<u64, u64>{0x5000 + key % 97, merged[r].base & 0xffff});
            merged[r].buffer = it->second.first;
            merged[r].offset = it->second.second;
        }
        host_buffers.clear();
        host_offsets.clear();
        bindings.clear();
        attributes.clear();
        for (u32 i = 0; i < streams; ++i) {
            const Range* hit = std::find_if(merged.data(), merged.data() + m, [&](const Range& r) {
                return guest[i].base_address >= r.base && guest[i].base_address < r.end;
            });
            host_buffers.push_back(reinterpret_cast<VkBuffer>(hit->buffer));
            host_offsets.push_back(hit->offset + guest[i].base_address - hit->base);
            bindings.push_back({VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT, nullptr, i, guest[i].stride,
                                VK_VERTEX_INPUT_RATE_VERTEX, 1});
            attributes.push_back({VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT, nullptr, i, i,
                                  VK_FORMAT_R32G32B32_SFLOAT, 0});
        }
        chunk->Reserve(bindings.size() * sizeof(bindings[0]) + attributes.size() * sizeof(attributes[0]) + streams * 32 + 128);
        const auto* bd = chunk->Data(bindings.data(), bindings.size());
        const auto* at = chunk->Data(attributes.data(), attributes.size());
        chunk->Push([bd, at, streams](VkCommandBuffer) { g_sink += bd[streams - 1].stride + at[0].location; });
        const auto* hb = chunk->Data(host_buffers.data(), streams);
        const auto* ho = chunk->Data(host_offsets.data(), streams);
        chunk->Push([hb, ho, streams](VkCommandBuffer) { g_sink += ho[streams - 1] + (hb[0] != VK_NULL_HANDLE); });
    }
};

int Run() {
    Scene scene;
    std::printf("bench_perdraw: %u draws a frame, %u frames a run, median of %u runs; State %zu bytes\n", kDrawsPerFrame,
                kFrames, kRuns, sizeof(Gx::State));

    std::unordered_map<u64, FillPlan> plans;
    std::vector<Gx::Fill> fills;
    u64 covered = 0;
    const double fill_ns = NsPerDraw([&](u32 draws) {
        for (u32 d = 0; d < draws; ++d) covered += Fill<false>(scene, d, plans, fills) == Gx::Covered;
    });
    u64 ops = 0;
    for (auto& [k, p] : plans) ops += p.ops.size();
    std::printf("A1 ApplyGxRecord flat fill (Gx::Value per word): %.1f ns a draw; %.1f fill ops a stage plan; covered %.0f%%\n",
                fill_ns, double(ops) / double(plans.size()), 100.0 * double(covered) / double(kDrawsPerFrame * (4 + kFrames * kRuns)));

    std::vector<std::vector<u32>> reference;
    for (auto& s : scene.vs) reference.push_back(s.flat);
    for (auto& s : scene.ps) reference.push_back(s.flat);

    std::unordered_map<u64, FillPlan> run_plans;
    const double runs_ns = NsPerDraw([&](u32 draws) {
        for (u32 d = 0; d < draws; ++d) covered += Fill<true>(scene, d, run_plans, fills) == Gx::Covered;
    });
    u64 run_count = 0;
    for (auto& [k, p] : run_plans) run_count += p.runs.runs.size();
    std::printf("A1' flat fill as copy runs (gx_fill_runs.h): %.1f ns a draw; %.1f runs a stage plan\n", runs_ns,
                double(run_count) / double(run_plans.size()));

    for (u32 d = 0; d < kDrawsPerFrame; ++d) {
        std::vector<u32> before[2];
        const auto [a, b] = scene.pairs[d];
        Fill<false>(scene, d, plans, fills);
        before[0] = scene.vs[a].flat;
        before[1] = scene.ps[b].flat;
        std::fill(scene.vs[a].flat.begin(), scene.vs[a].flat.end(), 0xdeadbeef);
        std::fill(scene.ps[b].flat.begin(), scene.ps[b].flat.end(), 0xdeadbeef);
        Fill<true>(scene, d, run_plans, fills);
        if (before[0] != scene.vs[a].flat || before[1] != scene.ps[b].flat) {
            std::printf("FAIL: copy runs differ from Gx::Value at draw %u\n", d);
            return 1;
        }
    }

    RegisterSide regs;
    const double regs_ns = NsPerDraw([&](u32 draws) {
        for (u32 d = 0; d < draws; ++d) g_sink += Registers(scene.states[d % kDrawsPerFrame], regs);
    });
    std::printf("A1r ApplyGxRecord render state (Unchanged + Registers + diff): %.1f ns a draw\n", regs_ns);

    auto writes_owner = std::make_unique<WriteSide>();
    WriteSide& writes = *writes_owner;
    std::mt19937 rng(11);
    std::vector<std::pair<u64, u64>> targets;
    for (u32 i = 0; i < 4096; ++i) {
        const u32 kind = rng() % 4;
        const u64 size = kind == 0 ? 4 : kind == 1 ? 4096 : kind == 2 ? 64 * 1024 : 8u << 20;
        targets.push_back({0x1080000000ull + u64(rng() % 4096) * 0x10000, size});
    }
    u32 wi = 0;
    const double write_ns = NsPerDraw([&](u32 draws) {
        for (u32 d = 0; d < draws; ++d) {
            const auto& t = targets[wi++ & 4095];
            writes.Note(t.first, t.second, BbEngine::RingConstants::WriterShader);
        }
    });
    std::printf("A2 NotePendingGpuWrite: %.1f ns a call (seal registry %u live, mutex + map, pending table, granules)\n", write_ns,
                writes.sealed.Live());

    DescriptorSide desc;
    const DescriptorDraw shapes[4] = {{6, 8, 8}, {7, 10, 10}, {5, 4, 4}, {6, 2, 2}};
    const double desc_ns = NsPerDraw([&](u32 draws) {
        for (u32 d = 0; d < draws; ++d) desc.Draw(shapes[d & 3], d);
    });
    std::printf("B1 descriptor record (set writes + push constants + bulk copy + rebase + 2 commands): %.1f ns a draw\n", desc_ns);

    VertexSide vtx;
    std::vector<std::array<GuestBuffer, 8>> streams(kDrawsPerFrame);
    std::vector<u32> stream_count(kDrawsPerFrame);
    for (u32 d = 0; d < kDrawsPerFrame; ++d) {
        stream_count[d] = 3 + rng() % 3;
        const u64 base = 0x1040000000ull + u64(rng() % 512) * 0x100000;
        for (u32 s = 0; s < stream_count[d]; ++s) streams[d][s] = {base + s * 0x8000, 0x8000, 12 + 4 * s};
    }
    const double vtx_ns = NsPerDraw([&](u32 draws) {
        for (u32 d = 0; d < draws; ++d) {
            const u32 i = d % kDrawsPerFrame;
            vtx.Draw(streams[i].data(), stream_count[i]);
        }
    });
    std::printf("B2 vertex resolve and emit, CPU part (ranges, sort, merge, key, memo, emit copies, 2 commands): %.1f ns a draw\n",
                vtx_ns);
    std::printf("sink %llu\n", static_cast<unsigned long long>(g_sink));
    return 0;
}
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    return Run();
}
