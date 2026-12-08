// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/dcx_inflate_core.h"
#include <zlib.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

using namespace BbEngine::DcxInflate;
using Bytes = std::vector<std::uint8_t>;

namespace {
int g_failed = 0;
void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++g_failed;
    }
}

Bytes Deflate(const Bytes& data, int level, int window_bits, int strategy = Z_DEFAULT_STRATEGY) {
    z_stream z{};
    deflateInit2(&z, level, Z_DEFLATED, window_bits, 9, strategy);
    Bytes out(deflateBound(&z, uLong(data.size())) + 64);
    z.next_in = const_cast<Bytef*>(data.data());
    z.avail_in = uInt(data.size());
    z.next_out = out.data();
    z.avail_out = uInt(out.size());
    deflate(&z, Z_FINISH);
    out.resize(z.total_out);
    deflateEnd(&z);
    return out;
}

struct Reference {
    Bytes out;
    int ret = 0;
    std::uint64_t total_in = 0, adler = 0;
    int data_type = 0;
};
Reference Inflate(const std::uint8_t* in, std::size_t n, std::size_t out_size, std::size_t chunk) {
    Reference r;
    r.out.resize(out_size);
    z_stream z{};
    inflateInit(&z);
    z.next_out = r.out.data();
    z.avail_out = uInt(out_size);
    std::size_t at = 0;
    do {
        const std::size_t take = std::min(chunk, n - at);
        z.next_in = const_cast<Bytef*>(in + at);
        z.avail_in = uInt(take);
        r.ret = inflate(&z, Z_NO_FLUSH);
        at += take - z.avail_in;
    } while (r.ret == Z_OK && (at < n || z.avail_in));
    r.out.resize(z.total_out);
    r.total_in = z.total_in;
    r.adler = z.adler;
    r.data_type = z.data_type;
    inflateEnd(&z);
    return r;
}

struct Guest {
    alignas(16) std::array<std::uint8_t, Stream::kSize> strm{};
    alignas(16) std::array<std::uint8_t, 0x2000> state{};
    Guest(const std::uint8_t* in, std::size_t n, std::uint8_t* out, std::size_t out_size, std::uint32_t wbits = 15) {
        Put<std::uint64_t>(strm.data(), Stream::kNextIn, reinterpret_cast<std::uint64_t>(in));
        Put<std::uint32_t>(strm.data(), Stream::kAvailIn, std::uint32_t(n));
        Put<std::uint64_t>(strm.data(), Stream::kNextOut, reinterpret_cast<std::uint64_t>(out));
        Put<std::uint32_t>(strm.data(), Stream::kAvailOut, std::uint32_t(out_size));
        Put<std::uint64_t>(strm.data(), Stream::kState, reinterpret_cast<std::uint64_t>(state.data()));
        Put<std::uint64_t>(strm.data(), Stream::kAdler, 1);
        Put<std::int32_t>(state.data(), State::kWrap, 1);
        Put<std::uint32_t>(state.data(), State::kWbits, wbits);
    }
    std::uint64_t S(std::size_t at) const { return Get<std::uint64_t>(strm.data(), at); }
    std::uint32_t S32(std::size_t at) const { return Get<std::uint32_t>(strm.data(), at); }
    std::uint64_t T(std::size_t at) const { return Get<std::uint64_t>(state.data(), at); }
    std::uint32_t T32(std::size_t at) const { return Get<std::uint32_t>(state.data(), at); }
};

