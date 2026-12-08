// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>
#include <cstring>
#include <vector>

#include "gpu/shim/lifter/container.h"
#include "gpu/shim/lifter/container_scan.h"

namespace {

namespace C = Lifter::Container;

int g_failed = 0;

void Check(bool ok, [[maybe_unused]] const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_SHADER_CONTAINER_MUTANTS
        std::printf("shader container: FAILED %s\n", what);
#endif
    }
}

void Put32(std::vector<C::u8>& bytes, std::size_t at, C::u32 value) {
    if (bytes.size() < at + 4) {
        bytes.resize(at + 4);
    }
    for (int i = 0; i < 4; ++i) {
        bytes[at + i] = C::u8(value >> (8 * i));
    }
}

std::vector<C::u8> Container(const std::vector<C::Slot>& slots, C::u32 imm, C::u8 chunk, C::u8 flags, C::u64 hash) {
    std::vector<C::u8> bytes;
    Put32(bytes, 0, C::FirstGcnWord);
    Put32(bytes, 4, imm);
    Put32(bytes, 8, 0xBF810000u);
    const std::size_t foot = (std::size_t(imm) + 1) * 8;
    bytes.resize(foot + C::FooterBytes, 0);
    const std::size_t table = std::size_t(chunk) * 4 + slots.size() * 4;
    const std::size_t first = table + 8 <= foot ? foot - table : 0;
    for (std::size_t i = 0; first && i < slots.size(); ++i) {
        bytes[first + i * 4] = slots[i].usage;
        bytes[first + i * 4 + 1] = slots[i].api;
        bytes[first + i * 4 + 2] = slots[i].start;
        bytes[first + i * 4 + 3] = slots[i].flags;
    }
    std::memcpy(bytes.data() + foot, "OrbShdr", 7);
    bytes[foot + 7] = 1;
    Put32(bytes, foot + 8, (0x30u << 8) | (2u << 2));
    bytes[foot + 12] = chunk;
    bytes[foot + 13] = C::u8(slots.size());
    bytes[foot + 14] = flags;
    Put32(bytes, foot + 16, C::u32(hash));
    Put32(bytes, foot + 20, C::u32(hash >> 32));
    return bytes;
}

const std::vector<C::Slot> kSlots = {
    {C::SubPtrFetchShader, 0, 0, 0},     {C::PtrVertexBufferTable, 0, 2, 0x10}, {C::PtrExtendedUserData, 1, 4, 0},
    {C::PtrResourceTable, 0, 6, 0x30},   {C::ImmResource, 3, 8, 3},             {C::ImmSampler, 2, 16, 0},
    {C::ImmConstBuffer, 10, 20, 0},
};

void TestParse() {
    const auto bytes = Container(kSlots, 7, 1, 0, 0x1122334455667788ull);
    const auto facts = C::Parse(bytes, 0);
    Check(facts.ok(), "a container with slots parses");
    Check(facts.footer.hash == 0x1122334455667788ull, "the footer's hash");
    Check(facts.footer.length == 0x30, "the footer's code length");
    Check(facts.num_slots == 7, "seven slots");
    Check(facts.fetch_sgpr == 0, "fetch shader at s0");
    Check(facts.vertex_table_sgpr == 2, "vertex buffer table at s2");
    Check(facts.eud_sgpr == 4, "extended user data at s4");
    Check(facts.user_mask == 0xffffu, "s0 to s15 covered");
    Check(facts.pointer_mask == 0x00ffu, "pointers in s0 to s7");
    Check(facts.sharp_mask == 0xff00u, "an eight dword T# in s8 to s15");
    Check(facts.eud_dwords == 8, "a sampler and a constant buffer in eight dwords of extended user data");
    Check(facts.slots[3].usage == C::PtrResourceTable && facts.slots[3].flags == 0x30, "slot bytes in order");

    const auto shifted = Container(kSlots, 9, 1, 0, 7);
    Check(C::Parse(shifted, 0).ok() && C::Parse(shifted, 0).num_slots == 7, "another code length");
    Check(!C::Parse(shifted, 4).ok(), "no code at a wrong offset");

    auto broken = bytes;
    broken[64 + 3] = 'X';
    Check(C::Parse(broken, 0).error == C::Error::BadSignature, "a footer without its signature");
    Check(C::Parse(Container(kSlots, 7, 1, 1, 7), 0).error == C::Error::Srt, "an SRT shader is declined");
    Check(C::Parse(std::vector<C::u8>(bytes.begin(), bytes.begin() + 70), 0).error == C::Error::NoFooter,
          "a footer cut short");
    Check(C::Parse(Container(kSlots, 4, 255, 0, 7), 0).error == C::Error::SlotsOutside, "slots before the code");
    Check(C::Parse(Container({{C::ImmSampler, 0, 4, 0}}, 0, 0, 0, 7), 0).error == C::Error::SlotsOutside,
          "a slot table over the first two code dwords");
    Check(C::Parse(Container({{C::ImmSampler, 0, 4, 0}}, 1, 0, 0, 7), 0).ok(), "a slot table right after them");
    Check(C::Parse(Container({{C::ImmSampler, 0, 20, 0}}, 7, 1, 0, 7), 0).error == C::Error::SlotPastEud,
          "a spilled slot without extended user data");
}

