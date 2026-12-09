// SPDX-License-Identifier: GPL-3.0-or-later
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#define LANTERN_TEST_PID _getpid()
#else
#include <unistd.h>
#define LANTERN_TEST_PID getpid()
#endif

#include "gpu/shim/engine/proof_replay.h"

namespace {
namespace PC = BbEngine::ProofCapture;
namespace PR = BbEngine::ProofReplay;
namespace W = BbEngine::GxWhole;
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
int g_failed = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_PROOF_CAPTURE_MUTANTS
        std::printf("FAILED: %s\n", what);
#else
        (void)what;
#endif
    }
}

bool Contains(const std::string& text, const char* part) {
    return text.find(part) != std::string::npos;
}

std::vector<u8> Bytes(PC::Journal& journal, double seconds) {
    static int serial = 0;
    const std::filesystem::path dir = std::filesystem::path("out") / "test-tmp" / ("proof-capture-" + std::to_string(LANTERN_TEST_PID));
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    if (error) {
        std::printf("FAIL: cannot make %s\n", dir.string().c_str());
        std::exit(1);
    }
    const std::filesystem::path path = dir / ("capture-" + std::to_string(serial++) + ".bin");
    std::FILE* file = std::fopen(path.string().c_str(), "wb");
    if (!file) {
        std::printf("FAIL: cannot write %s\n", path.string().c_str());
        std::exit(1);
    }
    const bool written = journal.Write(file, seconds);
    std::fclose(file);
    Expect(written, "the journal writes");
    file = std::fopen(path.string().c_str(), "rb");
    std::vector<u8> bytes;
    if (file) {
        u8 chunk[4096];
        std::size_t got;
        while ((got = std::fread(chunk, 1, sizeof chunk, file)) > 0) bytes.insert(bytes.end(), chunk, chunk + got);
        std::fclose(file);
    }
    std::filesystem::remove(path, error);
    std::filesystem::remove(dir, error);
    return bytes;
}

PC::IndexEvent IndexSame() {
    PC::IndexEvent e{};
    e.address = 0x200100;
    e.size = 0x100;
    e.seal_base = 0x200000;
    e.seal_bytes = 0x10000;
    e.bound = 0x1000;
    e.bound_offset = 0x40;
    e.bound_room = 0x1000;
    e.hashed_address = e.address;
    e.hashed_size = e.size;
    e.prior_hash = 5;
    e.hash = 5;
    e.seal_id = 3;
    e.seal_generation = 1;
    return e;
}

PC::DispatchEvent DispatchByObject(u32 looked_id, u64 looked_uid) {
    PC::DispatchEvent e{};
    e.mode = 2;
    e.compute = 1;
    e.memoizable = 1;
    e.registered = 1;
    e.held_uid = 7;
    e.found_uid = 7;
    e.served_id = 3;
    e.served_uid = 7;
    e.looked_id = looked_id;
    e.looked_uid = looked_uid;
    e.looked_up = 1;
    return e;
}

struct Whole {
    PC::WholeEvent event{};
    std::vector<PC::RegisterValue> list;
};

Whole MakeWhole(u32 info_in_registers, bool drop_info) {
    auto state = std::make_unique<W::Gx::State>();
    std::memset(state.get(), 0, sizeof *state);
    state->whole.captured = 1;
    state->whole.ps_bound = 1;
    state->whole.ps_registers[11] = 0xff;
    state->render.color_valid = 0x3;
    state->render.blend[0] = 0xff;
    state->render.targets[1][W::kColorInfoWord] = 0x1234;
    std::array<W::Value, W::kMaxValues> values;
    const u32 count = W::RegistersFromRecord(*state, false, values);
    std::vector<u32> registers(W::kRegisterWords, 0);
    for (u32 i = 0; i < count; ++i) registers[values[i].reg] = values[i].value;
    const u32 info = W::kColorFirst + W::kColorStride + W::kColorInfoWord;
    registers[info] = info_in_registers;
    Whole w;
    w.event.record = 0xabc;
    std::memcpy(w.event.render, &state->render, sizeof state->render);
    std::memcpy(w.event.whole, &state->whole, sizeof state->whole);
    for (u32 i = 0; i < count; ++i) {
        if (drop_info && values[i].reg == info) continue;
        w.list.push_back({values[i].reg, registers[values[i].reg]});
    }
    for (u32 slot = 0; slot < W::kColorTargets; ++slot) {
        for (u32 word = 0; word < 6; ++word) {
            const u32 reg = W::kColorFirst + W::kColorStride * slot + word;
            if (drop_info && reg == info) continue;
            w.list.push_back({reg, registers[reg]});
        }
    }
    w.event.registers = u32(w.list.size());
    w.event.game_differ = info_in_registers != 0x1234;
    return w;
}

