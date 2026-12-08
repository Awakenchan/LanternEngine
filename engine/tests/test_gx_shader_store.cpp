// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/gx_shader_store.h"
#include <cstdio>
#include <cstring>
#include <vector>

namespace S = BbEngine::GxShaderStore;
using u8 = std::uint8_t;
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

constexpr u32 kCodeOffset = 0x60;
constexpr u32 kPairs = 5;
constexpr u32 kCodeLength = (kPairs + 1) * 8;
constexpr u32 kCodeBytes = kCodeLength + u32(Lifter::Container::FooterBytes);
constexpr u64 kHash = 0x1122334455667788ull;

void Put32(std::vector<u8>& bytes, std::size_t at, u32 value) {
    for (int i = 0; i < 4; ++i) bytes[at + i] = u8(value >> (8 * i));
}

struct Shape {
    u8 type = 2;
    u64 hash = kHash;
    u32 stage_word = kCodeBytes;
    u32 footer_length = kCodeLength;
    bool signature = true;
};

std::vector<u8> Container(const Shape& shape = {}) {
    std::vector<u8> bytes(S::kStageAt + kCodeOffset + kCodeBytes + 16, 0);
    Put32(bytes, S::kShdrAt, S::kShdr);
    bytes[S::kShdrAt + 4] = 7;
    bytes[S::kTypeAt] = shape.type;
    Put32(bytes, S::kStageAt, shape.stage_word);
    Put32(bytes, S::kStageAt + 4, 3);
    Put32(bytes, S::kCodeOffsetAt, kCodeOffset);
    const std::size_t code = S::kStageAt + kCodeOffset;
    Put32(bytes, code, Lifter::Container::FirstGcnWord);
    Put32(bytes, code + 4, kPairs);
    for (u32 i = 2; i < kCodeLength / 4; ++i) Put32(bytes, code + 4 * i, 0xBF810000u + i);
    const std::size_t foot = code + kCodeLength;
    const char* signature = shape.signature ? "OrbShdr" : "OrbShdX";
    std::memcpy(&bytes[foot], signature, 7);
    Put32(bytes, foot + 8, (shape.footer_length << 8) | (u32(shape.type) << 2));
    Put32(bytes, foot + 16, u32(shape.hash));
    Put32(bytes, foot + 20, u32(shape.hash >> 32));
    return bytes;
}

S::Created ReadOf(const std::vector<u8>& bytes) {
    return S::ReadContainer({bytes.data(), bytes.size()});
}

void TestReadable() {
    const auto bytes = Container();
    const S::Created c = ReadOf(bytes);
    Check(c.read == S::Readable, "a well formed container reads");
    Check(c.hash == kHash, "the hash is the footer's 64 bit hash");
    Check(c.type == 2 && c.stage == S::Pixel, "type 2 is a pixel shader");
    Check(c.code_at == S::kStageAt + kCodeOffset, "the code sits at the stage block plus its offset");
    Check(c.code_bytes == kCodeBytes, "the code length is the stage block's first word");
    Check(c.code_length == kCodeLength, "the program length is the footer's");
}

void TestComputeCreation() {
    Shape shape;
    shape.type = 4;
    auto bytes = Container(shape);
    for (u32 i = 0; i < S::kStageWords; ++i) Put32(bytes, S::kStageAt + 4 * i, i == 0 ? kCodeBytes : (i == 2 ? kCodeOffset : 0x100 + i));
    Put32(bytes, S::kCodeOffsetAt, kCodeOffset);
    const S::Created c = ReadOf(bytes);
    Check(c.read == S::Readable && c.stage == S::Compute, "a compute container reads");
    S::ComputeCreation creation;
    Check(S::ComputeCreationOf({bytes.data(), bytes.size()}, c, 0x5000, &creation), "a compute creation is made");
    Check(creation.hash == kHash && creation.code_address == 0x5000, "the creation carries the hash and the code address");
    Check(creation.stage[4] == 0x104 && creation.stage[5] == 0x105 && creation.stage[8] == 0x108, "the stage block's words are copied");
    Check(creation.code_words == kCodeLength / 4, "the program is the footer's length in words");
    Check(creation.code.size() == kCodeBytes / 4, "the copy holds the code and its footer");
    Check(!creation.code.empty() && creation.code[0] == Lifter::Container::FirstGcnWord, "the copy starts at the code");
    Check(creation.code.size() > kCodeLength / 4 && creation.code[kCodeLength / 4] == 0x5362724f, "the footer is copied too");
    S::ComputeCreation pixel;
    Check(!S::ComputeCreationOf({bytes.data(), bytes.size()}, ReadOf(Container()), 0, &pixel), "a pixel shader makes no compute creation");
    S::Created small = c;
    small.code_at = 0;
    small.code_bytes = 0;
    std::vector<u8> backing(bytes);
    Check(!S::ComputeCreationOf({backing.data(), S::kStageAt + 8}, small, 0, &pixel), "a container without the whole stage block makes none");
    S::Created unread = c;
    unread.read = S::NoFooter;
    Check(!S::ComputeCreationOf({bytes.data(), bytes.size()}, unread, 0, &pixel), "an unread container makes none");
}

