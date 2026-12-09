// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/gx_dispatch_tokens.h"
#include "gpu/shim/engine/gx_tokens.h"
#include "gpu/shim/bbport_native_calls.h"

#include <array>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {
namespace D = BbEngine::GxDispatchTokens;
using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

int g_failed = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAILED: %s\n", what);
        ++g_failed;
    }
}

static_assert(D::kTokenHeader == BbEngine::GxTokens::kTokenHeader && D::kTokenWords == BbEngine::GxTokens::kTokenWords);
static_assert(D::kMagic != BbEngine::GxTokens::kTokenMagic && D::kMagic != BbEngine::GxTokens::kBodyMagic);
static_assert(D::kDrawTokenMagic == BbEngine::GxTokens::kTokenMagic);
static_assert((D::kMagic & BbNativeCalls::TagMask) != BbNativeCalls::TagMagic);

constexpr u32 kRsrc2Loads6 = 6u << 1;

const u32 kProgram[D::kProgramWords] = {0x00123456, 0x00000001, 0x002c0040, kRsrc2Loads6 | 0x80, 64, 1, 1};

D::CsUser User() {
    D::CsUser u;
    for (u32 k = 0; k < D::kUserRegs; ++k) u.user[k] = 0x1000 + k;
    u.set = 0xffff;
    return u;
}

std::array<u32, D::kRegisterWords> Registers(const D::Record& r) {
    std::array<u32, D::kRegisterWords> cs{};
    cs[0x20c - D::kComputeBase] = static_cast<u32>(r.code_va >> 8);
    cs[0x20d - D::kComputeBase] = static_cast<u32>(r.code_va >> 40);
    cs[0x212 - D::kComputeBase] = r.rsrc1;
    cs[0x213 - D::kComputeBase] = r.rsrc2;
    for (u32 k = 0; k < 3; ++k) cs[0x207 - D::kComputeBase + k] = r.threads[k];
    for (u32 k = 0; k < D::kUserRegs; ++k) cs[0x240 - D::kComputeBase + k] = r.user[k];
    for (u32 k = 0; k < 3; ++k) cs[0x201 - D::kComputeBase + k] = r.dims[k];
    return cs;
}

void TestToken() {
    const u64 id = 0x1234'5678'9abc'def0ull;
    const auto token = D::Token(id);
    const std::span<const u32> words(token.data(), token.size());
    Check(D::IsToken(words), "a dispatch token is recognised");
    Check(D::IdOf(words) == id, "a dispatch token carries the whole 64-bit id");
    Check(((token[0] >> 16) & 0x3fff) + 2 == D::kTokenWords, "a dispatch token's NOP header spans its 4 dwords");
    Check(!BbEngine::GxTokens::IsToken(words), "a dispatch token is not a draw token");
    const auto draw = BbEngine::GxTokens::Token(id);
    Check(!D::IsToken(std::span<const u32>(draw.data(), draw.size())), "a draw token is not a dispatch token");
    BbNativeCalls::DrawRecord r;
    Check(!BbNativeCalls::DecodeRecordNop(token.data(), r), "a dispatch token is not a draw record NOP");
}

void TestRoom() {
    const u64 at = 0x10000;
    Check(D::Room(at, at + 4 * (D::kTokenWords + D::kEmitterDwords)), "room for the token and the emitter's 7 dwords");
    Check(!D::Room(at, at + 4 * (D::kTokenWords + D::kEmitterDwords) - 4), "no token when the emitter would have to reserve after it");
    Check(!D::Room(0, 0x100), "no token without a cursor");
    Check(!D::Room(at, at - 4), "no token when the end is before the cursor");
}

