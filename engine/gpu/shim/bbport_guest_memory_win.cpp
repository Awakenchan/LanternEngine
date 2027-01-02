// SPDX-License-Identifier: GPL-3.0-or-later
#ifdef _WIN32
#include "bbport_guest_memory.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <windows.h>
#include "common/path_util.h"
#include "bbport_toggles.h"
#include "engine/free_trace.h"
#include "engine/ram_census.h"
#include "engine/vram_arena.h"
#include "video_core/renderer_vulkan/vk_instance.h"

extern "C" unsigned char* runtime_memory_backing(uint64_t* direct_size);
extern "C" int win_mem_commit(uint64_t phys, uint64_t size);

namespace BbGuestMemory {
namespace {
using u64 = std::uint64_t;
constexpr std::size_t MaxChunks = 1024;

u64 WindowBytes() {
    static const u64 bytes = BbEngine::RamCensus::ImportWindowBytes(std::getenv("LANTERN_IMPORT_WINDOW_MB"));
    return bytes;
}

const Vulkan::Instance* vk_instance = nullptr;
std::uint32_t import_types = 0;
std::mutex mutex;
std::array<Chunk*, MaxChunks> chunks{};
std::array<bool, MaxChunks> failed{};
std::atomic<u64> chunk_bytes{0};

std::array<std::uint32_t, VK_MAX_MEMORY_TYPES> TypeFlags(std::uint32_t& count) {
    const auto props = vk_instance->GetPhysicalDevice().getMemoryProperties();
    std::array<std::uint32_t, VK_MAX_MEMORY_TYPES> flags{};
    count = props.memoryTypeCount;
    for (std::uint32_t i = 0; i < count; ++i) {
        flags[i] = std::uint32_t(props.memoryTypes[i].propertyFlags);
    }
    return flags;
}

bool StrictImport() {
    static const bool on = [] {
        const bool enabled = BbEngine::VramArena::StrictImportEnabled(std::getenv("LANTERN_IMPORT_STRICT"));
        if (enabled) {
            std::printf("Guest memory: LANTERN_IMPORT_STRICT=1: the game's memory is imported only into a "
                        "host-visible, host-coherent memory type, and BB_GUEST_IN_PLACE stays off when the arena "
                        "cannot take that type\n");
        }
        return enabled;
    }();
    return on;
}

std::uint32_t PickType(std::uint32_t bits) {
    std::uint32_t count = 0;
    const auto flags = TypeFlags(count);
    return BbEngine::VramArena::ImportType(bits, flags.data(), count, StrictImport());
}

bool Import(void* pointer, u64 size, vk::Buffer& buffer, vk::DeviceMemory& memory,
            const char** failed_step) {
    const vk::Device dev = vk_instance->GetDevice();
    const auto [props_result, props] = dev.getMemoryHostPointerPropertiesEXT(
        vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT, pointer);
    const std::uint32_t type = props_result == vk::Result::eSuccess
                                   ? PickType(props.memoryTypeBits & (import_types ? import_types : ~0u))
                                   : ~0u;
    if (type == ~0u) {
        *failed_step = "the driver's host pointer check";
        return false;
    }
    const vk::ExternalMemoryBufferCreateInfo external{
        .handleTypes = vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT,
    };
    const auto [buffer_result, made] = dev.createBuffer({
        .pNext = &external,
        .size = size,
        .usage = ChunkUsage,
        .sharingMode = vk::SharingMode::eExclusive,
    });
    if (buffer_result != vk::Result::eSuccess) {
        *failed_step = "buffer creation";
        return false;
    }
    const vk::ImportMemoryHostPointerInfoEXT import_info{
        .handleType = vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT,
        .pHostPointer = pointer,
    };
    const auto [memory_result, imported] = dev.allocateMemory({
        .pNext = &import_info,
        .allocationSize = size,
        .memoryTypeIndex = type,
    });
    if (memory_result != vk::Result::eSuccess) {
        dev.destroyBuffer(made);
        *failed_step = "the import";
        return false;
    }
    if (dev.bindBufferMemory(made, imported, 0) != vk::Result::eSuccess) {
        dev.freeMemory(imported);
        dev.destroyBuffer(made);
        *failed_step = "binding";
        return false;
    }
    buffer = made;
    memory = imported;
    return true;
}
}

vk::ExternalMemoryHandleTypeFlagBits ChunkHandleType() {
    return vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT;
}

std::uint32_t ChunkMemoryTypes() {
    if (!vk_instance || import_types == 0) {
        return 0;
    }
    std::uint32_t count = 0;
    const auto flags = TypeFlags(count);
    return BbEngine::VramArena::ImportMask(import_types, flags.data(), count);
}

bool PcModelGpu(const Vulkan::Instance& instance) {
    static const bool ok = [&] {
        if (instance.GetVendorID() == 0x1002 && !instance.IsVertexInputDynamicState()) {
            const char* force = std::getenv("BB_GUEST_IN_PLACE_LEGACY_AMD");
            if (!(force && force[0] == '1')) {
                std::printf("Guest memory: AMD's legacy driver (Polaris, Vega, older APUs) draws "
                            "wrong lights and vertices with the PC memory model "
                            "(BB_GUEST_IN_PLACE_LEGACY_AMD=1 keeps it on)\n");
                return false;
            }
        }
        const char* any = std::getenv("BB_PC_MODEL_ANY_GPU");
        if (instance.GetVendorID() != 0x10de && !(any && any[0] == '1')) {
            std::printf("Guest memory: the PC memory model stays off on this GPU (vendor 0x%04x): players "
                        "with AMD and Intel GPUs reported broken lighting and a falling frame rate with "
                        "it (BB_PC_MODEL_ANY_GPU=1 turns it on)\n",
                        instance.GetVendorID());
            return false;
        }
        if (const std::filesystem::path user = Common::FS::EnvPath("BB_GPU_USER_DIR"); !user.empty() && !(any && any[0] == '1')) {
            const std::filesystem::path path = user / "pc-model-hung";
            if (std::FILE* mark = _wfopen(path.c_str(), L"rb")) {
                char tag[4] = {};
                const bool current = std::fread(tag, 1, 3, mark) == 3 && std::memcmp(tag, "[2]", 3) == 0;
                std::fclose(mark);
                if (!current) {
                    std::error_code removed;
                    std::filesystem::remove(path, removed);
                    std::printf("Guest memory: an older pc-model-hung mark was removed: the freezes that wrote it "
                                "came from the object motion worker, fixed since\n");
                    return true;
                }
                std::printf("Guest memory: the PC memory model stays off on this PC: the GPU stopped "
                            "answering with it in an earlier session (delete user\\pc-model-hung or set "
                            "BB_PC_MODEL_ANY_GPU=1 to try it again)\n");
                return false;
            }
        }
        return true;
    }();
    return ok;
}

bool Usable(const Vulkan::Instance& instance) {
    static const bool usable = [&] {
        if (!instance.IsGuestMemoryImportSupported()) {
            std::printf("Guest memory: the driver cannot import system memory "
                        "(VK_EXT_external_memory_host)\n");
            return false;
        }
        vk_instance = &instance;
        constexpr u64 Size = 2 << 20;
        HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            DWORD(Size), nullptr);
        void* view = section ? MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, Size) : nullptr;
        vk::Buffer buffer;
        vk::DeviceMemory memory;
        const char* step = "mapping a test section";
        bool imported = view && Import(view, Size, buffer, memory, &step);
        if (imported) {
            const vk::Device dev = instance.GetDevice();
            const auto [arena_result, arena] = dev.createBuffer({
                .flags = vk::BufferCreateFlagBits::eSparseBinding |
                         vk::BufferCreateFlagBits::eSparseResidency,
                .size = u64(1) << 30,
                .usage = ChunkUsage,
                .sharingMode = vk::SharingMode::eExclusive,
            });
            if (arena_result == vk::Result::eSuccess) {
                const auto arena_types = dev.getBufferMemoryRequirements(arena).memoryTypeBits;
                const auto [props_result, props] = dev.getMemoryHostPointerPropertiesEXT(
                    vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT, view);
                import_types = props_result == vk::Result::eSuccess ? props.memoryTypeBits : 0;
                std::uint32_t count = 0;
                const auto flags = TypeFlags(count);
                const std::uint32_t valid = BbEngine::VramArena::ImportMask(import_types, flags.data(), count);
                if (!BbEngine::VramArena::InPlaceAllowed(arena_types, valid)) {
                    if (StrictImport()) {
                        std::printf("Guest memory: BB_GUEST_IN_PLACE=1 refused (LANTERN_IMPORT_STRICT=1), the game's "
                                    "memory stays copied: the arena's memory types (0x%x) include no host-coherent "
                                    "type the import takes (imports 0x%x, valid 0x%x), and binding it there is "
                                    "outside the Vulkan spec\n",
                                    arena_types, import_types, valid);
                        imported = false;
                    } else {
                        std::printf("Guest memory: the arena lists no memory type a host import may "
                                    "use (0x%x, imports 0x%x): its blocks are bound to imports anyway, "
                                    "outside the Vulkan spec (LANTERN_IMPORT_STRICT=1 refuses it)\n",
                                    arena_types, import_types);
                    }
                }
                dev.destroyBuffer(arena);
            }
            dev.destroyBuffer(buffer);
            dev.freeMemory(memory);
        } else if (view) {
            std::printf("Guest memory: importing a section view failed at %s\n", step);
        }
        if (!imported) {
            vk_instance = nullptr;
        }
        if (view) {
            UnmapViewOfFile(view);
        }
        if (section) {
            CloseHandle(section);
        }
        return imported;
    }();
    return usable;
}