void NoteWhole(PC::Journal& journal, const Whole& w) {
    journal.Add(PC::Kind::Whole, PC::Bytes(w.event),
                std::span<const u8>(reinterpret_cast<const u8*>(w.list.data()), w.list.size() * sizeof(PC::RegisterValue)));
}

void Describe(PC::Journal& journal) {
    std::array<PC::GroupRange, 2> groups{};
    groups[0] = {0, 8, "stages"};
    groups[1] = {8, 8, "blend"};
    journal.Describe(16, groups);
}

void NoteStageA(PC::Journal& journal, bool keys_equal, u8 byte, u64 used, u64 other, u64 stand_in, bool compiling) {
    PC::StageAEvent e{};
    e.record = 0x77;
    e.used = used;
    e.other = other;
    e.stand_in = stand_in;
    e.record_ok = 1;
    e.register_ok = 1;
    e.compiling = compiling;
    e.keys_equal = keys_equal;
    e.key_bytes = 16;
    std::array<u8, 16> ours{}, theirs{};
    theirs[byte] = keys_equal ? 0 : 1;
    if (keys_equal) journal.Add(PC::Kind::StageA, PC::Bytes(e));
    else journal.Add(PC::Kind::StageA, PC::Bytes(e), std::span<const u8>(ours), std::span<const u8>(theirs));
}

void TestAllSame() {
    PC::Journal journal;
    Expect(journal.Start(1 << 20, 8), "the journal starts");
    Describe(journal);
    for (int i = 0; i < 1500; ++i) journal.Add(PC::Kind::Index, PC::Bytes(IndexSame()));
    for (int i = 0; i < 1200; ++i) NoteStageA(journal, true, 0, 0x10, 0x10, 0, false);
    NoteStageA(journal, true, 0, 0x10, 0x20, 0x10, true);
    const Whole same = MakeWhole(0x1234, false);
    for (int i = 0; i < 1100; ++i) NoteWhole(journal, same);
    for (int i = 0; i < 1000; ++i) journal.Add(PC::Kind::Dispatch, PC::Bytes(DispatchByObject(3, 7)));
    PC::DispatchEvent memo{};
    memo.mode = 2;
    memo.compute = 1;
    memo.memoizable = 1;
    memo.memo_served = 1;
    journal.Add(PC::Kind::Dispatch, PC::Bytes(memo));
    const std::vector<u8> file = Bytes(journal, 60.0);
    PC::Capture capture;
    Expect(PC::Parse(file, capture), "a written capture parses");
    Expect(capture.records.size() == 6, "repeats are stored once");
    Expect(capture.header.seen[u32(PC::Kind::Index)] == 1500 && capture.header.unique[u32(PC::Kind::Index)] == 1, "seen and unique counted");
    const PR::Result result = PR::Replay(capture);
    const auto& index = result.lanes[u32(PC::Kind::Index)];
    Expect(index.checked == 1500 && index.differ == 0, "every repeat replays as a check");
    const auto& stage_a = result.lanes[u32(PC::Kind::StageA)];
    Expect(stage_a.checked == 1201 && stage_a.differ == 0, "a stand-in while the key's pipeline compiles is the same choice offline too");
    const auto& whole = result.lanes[u32(PC::Kind::Whole)];
    Expect(whole.checked == 1100 && whole.differ == 0 && whole.outside == 0, "matching registers replay as the same");
    const auto& dispatch = result.lanes[u32(PC::Kind::Dispatch)];
    Expect(dispatch.checked == 1000 && dispatch.differ == 0 && dispatch.unchecked == 1, "dispatch by object checks, memo hits do not");
    Expect(Contains(dispatch.detail, "binding memo 1") && Contains(dispatch.detail, "by GX object 1000"), "dispatch paths listed");
    const std::string text = PR::Format(capture, result);
    Expect(Contains(text, "Proof index by handle (=2, compare window 60 s in game): PROVEN, 0 differences; checked 1500, differ 0"),
           "the index lane is proven offline");
    Expect(Contains(text, "Proof GX whole records (=2, compare window 60 s in game): PROVEN"), "the whole lane is proven offline");
    Expect(Contains(text, "Proof dispatch images by GX object (=2, compare window 60 s in game): PROVEN"), "the dispatch lane is proven");
}