void TestPlaces() {
    const auto facts = C::Parse(Container(kSlots, 7, 1, 0, 7), 0);
    const auto image = C::InUserData(facts, 15);
    Check(image.kind == C::Kind::Image && image.api == 3 && image.dword == 7, "s15 is the last dword of T# 3");
    Check(C::InUserData(facts, 16).kind == C::Kind::Sampler, "s16 is the spilled sampler");
    const auto sampler = C::InTable(facts, 4, 2);
    Check(sampler.kind == C::Kind::Sampler && sampler.api == 2 && sampler.dword == 2,
          "extended user data dword 2 is sampler 2's third dword");
    const auto cb = C::InTable(facts, 4, 5);
    Check(cb.kind == C::Kind::Buffer && cb.api == 10, "extended user data dword 5 is constant buffer 10");
    const auto table = C::InTable(facts, 6, 21);
    Check(table.kind == C::Kind::Image && table.api == 2 && table.dword == 5,
          "resource table dword 21 is T# 2's sixth dword");
    Check(C::InTable(facts, 2, 3).kind == C::Kind::Buffer, "the vertex buffer table holds V#s");
    Check(C::InTable(facts, 8, 0).kind == C::Kind::None, "a sharp is no table");
    Check(C::Width({C::ImmResource, 0, 0, 1}) == 8 && C::Width({C::ImmResource, 0, 0, 0}) == 4,
          "register count flag widens a resource");
    Check(C::KindOf({C::ImmResource, 0, 0, 0}) == C::Kind::Buffer && C::KindOf({C::ImmResource, 0, 0, 3}) == C::Kind::Image,
          "resource type flag tells a T# from a V#");
    Check(C::ResourceTableDword(3) == 24, "a resource table entry is eight dwords");
    Check(C::EudDword({C::ImmSampler, 0, 20, 0}) == 4 && C::EudDword({C::ImmSampler, 0, 4, 0}) == ~0u,
          "a spilled slot's dword in extended user data");
}

void TestMasks() {
    const auto facts = C::Parse(Container({{C::PtrExtendedUserData, 0, 2, 0}, {C::ImmAluFloatConst, 0, 4, 0},
                                           {C::ImmSampler, 0, 8, 0}},
                                          7, 0, 0, 7),
                                0);
    Check(facts.value_mask == 0x10u, "a float constant is a value");
    const C::u32 reads = (1u << 2) | (1u << 4) | (1u << 8) | (1u << 13);
    Check(C::UserDataMask(facts, reads, 0, 16) == ((1u << 2) | (1u << 4) | (1u << 8)),
          "pushed: user SGPRs read as values inside the slots");
    Check(C::UserDataMask(facts, reads, 0, 4) == (1u << 2), "not past the user SGPR count");
    const C::u32 table = (1u << 2) | (1u << 3);
    Check(C::UserDataMask(facts, 0, table, 16) == table,
          "pushed: a table pointer whose loaded dwords stay live, though nothing reads the pointer itself");
    Check(C::UserDataMask(facts, 1u << 4, table, 3) == (1u << 2), "a table pointer not past the user SGPR count");
    Check(C::UserDataMask(facts, 0, 3u << 12, 16) == 0, "a table root outside the slots is not pushed");
    Check(C::SystemSgpr(14, 14) && !C::SystemSgpr(13, 14), "s14 is a system SGPR after 14 user SGPRs");
}

void TestTags() {
    Check(C::IsTextureTag(0x30502u) && C::IsTextureTag(0x508u) && !C::IsTextureTag(0x6a0416u), "texture tags");
    Check(C::ViewOfTag(0x30502u) == C::TagView::D2, "tag 2 is a 2D texture");
    Check(C::ViewOfTag(0x30503u) == C::TagView::D3, "tag 3 is a 3D texture");
    Check(C::ViewOfTag(0x30504u) == C::TagView::Cube, "tag 4 is a cube");
    Check(C::ViewOfTag(0x30508u) == C::TagView::D2Msaa, "tag 8 is a multisampled 2D texture");
}

void TestScan() {
    const std::vector<Lifter::u32> code = {0xBE940302u, 0xBF068003u, 0xBF850001u, 0xBE850380u,
                                           0x80150605u, 0xBF810000u, 0xBE870309u};
    const auto decoded = Lifter::Decode(code);
    const auto scan = Lifter::ScanCode(decoded);
    Check(scan.ok, "the scan follows the branch");
    Check(scan.reads.user_mask == ((1u << 2) | (1u << 3) | (1u << 5) | (1u << 6)),
          "s5 is read before a write on the taken branch; s9 after the end is not read");
    Check(scan.reads.value_mask == ((1u << 3) | (1u << 5) | (1u << 6)), "a copy of s2 is not a value read");
    Check(scan.reads.unreachable_tail, "the code after the end is unreachable");
    Check(scan.reads.first[2] == Lifter::ReadKind::Copy && scan.reads.first[3] == Lifter::ReadKind::Scalar, "read kinds");
    const std::vector<Lifter::u32> straight = {0xBE850380u, 0x80150605u, 0xBF810000u};
    const auto direct = Lifter::ScanCode(Lifter::Decode(straight));
    Check(direct.reads.user_mask == (1u << 6), "a write before the read hides it");
}

int RunSuite() {
    g_failed = 0;
    TestParse();
    TestPlaces();
    TestMasks();
    TestTags();
    TestScan();
    return g_failed;
}

} // namespace

int main() {
#ifdef LANTERN_SHADER_CONTAINER_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= C::kMutants; ++m) {
        C::g_mutant = m;
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("shader container mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("shader container mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("shader container mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("shader container mutants: every mutant caught\n");
    return 0;
#else
    const int failed = RunSuite();
    if (failed) {
        std::printf("shader container: %d checks failed\n", failed);
        return 1;
    }
    std::printf("shader container: all checks passed\n");
    return 0;
#endif
}