void TestStages() {
    Check(S::StageOfType(1) == S::Vertex, "type 1 is a vertex shader");
    Check(S::StageOfType(2) == S::Pixel, "type 2 is a pixel shader");
    Check(S::StageOfType(4) == S::Compute, "type 4 is a compute shader");
    Check(S::StageOfType(5) == S::Other && S::StageOfType(6) == S::Other && S::StageOfType(0) == S::Other,
          "types 0, 5 and 6 are other stages");
    Check(S::StageOfHw(0) == S::Pixel, "hardware stage 0 is the pixel stage");
    Check(S::StageOfHw(1) == S::Vertex, "hardware stage 1 is the vertex stage");
    Check(S::StageOfHw(6) == S::Compute, "hardware stage 6 is compute");
    Check(S::StageOfHw(3) == S::Other && S::StageOfHw(5) == S::Other, "export and local stages are other");
    for (u8 type : {u8(1), u8(4), u8(5)}) {
        Shape shape;
        shape.type = type;
        const S::Created c = ReadOf(Container(shape));
        Check(c.read == S::Readable && c.type == type && c.stage == S::StageOfType(type), "each type reads back with its stage");
    }
}

void TestSizes() {
    const auto bytes = Container();
    std::vector<u8> backing(bytes);
    Check(S::ReadContainer({backing.data(), S::kCodeOffsetAt + 3}).read == S::BadSize, "a container cut before the code offset is refused");
    Check(S::ReadContainer({backing.data(), S::kStageAt + 4}).read == S::BadSize, "a container cut inside the stage block is refused");
    Check(S::ReadContainer({backing.data(), S::kCodeOffsetAt + 4}).read == S::CodeOutside, "a container cut after the header has its code outside");
    Check(S::ReadContainer({backing.data(), S::kMaxContainer + 1}).read == S::BadSize, "a container over 16 MiB is refused");
    Check(S::ReadContainer({backing.data(), 0}).read == S::BadSize, "an empty container is refused");
}

void TestHeader() {
    auto bytes = Container();
    bytes[S::kShdrAt] = 'X';
    Check(ReadOf(bytes).read == S::NoShdr, "a container without Shdr at 0x24 is refused");
    bytes = Container();
    bytes[S::kShdrAt + 4] = 2;
    bytes[S::kTypeAt] = 4;
    Check(ReadOf(bytes).type == 4, "the type is the byte at 0x2c");
}

void TestCode() {
    Shape shape;
    shape.stage_word = kCodeBytes | 0x12800000u;
    const S::Created flagged = ReadOf(Container(shape));
    Check(flagged.read == S::Readable && flagged.code_bytes == kCodeBytes, "the code length takes the low 23 bits");
    shape.stage_word = 0;
    Check(ReadOf(Container(shape)).read == S::CodeOutside, "an empty code is refused");
    auto bytes = Container();
    Put32(bytes, S::kStageAt, u32(bytes.size()));
    Check(ReadOf(bytes).read == S::CodeOutside, "a code past the container's end is refused");
    bytes = Container();
    const u32 fits = u32(bytes.size() - (S::kStageAt + kCodeOffset));
    Put32(bytes, S::kStageAt, fits);
    Check(ReadOf(bytes).read == S::Readable, "a code that ends at the container's end reads");
    Put32(bytes, S::kStageAt, fits + 1);
    Check(ReadOf(bytes).read == S::CodeOutside, "a code one byte past the end is refused");
}

void TestFooter() {
    Shape shape;
    shape.signature = false;
    Check(ReadOf(Container(shape)).read == S::NoFooter, "a footer without its signature is refused");
    shape = {};
    shape.footer_length = kCodeBytes + 4;
    Check(ReadOf(Container(shape)).read == S::NoFooter, "a footer longer than the code is refused");
    shape.footer_length = kCodeBytes;
    Check(ReadOf(Container(shape)).read == S::Readable, "a footer as long as the code reads");
    auto bytes = Container();
    Put32(bytes, S::kStageAt + kCodeOffset, 0);
    Check(ReadOf(bytes).read == S::NoFooter, "a code without the first GCN word is refused");
}