void TestDifferences() {
    PC::Journal journal;
    Expect(journal.Start(1 << 20, 8), "the journal starts");
    Describe(journal);
    PC::IndexEvent guest = IndexSame();
    guest.hash = 6;
    guest.game_differ = 1;
    journal.Add(PC::Kind::Index, PC::Bytes(guest));
    PC::IndexEvent other_range = IndexSame();
    other_range.hashed_size = 0x80;
    other_range.hash = 9;
    journal.Add(PC::Kind::Index, PC::Bytes(other_range));
    NoteStageA(journal, false, 9, 0x10, 0x10, 0, false);
    NoteStageA(journal, true, 0, 0x10, 0x20, 0x10, false);
    NoteWhole(journal, MakeWhole(0x9999, false));
    NoteWhole(journal, MakeWhole(0x9999, true));
    journal.Add(PC::Kind::Dispatch, PC::Bytes(DispatchByObject(4, 8)));
    const std::vector<u8> file = Bytes(journal, 60.0);
    PC::Capture capture;
    Expect(PC::Parse(file, capture), "parses");
    const PR::Result result = PR::Replay(capture);
    const auto& index = result.lanes[u32(PC::Kind::Index)];
    Expect(index.checked == 2 && index.differ == 1 && index.game_differ == 1, "changed guest bytes differ, a new range only records");
    Expect(Contains(index.first, "guest bytes changed with no CPU-write mark"), "and the index line names it");
    const auto& stage_a = result.lanes[u32(PC::Kind::StageA)];
    Expect(stage_a.differ == 2 && Contains(stage_a.first, "(blend)"), "a key difference names its group");
    const auto& whole = result.lanes[u32(PC::Kind::Whole)];
    Expect(whole.checked == 2 && whole.differ == 1 && whole.outside == 1, "a CB_COLOR1_INFO difference, and one outside the capture");
    Expect(Contains(whole.first, "color target 1 at that difference: record bound 1, written 1") &&
               Contains(whole.first, "INFO 00001234") && Contains(whole.first, "INFO 00009999"),
           "the color target state is written for the first difference");
    const auto& dispatch = result.lanes[u32(PC::Kind::Dispatch)];
    Expect(dispatch.differ == 1 && Contains(dispatch.first, "image 3 (uid 7), the lookup found 4 (uid 8)"), "a dispatch difference");
    Expect(Contains(PR::Format(capture, result), "DIFFERS"), "the lanes say DIFFERS");
}

void TestLimitsAndParse() {
    PC::Journal small;
    Expect(small.Start(sizeof(PC::RecordHeader) + sizeof(PC::IndexEvent), 4), "a small journal starts");
    PC::IndexEvent a = IndexSame(), b = IndexSame();
    b.address += 0x10;
    small.Add(PC::Kind::Index, PC::Bytes(a));
    small.Add(PC::Kind::Index, PC::Bytes(b));
    small.Add(PC::Kind::Index, PC::Bytes(a));
    Expect(small.Header().dropped[u32(PC::Kind::Index)] == 1 && small.Header().records == 1, "a full arena drops and counts");
    std::vector<u8> file = Bytes(small, 1.0);
    PC::Capture capture;
    Expect(PC::Parse(file, capture) && capture.records.size() == 1 && capture.records[0].repeats == 2, "repeats are kept in place");
    std::vector<u8> cut(file.begin(), file.end() - 8);
    Expect(!PC::Parse(cut, capture), "a cut file is refused");
    std::vector<u8> wrong = file;
    wrong[0] = 'X';
    Expect(!PC::Parse(wrong, capture), "another magic is refused");
    std::vector<u8> miscounted = file;
    PC::FileHeader header;
    std::memcpy(&header, miscounted.data(), sizeof header);
    header.records = 2;
    std::memcpy(miscounted.data(), &header, sizeof header);
    Expect(!PC::Parse(miscounted, capture), "a record count that does not match is refused");
    PC::Capture none;
    Expect(PC::Parse(Bytes(small, 0.0), none), "parses again");
    const std::string text = PR::Format(none, PR::Replay(none));
    Expect(Contains(text, "nothing captured for this lane"), "an empty lane says why");
}