void TestUserData() {
    D::CsUser u;
    const u32 eight[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    D::NoteData(u, 0, 4, eight, 8);
    Check(u.user[4] == 1 && u.user[11] == 8 && u.set == 0x0ff0, "an 8-dword write lands at its SGPR and marks its slots");
    D::NoteData(u, 1, 0, eight, 4);
    Check(u.user[0] == 0 && u.set == 0x0ff0, "a write to another stage is not compute user data");
    D::NoteData(u, 0, 14, eight, 4);
    Check(u.user[14] == 0 && u.user[15] == 0 && u.set == 0x0ff0, "a write past s[15] is refused whole");
    D::NoteValue(u, 0, 0, 0x1111'2222'3333'4444ull, 2);
    Check(u.user[0] == 0x33334444u && u.user[1] == 0x11112222u && (u.set & 3) == 3, "a pointer writes both dwords");
    D::NoteValue(u, 0, 2, 0xdeadbeefull, 1);
    Check(u.user[2] == 0xdeadbeefu && u.user[3] == 0, "a 1-dword value writes one dword");
    D::NoteValue(u, 0, 15, 0x55ull, 2);
    Check(u.user[15] == 0, "a pointer at s[15] is refused");
}

void TestBuild() {
    const D::CsUser u = User();
    const D::Record r = D::Build(kProgram, u, 0, false, 0, 8, 4, 2, 0x1234);
    Check(r.code_va == (u64(1) << 40 | u64(0x123456) << 8), "the program address is PGM_HI's low byte and PGM_LO, in 256-byte units");
    Check(r.rsrc1 == kProgram[2] && r.rsrc2 == kProgram[3], "RSRC1/2 come from the setter's block");
    Check(r.threads[0] == 64 && r.threads[1] == 1, "thread counts come from the block");
    Check(r.user[5] == 0x1005 && r.user[6] == 0 && r.user[15] == 0, "only the loaded user data is kept, the rest is 0");
    Check(r.dims[0] == 8 && r.dims[1] == 4 && r.dims[2] == 2 && r.indirect_va == 0, "a direct dispatch carries its workgroup counts");
    const D::Record ind = D::Build(kProgram, u, 0x7000'0000, true, 0x30, 9, 9, 9, 0);
    Check(ind.indirect_va == 0x7000'0030 && ind.dims[0] == 1 && ind.dims[2] == 1, "an indirect dispatch carries base + offset and 1,1,1");
}

void TestRegisters() {
    const D::Record r = D::Build(kProgram, User(), 0, false, 0, 3, 2, 1, 0);
    const auto cs = Registers(r);
    const D::Record back = D::FromRegisters(cs.data(), 0);
    Check(back.code_va == r.code_va && back.rsrc1 == r.rsrc1 && back.rsrc2 == r.rsrc2, "the registers' program and RSRC read back");
    Check(back.threads == r.threads && back.user == r.user && back.dims == r.dims, "the registers' threads, user data and dims read back");
    const D::Verdict v = D::Judge(r, back, 0xffff);
    Check(!v.Any() && !v.loaded_unread && !v.unloaded, "a token equal to its registers judges same");
}

void TestReads() {
    D::Reads r;
    D::AddDirect(r, 0x10003);
    D::AddLocation(r, 5);
    D::AddLocation(r, 20);
    D::AddPointer(r, 8);
    D::AddPointer(r, 15);
    Check(D::MaskOf(r) == (0x0003u | 1u << 5 | 3u << 8 | 1u << 15), "direct reads, locations below 16 and both pointer dwords");
    D::Unknown(r);
    Check(D::MaskOf(r) == 0xffffu, "an unknown liveness reads every register");
}

template <u32 N> struct FakeFetch {
    std::array<u16, N> offsets{};
    u8 load_mask = 0;
};
enum class FakePostOp : u8 { None, DisableAnisoIfSingleLod };
enum class FakeOp : u8 { Imm, Flat };
struct FakeInfo {
    struct {
        u32 mask = 0;
    } ud_mask;
    struct Buffer {
        FakeFetch<4> sharp_fetch;
    };
    struct Image {
        FakeFetch<8> sharp_fetch;
        bool is_r128 = false;
    };
    struct Sampler {
        FakeFetch<4> sharp_fetch;
        FakePostOp post_op = FakePostOp::None;
        u16 post_op_tsharp_dw3_off = 0;
    };
    struct Fmask {
        u16 sharp_idx = 0;
    };
    std::vector<Buffer> buffers;
    std::vector<Image> images;
    std::vector<Sampler> samplers;
    std::vector<Fmask> fmasks;
    bool has_fetch_shader = false;
    u32 fetch_shader_sgpr_base = 0;
    struct {
        u32 flattened_bufsize_dw = 16;
    } srt_info;
    struct {
        bool valid = false;
        struct Entry {
            u16 parent;
        };
        struct ExprOp {
            FakeOp op;
            u32 value;
        };
        std::vector<Entry> entries;
        std::vector<ExprOp> ops;
    } table_plan;
};

template <u32 N> FakeFetch<N> Fetch(u32 first, u32 count) {
    FakeFetch<N> f;
    for (u32 i = 0; i < count && i < N; ++i) {
        f.offsets[i] = static_cast<u16>(first + i);
        f.load_mask = static_cast<u8>(f.load_mask | (1u << i));
    }
    return f;
}

void TestReadsOf() {
    FakeInfo info;
    info.ud_mask.mask = 1u << 0;
    info.buffers.push_back({Fetch<4>(2, 4)});
    Check(D::ReadsOf(info) == (1u | 0xfu << 2), "a buffer's V# in s[2:5] is read");
    FakeInfo image;
    image.images.push_back({Fetch<8>(8, 8), true});
    Check(D::ReadsOf(image) == 0xfu << 8, "an r128 T# reads its first 4 dwords");
    image.images[0].is_r128 = false;
    Check(D::ReadsOf(image) == 0xffu << 8, "a full T# reads 8 dwords");
    FakeInfo flat;
    flat.buffers.push_back({Fetch<4>(16, 4)});
    flat.srt_info.flattened_bufsize_dw = 24;
    Check(D::ReadsOf(flat) == 0xffffu, "a table read without a valid plan makes the mask unknown");
    flat.table_plan.valid = true;
    flat.table_plan.entries.push_back({4});
    flat.table_plan.entries.push_back({17});
    flat.table_plan.ops.push_back({FakeOp::Flat, 7});
    flat.table_plan.ops.push_back({FakeOp::Imm, 3});
    Check(D::ReadsOf(flat) == (3u << 4 | 1u << 7), "a valid plan reads its root pointers and its offsets' user data only");
    FakeInfo sampler;
    sampler.samplers.push_back({Fetch<4>(12, 4), FakePostOp::DisableAnisoIfSingleLod, 3});
    Check(D::ReadsOf(sampler) == (0xfu << 12 | 1u << 3), "the sampler fix-up's T# dword is read");
    sampler.samplers[0].post_op = FakePostOp::None;
    Check(D::ReadsOf(sampler) == 0xfu << 12, "without the fix-up only the S# is read");
    FakeInfo partial;
    partial.buffers.push_back({Fetch<4>(4, 4)});
    partial.buffers[0].sharp_fetch.load_mask = 0x5;
    Check(D::ReadsOf(partial) == (1u << 4 | 1u << 6), "a dword the fetch takes as an immediate is not read");
    FakeInfo fmask;
    fmask.fmasks.push_back({8});
    Check(D::ReadsOf(fmask) == 0xffu << 8, "an fmask reads 8 dwords");
}

void TestJudge() {
    const D::Record token = D::Build(kProgram, User(), 0, false, 0, 8, 4, 2, 0);
    D::Record regs = token;
    for (u32 k = 6; k < D::kUserRegs; ++k) regs.user[k] = 0xaaaa0000 + k;
    D::Verdict v = D::Judge(token, regs, 0x003f);
    Check(!v.Any() && v.unloaded && !v.loaded_unread, "registers past USER_SGPR differ without a difference");
    v = D::Judge(token, regs, 0xffff);
    Check(!v.Any() && v.unloaded && v.read_mask == 0x003f, "an unknown read mask still stops at USER_SGPR");
    regs = token;
    regs.user[3] = 0x77;
    v = D::Judge(token, regs, 0x0037);
    Check(!v.Any() && v.loaded_unread, "a loaded register the program never reads differs without a difference");
    v = D::Judge(token, regs, 0x003f);
    Check(v.bad[D::UserData] && v.bad_slots == 1u << 3 && v.Any(), "a read register that differs is a difference");
    regs = token;
    regs.code_va += 0x100;
    Check(D::Judge(token, regs, 0xffff).bad[D::Program], "another program is a difference");
    regs = token;
    regs.rsrc1 ^= 1;
    Check(D::Judge(token, regs, 0xffff).bad[D::Rsrc], "another RSRC1 is a difference");
    regs = token;
    regs.threads[1] = 2;
    Check(D::Judge(token, regs, 0xffff).bad[D::Threads], "other thread counts are a difference");
    regs = token;
    regs.dims[0] = 9;
    Check(D::Judge(token, regs, 0xffff).bad[D::Dims], "other workgroup counts are a difference");
    const D::Record ind = D::Build(kProgram, User(), 0x7000'0000, true, 0x30, 0, 0, 0, 0);
    regs = ind;
    regs.dims = {5, 6, 7};
    Check(!D::Judge(ind, regs, 0xffff).Any(), "an indirect dispatch's workgroup counts are in memory, not compared");
    regs.indirect_va += 0x10;
    Check(D::Judge(ind, regs, 0xffff).bad[D::Indirect], "another indirect address is a difference");
    D::Record full = token;
    full.rsrc2 = 16u << 1;
    D::Record full_regs = full;
    full_regs.user[15] = 1;
    Check(D::Judge(full, full_regs, 0xffff).bad[D::UserData], "with all 16 loaded, s[15] is compared");
}

void TestRing() {
    auto ring = std::make_unique<D::Slot[]>(D::kRingSlots);
    const D::Record r = D::Build(kProgram, User(), 0, false, 0, 1, 1, 1, 0x42);
    D::Slot& slot = ring[D::SlotIndex(7)];
    D::Record out;
    Check(D::Take(slot, 7, out) == D::Lookup::Missing, "a free slot has no record");
    Check(D::Claim(slot), "a free slot is claimed");
    Check(D::Take(slot, 7, out) == D::Lookup::Writing, "a claimed slot is still being written");
    D::Publish(slot, 7, r);
    Check(D::Take(slot, 7 + D::kRingSlots, out) == D::Lookup::Held, "a slot holding another id is held");
    Check(D::Take(slot, 7, out) == D::Lookup::Taken && out.caller == 0x42, "the slot's own id takes its record");
    Check(D::Take(slot, 7, out) == D::Lookup::Missing, "a taken slot is free again");
    D::IdBlock block;
    std::atomic<u64> shared{0};
    Check(D::NextId(block, shared) == 1, "id 0 is never used");
    D::IdBlock other;
    const u64 b = D::NextId(other, shared);
    Check(b == D::kIdBlock, "a second thread takes the next block");
}

void TestFlow() {
    D::Pending pending;
    D::Counts c;
    const D::Record r = D::Build(kProgram, User(), 0, false, 0, 2, 2, 1, 0);
    const D::Record regs = D::FromRegisters(Registers(r).data(), 0);
    Check(D::OnDispatch(pending, c, regs, 0xffff) == D::Proof::Unjudged && c.untokened == 1, "a dispatch without a token is not judged");
    D::OnToken(pending, c, D::Lookup::Taken, r);
    Check(D::OnDispatch(pending, c, regs, 0x3f) == D::Proof::Same && c.same == 1, "a token then its dispatch judges same");
    Check(!pending.open, "the judged token is closed");
    Check(D::OnDispatch(pending, c, regs, 0x3f) == D::Proof::Unjudged && c.untokened == 2, "a second dispatch has no token left");
    D::OnToken(pending, c, D::Lookup::Taken, r);
    D::OnToken(pending, c, D::Lookup::Taken, r);
    Check(c.orphan == 1, "a token followed by another token is an orphan");
    D::Record bad = regs;
    bad.user[2] ^= 1;
    Check(D::OnDispatch(pending, c, bad, 0x3f) == D::Proof::Differs && c.differ == 1 && c.fields[D::UserData] == 1,
          "a read register that differs counts a difference and its field");
    D::OnToken(pending, c, D::Lookup::Held, r);
    Check(!pending.open && c.lookups[std::size_t(D::Lookup::Held)] == 1, "a held lookup opens nothing");
    D::Record unread = regs;
    unread.user[9] ^= 1;
    D::OnToken(pending, c, D::Lookup::Taken, r);
    Check(D::OnDispatch(pending, c, unread, 0x3f) == D::Proof::Same && c.unloaded == 1, "an unloaded register is counted apart, as same");
    char line[1536];
    D::FormatLine(line, sizeof line, D::Mode::Compare, c, 10.0);
    const std::string text(line);
    Check(text.find("LANTERN_GX_DISPATCH_TOKENS=2") != std::string::npos && text.find("differ 1") != std::string::npos &&
              text.find("orphan 1") != std::string::npos,
          "the report names the switch, the differences and the orphans");
    D::Verdict v = D::Judge(r, bad, 0x3f);
    D::FormatDiffer(line, sizeof line, r, bad, v, 0x3f);
    Check(std::string(line).find("s[2]") != std::string::npos, "a difference names its slot");
}

void TestTwoThreads() {
    auto ring = std::make_unique<D::Slot[]>(D::kRingSlots);
    constexpr u64 kCount = 20000;
    std::atomic<u64> published{0};
    bool gave_up = false;
    std::thread writer([&] {
        for (u64 id = 1; id <= kCount; ++id) {
            D::Slot& slot = ring[D::SlotIndex(id)];
            bool claimed = false;
            for (int tries = 0; !gave_up && tries < 1000000 && !(claimed = D::Claim(slot)); ++tries) std::this_thread::yield();
            gave_up = gave_up || !claimed;
            if (claimed) {
                D::Record r;
                r.caller = id;
                D::Publish(slot, id, r);
            }
            published.store(id, std::memory_order_release);
        }
    });
    u64 taken = 0, wrong = 0;
    for (u64 id = 1; id <= kCount; ++id) {
        while (published.load(std::memory_order_acquire) < id) std::this_thread::yield();
        D::Record out;
        D::Lookup l;
        while ((l = D::Take(ring[D::SlotIndex(id)], id, out)) == D::Lookup::Writing) std::this_thread::yield();
        if (l == D::Lookup::Taken) {
            ++taken;
            wrong += out.caller != id;
        }
    }
    writer.join();
    Check(taken == kCount && wrong == 0, "two threads: every record is taken once, by its own id");
}

int RunSuite() {
    g_failed = 0;
    TestToken();
    TestRoom();
    TestUserData();
    TestBuild();
    TestRegisters();
    TestReads();
    TestReadsOf();
    TestJudge();
    TestRing();
    TestFlow();
    TestTwoThreads();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_GX_DISPATCH_TOKENS_MUTANTS
    using D::Mutant;
    int survivors = 0;
    for (int m = 0; m < static_cast<int>(Mutant::kCount); ++m) {
        D::selected_mutant = static_cast<Mutant>(m);
        const int found = RunSuite();
        if (m == static_cast<int>(Mutant::None)) {
            if (found) {
                std::printf("gx dispatch tokens mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("gx dispatch tokens mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("gx dispatch tokens mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("gx dispatch tokens mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("gx dispatch tokens: %d failures\n", g_failed);
        return 1;
    }
    std::printf("gx dispatch tokens: all tests passed\n");
    return 0;
#endif
}