void OneStream(const Bytes& data, int level, int window_bits, const char* name) {
    const Bytes packed = Deflate(data, level, window_bits);
    Bytes tail = packed;
    tail.insert(tail.end(), {0xde, 0xad, 0xbe, 0xef, 0x11});
    for (const Bytes* in : {static_cast<const Bytes*>(&packed), static_cast<const Bytes*>(&tail)}) {
        Bytes out(data.size() + 7, 0xcc);
        Guest g(in->data(), in->size(), out.data(), out.size());
        const Outcome o = Whole(g.strm.data(), Z_NO_FLUSH);
        const Reference ref = Inflate(in->data(), in->size(), out.size(), 0x4000);
        char what[160];
        std::snprintf(what, sizeof what, "%s level %d window %d%s: decoded whole", name, level, window_bits,
                      in == &tail ? " with trailing bytes" : "");
        Check(o == Outcome::Done, what);
        if (o != Outcome::Done) continue;
        std::snprintf(what, sizeof what, "%s level %d window %d: same bytes and counters as zlib", name, level, window_bits);
        Check(ref.ret == Z_STREAM_END && std::equal(ref.out.begin(), ref.out.end(), out.begin()) && ref.out.size() == data.size() &&
                  g.S(Stream::kTotalOut) == ref.out.size() && g.S(Stream::kTotalIn) == ref.total_in &&
                  g.S(Stream::kAdler) == ref.adler && g.S32(Stream::kDataType) == std::uint32_t(ref.data_type) &&
                  g.S32(Stream::kAvailIn) == in->size() - ref.total_in &&
                  g.S(Stream::kNextIn) == reinterpret_cast<std::uint64_t>(in->data() + ref.total_in) &&
                  g.S(Stream::kNextOut) == reinterpret_cast<std::uint64_t>(out.data() + data.size()) &&
                  g.S32(Stream::kAvailOut) == 7 && out[data.size()] == 0xcc,
              what);
        std::snprintf(what, sizeof what, "%s level %d window %d: the state ends as the game's inflate leaves it", name, level,
                      window_bits);
        Check(g.T32(State::kMode) == State::kDoneMode && g.T32(State::kLast) == 1 && g.T(State::kCheck) == ref.adler &&
                  g.T(State::kTotal) == data.size() && g.T(State::kHold) == 0 && g.T32(State::kBits) == 0 &&
                  g.T32(State::kDmax) == (1u << ((packed[0] >> 4) + 8)) && g.T32(State::kFlags) == 0,
              what);
    }
}

void Streams() {
    std::mt19937 rng(7);
    Bytes empty, one{0x41}, random(300000), text, runs(1 << 20);
    for (auto& b : random) b = std::uint8_t(rng());
    for (int i = 0; i < 40000; ++i) text.push_back(std::uint8_t("the hunter dreams of the moon "[i % 30] ^ (i % 977 == 0)));
    for (std::size_t i = 0; i < runs.size(); ++i) runs[i] = std::uint8_t((i / 4096) & 0xff);
    for (int level : {0, 1, 6, 9}) {
        for (int bits : {9, 12, 15}) {
            OneStream(empty, level, bits, "empty");
            OneStream(one, level, bits, "one byte");
            OneStream(text, level, bits, "text");
            OneStream(runs, level, bits, "runs");
        }
        OneStream(random, level, 15, "random");
    }
    Bytes huff = Deflate(text, 9, 15, Z_HUFFMAN_ONLY), rle = Deflate(runs, 9, 15, Z_RLE), fixed = Deflate(text, 9, 15, Z_FIXED);
    for (const Bytes* p : {&huff, &rle, &fixed}) {
        const Bytes& src = p == &rle ? runs : text;
        Bytes out(src.size());
        Guest g(p->data(), p->size(), out.data(), out.size());
        Check(Whole(g.strm.data(), Z_FINISH) == Outcome::Done && out == src, "Huffman-only, RLE and fixed-code streams decode whole");
    }
}

template <typename F> void Declines(const char* what, Outcome want, F&& setup) {
    Bytes data(50000);
    for (std::size_t i = 0; i < data.size(); ++i) data[i] = std::uint8_t(i * 7 / 13);
    Bytes packed = Deflate(data, 6, 15);
    Bytes out(data.size(), 0);
    int flush = Z_NO_FLUSH;
    std::uint32_t wbits = 15;
    std::size_t in_size = packed.size(), out_size = out.size();
    setup(packed, in_size, out_size, flush, wbits);
    Guest g(packed.data(), in_size, out.data(), out_size, wbits);
    if (want == Outcome::NotFresh) Put<std::uint32_t>(g.state.data(), State::kMode, 0x0b);
    const auto strm = g.strm;
    const auto state = g.state;
    const Outcome o = Whole(g.strm.data(), flush);
    char line[160];
    std::snprintf(line, sizeof line, "%s: the game's inflate runs, nothing in the stream or its state changed", what);
    Check(o == want && g.strm == strm && g.state == state, line);
}