PC::DigestEvent Event(u64 identity, u64 digest) {
    PC::DigestEvent e{};
    e.identity = identity;
    e.digest = digest;
    return e;
}

void TestDigests() {
    PC::Journal first, second;
    Expect(first.Start(1 << 16, 6) && second.Start(1 << 16, 6), "two journals start");
    for (u64 i = 0; i < 4; ++i) {
        const PC::DigestEvent e = Event(i, 100 + i);
        first.Add(PC::Kind::Digest, PC::Bytes(e));
        first.Add(PC::Kind::Digest, PC::Bytes(e));
        const PC::DigestEvent f = Event(i, i == 2 ? 999 : 100 + i);
        second.Add(PC::Kind::Digest, PC::Bytes(f));
    }
    const PC::DigestEvent only = Event(50, 1);
    second.Add(PC::Kind::Digest, PC::Bytes(only));
    PC::Capture a, b;
    Expect(PC::Parse(Bytes(first, 1.0), a) && PC::Parse(Bytes(second, 1.0), b), "both parse");
    const PR::DigestDiff d = PR::CompareDigests(a, b);
    Expect(d.both == 4 && d.same == 3 && d.differ == 1 && d.only_a == 0 && d.only_b == 1, "one identity differs, one is new");
    Expect(d.first_identity == 2 && d.first_a == 102 && d.first_b == 999, "the first difference is named");
    Expect(Contains(PR::FormatDigests(d), "4 draw identities in both runs, 3 the same, 1 differ"), "the digest line");
}

struct DrawRig {
    std::array<u64, 6> stages{11, 0, 0, 33, 0, 0};
    std::vector<u8> indices;
    std::array<u8, 48> key{};
    std::vector<BbEngine::ProofDigest::Image> images;
    std::vector<u64> ranges{256, 64};

    DrawRig() {
        for (u32 i = 0; i < 96; ++i) indices.push_back(u8(i * 7));
        for (u32 i = 0; i < key.size(); ++i) key[i] = u8(i);
        BbEngine::ProofDigest::Image image;
        image.bound = true;
        image.format = 37;
        image.width = 1920;
        image.height = 1080;
        image.base_level = 0;
        image.levels = 1;
        images.push_back(image);
        images.push_back({});
    }

    BbEngine::ProofDigest::Draw Draw(const std::vector<u8>& bytes) const {
        BbEngine::ProofDigest::Draw d;
        d.stage_hashes = stages;
        d.vs = stages[3];
        d.ps = stages[0];
        d.indexed = true;
        d.indices_readable = true;
        d.indices = bytes;
        d.index_size = 2;
        d.count = u32(bytes.size() / 2);
        d.instances = 1;
        d.key = key;
        d.images = images;
        d.buffer_ranges = ranges;
        return d;
    }
};