void Install(const Vulkan::Instance& instance) {
    const char* in_place = std::getenv("BB_GUEST_IN_PLACE");
    if (!(in_place && in_place[0] == '1') || !PcModelGpu(instance) || !Usable(instance)) {
        return;
    }
    std::printf("Guest memory: the GPU imports the game's memory in %llu MiB chunks as it uses "
                "them (VK_EXT_external_memory_host); each import pins its pages in RAM "
                "(LANTERN_IMPORT_WINDOW_MB=16, 32, 64 or 128: smaller windows, only what the GPU uses)\n",
                (unsigned long long)(WindowBytes() >> 20));
}

namespace {
std::array<bool, MaxChunks> queued{};

void ImportChunk(u64 n) {
    u64 direct_size = 0;
    unsigned char* backing = runtime_memory_backing(&direct_size);
    const u64 size = std::min(WindowBytes(), direct_size - n * WindowBytes());
    vk::Buffer buffer;
    vk::DeviceMemory memory;
    const char* step = "committing its pages";
    if (win_mem_commit(n * WindowBytes(), size) != 0 ||
        !Import(backing + n * WindowBytes(), size, buffer, memory, &step)) {
        {
            std::scoped_lock lk{mutex};
            failed[n] = true;
        }
        static std::atomic<int> reports{0};
        if (reports++ < 4) {
            std::fprintf(stderr, "Guest memory: importing direct memory %#llx+%llu MiB failed at "
                         "%s; it stays copied as before\n",
                         (unsigned long long)(n * WindowBytes()), (unsigned long long)(size >> 20), step);
        }
        return;
    }
    auto* chunk = new Chunk{n * WindowBytes(), size, buffer, memory, 0};
    BbEngine::FreeTrace::Note(BbEngine::FreeTrace::Path::ImportWindow, BbEngine::FreeTrace::Kind::Import,
                              BbStats::frame_number.load(std::memory_order_relaxed), 0, size, n * WindowBytes(),
                              u64(reinterpret_cast<std::uintptr_t>(static_cast<VkDeviceMemory>(memory))), 0);
    {
        std::scoped_lock lk{mutex};
        static std::uint32_t next_index = 0;
        chunk->index = next_index++;
        chunks[n] = chunk;
    }
    const u64 total = chunk_bytes.fetch_add(size) + size;
    constexpr u64 Step = u64(256) << 20;
    if (size < Step && total / Step == (total - size) / Step) return;
    std::printf("Guest memory: direct memory %#llx+%llu MiB imported for the GPU, %llu MiB so far\n",
                (unsigned long long)(n * WindowBytes()), (unsigned long long)(size >> 20),
                (unsigned long long)(total >> 20));
}
}

std::size_t Imported(std::uint64_t* phys, std::uint64_t* size, std::size_t max) {
    std::scoped_lock lk{mutex};
    std::size_t count = 0;
    for (const Chunk* chunk : chunks) {
        if (!chunk || count == max) continue;
        phys[count] = chunk->phys;
        size[count] = chunk->size;
        ++count;
    }
    return count;
}

std::uint64_t ImportWindow() {
    return WindowBytes();
}

const Chunk* Find(std::uint64_t phys) {
    if (!vk_instance) {
        return nullptr;
    }
    const u64 n = phys / WindowBytes();
    if (n >= MaxChunks) {
        return nullptr;
    }
    std::scoped_lock lk{mutex};
    if (chunks[n] || failed[n] || queued[n]) {
        return chunks[n];
    }
    u64 direct_size = 0;
    if (!runtime_memory_backing(&direct_size) || n * WindowBytes() >= direct_size) {
        return nullptr;
    }
    queued[n] = true;
    std::thread([n] { ImportChunk(n); }).detach();
    return nullptr;
}
}
#endif