void Declined() {
    Declines("output one byte short", Outcome::Decoder, [](Bytes&, std::size_t&, std::size_t& out, int&, std::uint32_t&) { --out; });
    Declines("input cut short", Outcome::Decoder, [](Bytes&, std::size_t& in, std::size_t&, int&, std::uint32_t&) { in -= 9; });
    Declines("trailer cut short", Outcome::Decoder, [](Bytes&, std::size_t& in, std::size_t&, int&, std::uint32_t&) { in -= 1; });
    Declines("wrong check value", Outcome::Decoder, [](Bytes& p, std::size_t& in, std::size_t&, int&, std::uint32_t&) { p[in - 1] ^= 1; });
    Declines("corrupt block", Outcome::Decoder, [](Bytes& p, std::size_t&, std::size_t&, int&, std::uint32_t&) { p[2] = 0xff; p[3] = 0xff; });
    Declines("Z_BLOCK", Outcome::Flush, [](Bytes&, std::size_t&, std::size_t&, int& f, std::uint32_t&) { f = 5; });
    Declines("Z_TREES", Outcome::Flush, [](Bytes&, std::size_t&, std::size_t&, int& f, std::uint32_t&) { f = 6; });
    Declines("no input", Outcome::NoInput, [](Bytes&, std::size_t& in, std::size_t&, int&, std::uint32_t&) { in = 0; });
    Declines("stream mid-way", Outcome::NotFresh, [](Bytes&, std::size_t&, std::size_t&, int&, std::uint32_t&) {});
    Declines("preset dictionary", Outcome::Header, [](Bytes& p, std::size_t&, std::size_t&, int&, std::uint32_t&) {
        p[1] = std::uint8_t((p[1] & 0xc0) | 0x20);
        p[1] = std::uint8_t(p[1] + (31 - ((p[0] << 8) | p[1]) % 31) % 31);
    });
    Declines("bad header check", Outcome::Header, [](Bytes& p, std::size_t&, std::size_t&, int&, std::uint32_t&) { p[1] ^= 1; });
    Declines("gzip wrapper", Outcome::Header, [](Bytes& p, std::size_t&, std::size_t&, int&, std::uint32_t&) { p[0] = 0x1f; p[1] = 0x8b; });
    Declines("window larger than the state's", Outcome::Window, [](Bytes&, std::size_t&, std::size_t&, int&, std::uint32_t& w) { w = 14; });

    Bytes data(1000, 3), out(1000);
    Bytes packed = Deflate(data, 6, 15);
    for (int field = 0; field < 7; ++field) {
        Guest g(packed.data(), packed.size(), out.data(), out.size());
        switch (field) {
        case 0: Put<std::int32_t>(g.state.data(), State::kWrap, 2); break;
        case 1: Put<std::uint32_t>(g.state.data(), State::kBits, 8); break;
        case 2: Put<std::uint64_t>(g.state.data(), State::kHold, 0x78); break;
        case 3: Put<std::uint64_t>(g.strm.data(), Stream::kTotalIn, 2); break;
        case 4: Put<std::uint64_t>(g.state.data(), State::kHead, 0x1000); break;
        case 5: Put<std::int32_t>(g.state.data(), State::kHaveDict, 1); break;
        case 6: Put<std::uint64_t>(g.strm.data(), Stream::kNextOut, 0); break;
        }
        const auto before = g.strm;
        Check(Whole(g.strm.data(), Z_NO_FLUSH) == Outcome::NotFresh && g.strm == before,
              "a stream that is not fresh, not plain zlib or has a header record is left to the game");
    }
}

struct FakeSource {
    Bytes data;
    std::size_t at = 0;
    int fail_at = -1;
    int reads = 0, notes = 0;
    std::uint32_t error = 0;
    std::size_t grow_limit = SIZE_MAX;
    std::int32_t Read(std::uint64_t, std::uint64_t buffer, std::uint64_t size) {
        if (reads++ == fail_at) {
            error = 0xfffffc18;
            return -1;
        }
        const std::size_t n = std::min<std::size_t>(size, data.size() - at);
        std::memcpy(reinterpret_cast<void*>(buffer), data.data() + at, n);
        at += n;
        return std::int32_t(n);
    }
    std::uint32_t Error(std::uint64_t) const { return error; }
    void NoteError(std::uint64_t, std::uint32_t) { ++notes; }
    void* Grow(void* p, std::size_t n) { return n > grow_limit ? nullptr : std::realloc(p, n); }
};