void TestAhead() {
    Check(S::AheadBucket(0) == 0 && S::AheadBucket(999) == 0, "under a second is the first bucket");
    Check(S::AheadBucket(1000) == 1 && S::AheadBucket(9999) == 1, "one to ten seconds is the second bucket");
    Check(S::AheadBucket(10000) == 2 && S::AheadBucket(59999) == 2, "ten to sixty seconds is the third bucket");
    Check(S::AheadBucket(60000) == 3 && S::AheadBucket(~u64{0}) == 3, "a minute or more is the last bucket");
}

S::Created Made(u64 hash, S::Stage stage) {
    S::Created c;
    c.read = S::Readable;
    c.hash = hash;
    c.stage = stage;
    return c;
}

void TestLedger() {
    S::Ledger ledger;
    Check(ledger.Note(Made(1, S::Pixel), 0x1000, 0), "a new program is fresh");
    Check(!ledger.Note(Made(1, S::Pixel), 0x2000, 5000), "a program made again is not fresh");
    Check(ledger.Translated(S::Pixel, 1, 0x2000, 5500) == S::SameCode, "the second creation's code is known");
    Check(ledger.Translated(S::Pixel, 1, 0x1000, 5500) == S::SameCode, "the first creation's code is still known");
    Check(ledger.Translated(S::Pixel, 1, 0x3000, 5500) == S::OtherCode, "an unknown code address is other code");
    Check(ledger.Translated(S::Vertex, 1, 0x1000, 5500) == S::OtherStage, "another stage is told apart");
    Check(ledger.Translated(S::Pixel, 9, 0x1000, 5500) == S::NeverCreated, "a program never made is never created");
    S::Created unread;
    unread.read = S::NoFooter;
    Check(!ledger.Note(unread, 0x4000, 0), "an unread container is not noted");
    const S::Counts c = ledger.Snapshot();
    Check(c.distinct == 1, "one program");
    Check(c.created[S::Pixel] == 2 && c.created[S::Vertex] == 0, "two pixel creations");
    Check(c.reads[S::Readable] == 2 && c.reads[S::NoFooter] == 1, "reads are counted by result");
    Check(c.firsts[S::Pixel][S::SameCode] == 2 && c.firsts[S::Pixel][S::OtherCode] == 1, "pixel firsts by result");
    Check(c.firsts[S::Vertex][S::OtherStage] == 1 && c.firsts[S::Pixel][S::NeverCreated] == 1, "other stage and never created");
    Check(c.firsts[S::Other][S::SameCode] == 0, "nothing counted under other stages");
    Check(c.ahead[1] == 3 && c.ahead[0] == 0, "ahead is measured from the first creation, never the stage mismatch");
}

void TestCodes() {
    S::Ledger ledger;
    for (u64 i = 1; i <= S::Ledger::kCodes + 2; ++i) ledger.Note(Made(7, S::Compute), 0x100 * i, 0);
    Check(ledger.Translated(S::Compute, 7, 0x100, 0) == S::SameCode, "the first code is kept");
    Check(ledger.Translated(S::Compute, 7, 0x100 * S::Ledger::kCodes, 0) == S::SameCode, "the last kept code is known");
    Check(ledger.Translated(S::Compute, 7, 0x100 * (S::Ledger::kCodes + 1), 0) == S::OtherCode, "codes past the limit are not kept");
    S::Ledger zero;
    zero.Note(Made(8, S::Vertex), 0, 0);
    Check(zero.Translated(S::Vertex, 8, 0, 0) == S::OtherCode, "a missing code address is never kept");
}

int RunSuite() {
    g_failed = 0;
    TestReadable();
    TestComputeCreation();
    TestStages();
    TestSizes();
    TestHeader();
    TestCode();
    TestFooter();
    TestAhead();
    TestLedger();
    TestCodes();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_GX_SHADER_STORE_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= S::kMutants; ++m) {
        S::g_mutant = m;
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("gx shader store mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("gx shader store mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("gx shader store mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("gx shader store mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("gx shader store: %d failures\n", g_failed);
        return 1;
    }
    std::printf("gx shader store: all tests passed\n");
    return 0;
#endif
}
