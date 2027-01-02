// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <vector>
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"

extern "C" {
void runtime_blocked_report(void) {}
[[noreturn]] void runtime_thread_exit(void*) { std::abort(); }
int sys_pad_type(void) { return 0; }
int sys_pad_button(uint32_t, int) { return 0; }
}

namespace {

int g_failures = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++g_failures;
        std::printf("FAILED: %s\n", what);
    }
}

constexpr std::uint32_t kSmrd = 0x18u << 27;
constexpr std::uint32_t kSopp = 0x17Fu << 23;
constexpr std::uint32_t kSop1 = 0x17Du << 23;
constexpr std::uint32_t kMubuf = 0x38u << 26;
constexpr std::uint32_t kMtbuf = 0x3Au << 26;
constexpr std::uint32_t kInlineZero = 0x80;

std::uint32_t LoadRecord(std::uint32_t sdst, std::uint32_t sbase_pair, std::uint32_t dwords) {
    return kSmrd | (2u << 22) | (sdst << 15) | (sbase_pair << 9) | (1u << 8) | dwords;
}
std::uint32_t WaitAll() {
    return kSopp | (12u << 16);
}
std::uint32_t Return() {
    return kSop1 | (32u << 8);
}
std::uint32_t AddOffset(std::uint32_t vdst, std::uint32_t sgpr) {
    return (37u << 25) | (vdst << 17) | (vdst << 9) | sgpr;
}
void ElementLoad(std::vector<std::uint32_t>& code, std::uint32_t op, std::uint32_t vdata, std::uint32_t srsrc) {
    code.push_back(kMubuf | (op << 18) | (1u << 13));
    code.push_back((kInlineZero << 24) | (srsrc << 16) | (vdata << 8));
}
void TypedElementLoad(std::vector<std::uint32_t>& code, std::uint32_t vdata, std::uint32_t srsrc, std::uint32_t dfmt,
                      std::uint32_t nfmt) {
    code.push_back(kMtbuf | (nfmt << 23) | (dfmt << 19) | (3u << 16) | (1u << 13));
    code.push_back((kInlineZero << 24) | (srsrc << 16) | (vdata << 8));
}

std::optional<Shader::Gcn::FetchShaderData> Parse(const std::vector<std::uint32_t>& code) {
    std::array<std::uint32_t, 16> user_data{};
    const std::uint32_t* address = code.data();
    std::memcpy(user_data.data(), &address, sizeof(address));
    Shader::Info info{};
    info.has_fetch_shader = true;
    info.fetch_shader_sgpr_base = 0;
    info.user_data = user_data;
    return Shader::Gcn::ParseFetchShader(info);
}

void TestSeparateLoads() {
    static std::vector<std::uint32_t> code{LoadRecord(8, 1, 0), LoadRecord(12, 1, 4), WaitAll()};
    ElementLoad(code, 3, 4, 2);
    ElementLoad(code, 2, 8, 3);
    code.push_back(WaitAll());
    code.push_back(Return());
    const auto data = Parse(code);
    Expect(data.has_value(), "the separate-loads fetch shader of the header comment parses");
    if (!data) return;
    Expect(data->attributes.size() == 2, "it has two elements");
    if (data->attributes.size() != 2) return;
    Expect(data->attributes[0].dest_vgpr == 4 && data->attributes[0].num_elements == 4,
           "the first element is xyzw into v4");
    Expect(data->attributes[0].sgpr_base == 2 && data->attributes[0].dword_offset == 0,
           "the first element's V# is record 0 of the table in s[2:3]");
    Expect(data->attributes[1].dest_vgpr == 8 && data->attributes[1].num_elements == 3 &&
               data->attributes[1].dword_offset == 4,
           "the second element is xyz into v8 from record 1");
    Expect(data->vertex_offset_sgpr == -1 && data->instance_offset_sgpr == -1, "it adds no offsets");
}

void TestInterleavedLoadsAndOffsets() {
    static std::vector<std::uint32_t> code{LoadRecord(4, 1, 0), WaitAll(), AddOffset(0, 12), AddOffset(3, 13)};
    ElementLoad(code, 3, 4, 1);
    code.push_back(LoadRecord(4, 1, 8));
    code.push_back(WaitAll());
    TypedElementLoad(code, 8, 1, 13, 7);
    code.push_back(WaitAll());
    code.push_back(Return());
    const auto data = Parse(code);
    Expect(data.has_value(), "the interleaved fetch shader with vertex and instance offsets parses");
    if (!data) return;
    Expect(data->vertex_offset_sgpr == 12, "v_add_i32 into v0 sets the vertex offset register");
    Expect(data->instance_offset_sgpr == 13, "v_add_i32 into v3 sets the instance offset register");
    Expect(data->attributes.size() == 2, "it has two elements");
    if (data->attributes.size() != 2) return;
    Expect(data->attributes[1].dword_offset == 8 && data->attributes[1].data_format == 13 &&
               data->attributes[1].num_format == 7,
           "the typed element keeps its record and format");
}

void TestOtherProgramAtTheAddress() {
    static std::vector<std::uint32_t> code{LoadRecord(4, 1, 0), WaitAll(), AddOffset(1, 12)};
    ElementLoad(code, 3, 4, 1);
    code.push_back(Return());
    Expect(!Parse(code).has_value(),
           "v_add_i32 into v1 (fetch_shader.cpp:109 after the lamp 3302950 warp) is refused, not unreachable");
}

void TestLoadPastTheTable() {
    static std::vector<std::uint32_t> code{LoadRecord(120, 1, 0), WaitAll()};
    ElementLoad(code, 3, 4, 2);
    code.push_back(Return());
    Expect(!Parse(code).has_value(), "a record load into s120 is refused, not written past the 104-entry table");
}

void TestElementPastTheTable() {
    static std::vector<std::uint32_t> code{LoadRecord(8, 1, 0), WaitAll()};
    ElementLoad(code, 3, 4, 27);
    code.push_back(Return());
    Expect(!Parse(code).has_value(), "an element read through s[108:111] is refused, not read past the table");
}

void TestRefusalIsNotCached() {
    static std::vector<std::uint32_t> code{LoadRecord(4, 1, 0), WaitAll(), AddOffset(1, 12)};
    ElementLoad(code, 3, 4, 1);
    code.push_back(Return());
    Expect(!Parse(code).has_value(), "the other program at the address is refused");
    code[2] = AddOffset(0, 12);
    const auto data = Parse(code);
    Expect(data.has_value() && data->vertex_offset_sgpr == 12,
           "the fetch shader written there afterwards parses: the refusal was not kept");
}

}

int main() {
    TestSeparateLoads();
    TestInterleavedLoadsAndOffsets();
    TestOtherProgramAtTheAddress();
    TestLoadPastTheTable();
    TestElementPastTheTable();
    TestRefusalIsNotCached();
    if (g_failures) {
        std::printf("fetch-parse-test: %d failures\n", g_failures);
        return 1;
    }
    std::printf("fetch-parse-test: all tests passed\n");
    return 0;
}