void ReadAhead() {
    alignas(16) std::array<std::uint8_t, 0x100> reader{};
    std::array<std::uint8_t, 0x4000> chunk{};
    Put<std::uint64_t>(reader.data(), Reader::kSource, 0x1234);
    Put<std::uint64_t>(reader.data(), Reader::kChunk, reinterpret_cast<std::uint64_t>(chunk.data()));
    Put<std::uint64_t>(reader.data(), Reader::kChunkSize, chunk.size());
    const auto at = reinterpret_cast<std::uint64_t>(reader.data());
    std::mt19937 rng(3);
    for (std::size_t size : {std::size_t(0), std::size_t(1), std::size_t(0x4000), std::size_t(0x4001), std::size_t(5000000)}) {
        FakeSource src;
        src.data.resize(size);
        for (auto& b : src.data) b = std::uint8_t(rng());
        Ahead a = ReadAll(src, at, std::size_t(64) << 20);
        Check(!a.failed && a.size == size && (size == 0 || std::memcmp(a.data, src.data.data(), size) == 0) &&
                  src.notes == src.reads && src.reads == int((size + 0x3fff) / 0x4000) + 1,
              "read whole: every chunk in order, the reader told the source's error after every read, up to the end");
        std::free(a.data);
    }
    FakeSource capped;
    capped.data.resize(0x4000 * 10);
    Ahead a = ReadAll(capped, at, 0x4000 * 3);
    Check(!a.failed && a.size == 0x4000 * 3 && capped.at == a.size, "read whole stops at the cap and leaves the rest to the reader");
    std::free(a.data);
    FakeSource failing;
    failing.data.resize(0x4000 * 4);
    failing.fail_at = 2;
    a = ReadAll(failing, at, std::size_t(64) << 20);
    Check(a.failed && a.size == 0x4000 * 2 && failing.notes == failing.reads, "a read error ends the read and is kept for the reader");
    std::free(a.data);
    FakeSource first;
    first.data.resize(100);
    first.fail_at = 0;
    a = ReadAll(first, at, std::size_t(64) << 20);
    Check(a.failed && a.size == 0 && !a.data, "a failed first read holds nothing");
    FakeSource tight;
    tight.data.resize(0x4000 * 40);
    tight.grow_limit = 0x4000 * 16;
    a = ReadAll(tight, at, std::size_t(64) << 20);
    Check(a.failed && a.size == 0x4000 * 16, "no memory for more ends the read as failed");
    std::free(a.data);
}

void SiteChecks() {
    using namespace BbEngine::DcxInflate::Sites;
    Bytes image(kReaderInflateCall + 0x100, 0);
    auto put = [&](std::size_t at, std::span<const std::uint8_t> b) { std::memcpy(image.data() + at, b.data(), b.size()); };
    put(kInflate, kInflateEntry);
    put(kInflateEnd, kInflateEndEntry);
    put(kReader, kReaderEntry);
    put(kReaderInflateCall, kReaderInflateCallBytes);
    Check(FirstDifferent(image.data(), image.size()) == Site::None, "1.09's bytes at every site: installed");
    const std::size_t at[] = {kInflate + 3, kInflateEnd + 13, kReader, kReaderInflateCall + 10};
    const Site want[] = {Site::Inflate, Site::InflateEnd, Site::Reader, Site::Reader};
    for (std::size_t i = 0; i < std::size(at); ++i) {
        image[at[i]] ^= 0x40;
        Check(FirstDifferent(image.data(), image.size()) == want[i], "one changed byte refuses the install and names its site");
        image[at[i]] ^= 0x40;
    }
    Check(FirstDifferent(image.data(), kReaderInflateCall + 4) == Site::Reader, "an image too short is refused");
    Check(FirstDifferent(nullptr, 0) == Site::Inflate, "no image is refused");
    const auto eboot = std::getenv("LANTERN_DCX_EBOOT");
    if (!eboot || !*eboot) return;
    std::ifstream f(eboot, std::ios::binary);
    Bytes elf((std::istreambuf_iterator<char>(f)), {});
    constexpr std::size_t kTextFileOffset = 0x4000;
    Check(elf.size() > kTextFileOffset && FirstDifferent(elf.data() + kTextFileOffset, elf.size() - kTextFileOffset) == Site::None,
          "the 1.09 executable holds the expected bytes at every site");
}