void TestDigestParts() {
    namespace PD = BbEngine::ProofDigest;
    DrawRig rig;
    const std::vector<u8> copy = rig.indices;
    const PC::DigestEvent base = PD::Make(rig.Draw(rig.indices));
    const PC::DigestEvent moved = PD::Make(rig.Draw(copy));
    Expect(rig.indices.data() != copy.data() && base.identity == moved.identity && base.digest == moved.digest,
           "the same index bytes at another address give the same identity and digest");
    Expect(base.vs == 33 && base.ps == 11, "the shaders are named");
    std::vector<u8> changed = rig.indices;
    changed[40] ^= 1;
    Expect(PD::Make(rig.Draw(changed)).identity != base.identity, "other index bytes give another identity");
    PD::Draw unreadable = rig.Draw(rig.indices);
    unreadable.indices_readable = false;
    unreadable.indices = {};
    Expect(PD::Make(unreadable).identity != base.identity, "unreadable indices give their own identity");
    PD::Draw more = rig.Draw(rig.indices);
    more.instances = 2;
    Expect(PD::Make(more).identity != base.identity, "the instance count is part of the identity");

    DrawRig level;
    level.images[0].base_level = 1;
    const PC::DigestEvent leveled = PD::Make(level.Draw(level.indices));
    Expect(leveled.identity == base.identity && leveled.digest != base.digest, "another base level changes the digest only");
    Expect(PD::PartsDiffering(base, leveled) == PD::Images, "a base level is an images difference");
    DrawRig ranged;
    ranged.ranges[1] = 128;
    const PC::DigestEvent other_range = PD::Make(ranged.Draw(ranged.indices));
    Expect(PD::PartsDiffering(base, other_range) == PD::Buffers, "a buffer range is a buffer difference");
    DrawRig keyed;
    keyed.key[5] ^= 0x10;
    const PC::DigestEvent other_key = PD::Make(keyed.Draw(keyed.indices));
    Expect(PD::PartsDiffering(base, other_key) == PD::Pipeline, "a pipeline key byte is a pipeline difference");

    PC::Journal first, second;
    Expect(first.Start(1 << 16, 6) && second.Start(1 << 16, 6), "two digest journals start");
    PC::DigestEvent small_a = base, small_b = other_range;
    small_a.identity = small_b.identity = 7;
    first.Add(PC::Kind::Digest, PC::Bytes(small_a));
    second.Add(PC::Kind::Digest, PC::Bytes(small_a));
    second.Add(PC::Kind::Digest, PC::Bytes(small_b));
    for (int i = 0; i < 5; ++i) {
        first.Add(PC::Kind::Digest, PC::Bytes(base));
        second.Add(PC::Kind::Digest, PC::Bytes(other_key));
    }
    first.Add(PC::Kind::Digest, PC::Bytes(leveled));
    PC::Capture a, b;
    Expect(PC::Parse(Bytes(first, 1.0), a) && PC::Parse(Bytes(second, 1.0), b), "the digest captures parse");
    const PR::DigestDiff d = PR::CompareDigests(a, b);
    Expect(d.both == 2 && d.differ == 2 && d.same == 0, "two identities differ");
    Expect(d.draws_a == 7 && d.draws_b == 7, "the draws of each run are counted");
    Expect(d.first.size() == 2 && d.first[0].identity == base.identity, "the identity with the most draws comes first");
    Expect(d.first.size() == 2 && d.first[0].parts == (PD::Pipeline | PD::Images), "the busy identity differs in pipeline key and images");
    Expect(d.first.size() == 2 && d.first[1].parts == PD::Buffers, "a buffer range only the second run has is named");
    Expect(d.part_counts[0] == 1 && d.part_counts[1] == 1 && d.part_counts[2] == 1, "each part counts its identities");
    const std::string text = PR::FormatDigests(d);
    Expect(Contains(text, "pipeline key, images differ (6 against 5 draws"), "the busy difference line");
    Expect(Contains(text, "buffer ranges differ (1 against 2 draws"), "the buffer difference line");
    Expect(Contains(text, "Differing parts: pipeline key 1, images 1, buffer ranges 1 identities"), "the parts line");
    const PR::DigestDiff self = PR::CompareDigests(a, a);
    Expect(self.differ == 0 && self.same == 2, "a run against itself is the same");

    const std::string list = PR::ListDigests(b);
    u32 lines = 0;
    for (char c : list) lines += c == '\n';
    Expect(lines == 4, "the list has a header and one line per stored digest");
    Expect(list.find("0000000000000007 ") != std::string::npos && list.find("0000000000000007 ") < list.find('\n', list.find('\n') + 1),
           "the list is sorted by identity");
}

int RunSuite() {
    g_failed = 0;
    TestAllSame();
    TestDifferences();
    TestLimitsAndParse();
    TestDigests();
    TestDigestParts();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_PROOF_CAPTURE_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= PC::kMutants; ++m) {
        PC::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("proof-capture mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("proof-capture mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) return 1;
    std::printf("proof-capture mutants: all %d caught\n", PC::kMutants);
    return 0;
#else
    if (RunSuite()) {
        std::printf("proof-capture: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("proof-capture: all tests passed\n");
    return 0;
#endif
}
