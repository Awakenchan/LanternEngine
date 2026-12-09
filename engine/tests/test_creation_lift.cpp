// SPDX-License-Identifier: GPL-3.0-or-later
#include "video_core/renderer_vulkan/vk_pipeline_creation_rules.h"
#include <cstdio>
#include <vector>

namespace L = Vulkan::CreationLift;
using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

namespace {
int g_failed = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAILED: %s\n", what);
        ++g_failed;
    }
}

constexpr u32 kVgprs = 13, kSgprs = 5, kRound32 = 1, kRound64 = 2, kDenorm32 = 3, kDenorm64 = 1;
constexpr u32 kUserRegs = 11, kTgid = 0b101, kLds = 0x55;
constexpr u32 kRsrc1 = kVgprs | kSgprs << 6 | kRound32 << 12 | kRound64 << 14 | kDenorm32 << 16 | kDenorm64 << 18;
constexpr u32 kRsrc2 = 1u | kUserRegs << 1 | kTgid << 7 | kLds << 15;

std::vector<u32> Stage() {
    std::vector<u32> stage(L::kStageWords, 0);
    stage[2] = 0xdead;
    stage[3] = 0xbeef;
    stage[L::kRsrc1] = kRsrc1;
    stage[L::kRsrc2] = kRsrc2;
    stage[L::kThreadX] = 64 | 7u << 16;
    stage[L::kThreadX + 1] = 8;
    stage[L::kThreadX + 2] = 2;
    return stage;
}

void TestRuntime() {
    const auto stage = Stage();
    const AmdGpu::ComputeProgram cs = L::ProgramOf(stage);
    Shader::RuntimeInfo info{};
    info.Initialize(Shader::HwStage::Compute, Shader::SwStage::Compute);
    L::FillCompute(info, cs);
    Check(info.props.num_user_data == kUserRegs, "user registers come from the second resource word");
    Check(info.props.num_allocated_vgprs == kVgprs * 4, "vector registers come in fours");
    Check(info.props.fp_round_mode32 == AmdGpu::FpRoundMode(kRound32), "the 32-bit rounding mode");
    Check(info.props.fp_round_mode16_64 == AmdGpu::FpRoundMode(kRound64), "the 64-bit rounding mode");
    Check(info.props.fp_denorm_mode32 == AmdGpu::FpDenormMode(kDenorm32), "the 32-bit denormal mode");
    Check(info.props.fp_denorm_mode16_64 == AmdGpu::FpDenormMode(kDenorm64), "the 64-bit denormal mode");
    Check(info.hw.cs.workgroup_size[0] == 64 && info.hw.cs.workgroup_size[1] == 8 && info.hw.cs.workgroup_size[2] == 2,
          "the workgroup is the three thread counts' low halves");
    Check(info.hw.cs.tgid_enable[0] && !info.hw.cs.tgid_enable[1] && info.hw.cs.tgid_enable[2], "group ids by their enable bits");
    Check(info.hw.cs.shared_memory_size == kLds * 128 * 4, "shared memory in 128 dword units");
    Check(info.props.num_input_vgprs == 0, "compute takes no input register count");
    const std::vector<u32> short_stage(L::kThreadX + 2, 0xffffffffu);
    const AmdGpu::ComputeProgram none = L::ProgramOf(short_stage);
    Shader::RuntimeInfo empty{};
    empty.Initialize(Shader::HwStage::Compute, Shader::SwStage::Compute);
    L::FillCompute(empty, none);
    Check(empty.props.num_user_data == 0 && empty.hw.cs.workgroup_size[0] == 0, "a short stage block gives an empty program");
}

void TestPredicted() {
    const AmdGpu::Buffer raw = L::PredictedBuffer(false);
    Check(raw.Valid() && bool(raw), "a predicted buffer is valid and bound");
    Check(raw.base_address != 0 && raw.num_records == L::kPredictedRecords, "it has an address and records");
    Check(raw.stride == 0 && raw.swizzle_enable == 0 && raw.data_format == 0, "a raw buffer has no stride, swizzle or format");
    Check(raw.dst_sel_x == u32(AmdGpu::CompSwizzle::Red) && raw.dst_sel_w == u32(AmdGpu::CompSwizzle::Alpha), "it reads x y z w");
    const AmdGpu::Buffer formatted = L::PredictedBuffer(true);
    Check(formatted.data_format == u32(AmdGpu::DataFormat::Format32_32_32_32) &&
              formatted.num_format == u32(AmdGpu::NumberFormat::Float),
          "a formatted buffer is four floats");
    const AmdGpu::Image plain = L::PredictedImage(false, false);
    Check(plain.Valid() && bool(plain), "a predicted image is valid and bound");
    Check(plain.type == u64(AmdGpu::ImageType::Color2D), "a plain image is 2D");
    Check(plain.data_format == u64(AmdGpu::DataFormat::Format8_8_8_8) && plain.num_format == u64(AmdGpu::NumberFormat::Unorm),
          "a plain image is 8-bit unorm");
    const AmdGpu::Image array = L::PredictedImage(false, true);
    Check(array.type == u64(AmdGpu::ImageType::Color2DArray), "an arrayed image is a 2D array");
    const AmdGpu::Image depth = L::PredictedImage(true, false);
    Check(depth.data_format == u64(AmdGpu::DataFormat::Format32) && depth.num_format == u64(AmdGpu::NumberFormat::Float),
          "a depth image is a 32-bit float");
}

struct Fetch {
    std::array<u16, 4> offsets{};
    u8 load_mask = 0;
};

constexpr u32 kUnknown = 0xffff;

void TestPlace() {
    const AmdGpu::Buffer buffer = L::PredictedBuffer(false);
    u32 words[4];
    std::memcpy(words, &buffer, sizeof words);
    std::vector<u32> flat(24, 0);
    flat.reserve(64);
    Fetch all{{16, 17, 18, 19}, 0xf};
    Check(L::Place(flat, all, buffer, kUnknown), "a fetch inside the table places");
    Check(flat[16] == words[0] && flat[17] == words[1] && flat[18] == words[2] && flat[19] == words[3], "every loaded word lands at its offset");
    std::vector<u32> part(24, 0);
    part.reserve(64);
    Fetch some{{20, 0, 22, 0}, 0b0101};
    Check(L::Place(part, some, buffer, kUnknown), "a partly immediate fetch places");
    Check(part[20] == words[0] && part[22] == words[2], "the loaded words land");
    Check(part[0] == 0, "an immediate word writes nothing");
    std::vector<u32> unknown(24, 0);
    Fetch lost{{16, kUnknown, 18, 19}, 0xf};
    Check(!L::Place(unknown, lost, buffer, kUnknown), "an unknown location refuses");
    std::vector<u32> small(24, 0);
    small.reserve(64);
    Fetch outside{{16, 17, 18, 30}, 0xf};
    Check(!L::Place(small, outside, buffer, kUnknown), "an offset past the table refuses");
    Fetch edge{{20, 21, 22, 23}, 0xf};
    std::vector<u32> exact(24, 0);
    Check(L::Place(exact, edge, buffer, kUnknown), "the last dword of the table places");
}

int RunSuite() {
    g_failed = 0;
    TestRuntime();
    TestPredicted();
    TestPlace();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_CREATION_LIFT_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= L::kMutants; ++m) {
        L::g_mutant = m;
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("creation lift mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("creation lift mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("creation lift mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("creation lift mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("creation lift: %d failures\n", g_failed);
        return 1;
    }
    std::printf("creation lift: all tests passed\n");
    return 0;
#endif
}