struct Dcx {
    std::size_t data = 0, packed = 0, size = 0;
};
std::uint32_t Be32(const Bytes& b, std::size_t at) {
    return (std::uint32_t(b[at]) << 24) | (std::uint32_t(b[at + 1]) << 16) | (std::uint32_t(b[at + 2]) << 8) | b[at + 3];
}
bool ParseDcx(const Bytes& b, Dcx& d) {
    if (b.size() < 0x4c || std::memcmp(b.data(), "DCX\0", 4) || std::memcmp(b.data() + 0x18, "DCS\0", 4) ||
        std::memcmp(b.data() + 0x24, "DCP\0DFLT", 8))
        return false;
    const std::size_t dca = 0x24 + Be32(b, 0x2c);
    if (dca + 8 > b.size() || std::memcmp(b.data() + dca, "DCA\0", 4)) return false;
    d.size = Be32(b, 0x1c);
    d.packed = Be32(b, 0x20);
    d.data = dca + Be32(b, dca + 4);
    return d.data + d.packed <= b.size();
}

int Bench(const char* folder) {
    using Clock = std::chrono::steady_clock;
    double ours = 0, chunked = 0, whole = 0;
    std::uint64_t files = 0, packed = 0, unpacked = 0, differ = 0, declined = 0, skipped = 0, trailing = 0;
    Bytes file, mine, theirs;
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(folder, ec); it != std::filesystem::recursive_directory_iterator();
         it.increment(ec)) {
        if (ec) break;
        if (!it->is_regular_file(ec)) continue;
        std::string ext = it->path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        if (ext != ".dcx") continue;
        std::ifstream f(it->path(), std::ios::binary);
        file.assign(std::istreambuf_iterator<char>(f), {});
        Dcx d;
        if (!ParseDcx(file, d)) {
            ++skipped;
            continue;
        }
        const std::uint8_t* in = file.data() + d.data;
        if (d.data + d.packed != file.size()) ++trailing;
        mine.assign(d.size, 0);
        Guest g(in, d.packed, mine.data(), mine.size());
        const auto t0 = Clock::now();
        const Outcome o = Whole(g.strm.data(), Z_NO_FLUSH);
        const auto t1 = Clock::now();
        const Reference ref = Inflate(in, d.packed, d.size, 0x4000);
        const auto t2 = Clock::now();
        theirs.assign(d.size, 0);
        uLongf n = uLongf(d.size);
        uncompress(theirs.data(), &n, in, uLong(d.packed));
        const auto t3 = Clock::now();
        ours += std::chrono::duration<double, std::milli>(t1 - t0).count();
        chunked += std::chrono::duration<double, std::milli>(t2 - t1).count();
        whole += std::chrono::duration<double, std::milli>(t3 - t2).count();
        ++files;
        packed += d.packed;
        unpacked += d.size;
        if (o != Outcome::Done) {
            ++declined;
            std::printf("declined (%d): %s\n", int(o), it->path().string().c_str());
            continue;
        }
        if (ref.ret != Z_STREAM_END || ref.out != mine || ref.total_in != g.S(Stream::kTotalIn) || ref.adler != g.S(Stream::kAdler) ||
            n != d.size) {
            ++differ;
            std::printf("DIFFERS: %s\n", it->path().string().c_str());
        }
    }
    std::printf("dcx-bench: %llu files, %.1f MB packed, %.1f MB unpacked, %llu not DCX/DFLT, %llu declined, %llu differ, "
                "%llu with bytes after the stream\n",
                static_cast<unsigned long long>(files), double(packed) / 1e6, double(unpacked) / 1e6,
                static_cast<unsigned long long>(skipped), static_cast<unsigned long long>(declined),
                static_cast<unsigned long long>(differ), static_cast<unsigned long long>(trailing));
    std::printf("dcx-bench: native whole %.0f ms (%.0f MB/s); zlib %s in 16 KiB input chunks as the game reads %.0f ms (%.0f MB/s), "
                "%.2fx; zlib whole buffer %.0f ms (%.0f MB/s), %.2fx\n",
                ours, double(unpacked) / 1e3 / ours, zlibVersion(), chunked, double(unpacked) / 1e3 / chunked, chunked / ours, whole,
                double(unpacked) / 1e3 / whole, whole / ours);
    return differ || declined || files == 0 ? 1 : 0;
}
}

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--mutants") == 0) {
        std::printf("%d\n", 8);
        return 0;
    }
    if (argc == 3 && std::strcmp(argv[1], "--folder") == 0) return Bench(argv[2]);
    Streams();
    Declined();
    ReadAhead();
    SiteChecks();
    if (g_failed) {
        std::printf("dcx-inflate-test: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("dcx-inflate-test: every check passed\n");
    return 0;
}
