// SPDX-License-Identifier: GPL-3.0-or-later
#include <vulkan/vulkan.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <numeric>
#include <random>
#include <vector>
#include "video_core/host_shaders/contact_shadow_comp.h"
#include "video_core/host_shaders/rt_shadow_comp.h"
#include "video_core/host_shaders/rt_shadow_filter_comp.h"
#include "video_core/host_shaders/rt_lab_comp.h"
#include "video_core/host_shaders/rt_reflect_resolve_comp.h"
#include "video_core/host_shaders/rt_reflect_trace_comp.h"
#include "video_core/host_shaders/point_shadow_ray_comp.h"
#include "video_core/host_shaders/rt_unproject_comp.h"
#include "video_core/host_shaders/ssgi_gather_ray_comp.h"
#include "video_core/host_shaders/rt_unproject_bounds_comp.h"
#include "video_core/host_shaders/rt_unproject_batch_comp.h"
#include "../gpu/shadps4/video_core/renderer_vulkan/path_light_rules.h"
#include "../gpu/shadps4/video_core/renderer_vulkan/path_trace_rules.h"
#include "../gpu/shadps4/video_core/renderer_vulkan/rt_lamp_rules.h"
#include "../gpu/shadps4/video_core/renderer_vulkan/rt_reflect_rules.h"
#include "../gpu/shadps4/video_core/renderer_vulkan/rt_scene_rules.h"

namespace {
#define CHECK(call) do { if (VkResult r_ = (call); r_ != VK_SUCCESS) { std::fprintf(stderr, "%s failed: %d\n", #call, int(r_)); std::exit(1); } } while (false)
constexpr unsigned W = 1920, H = 1080, Atlas = 4096;
constexpr VkDeviceSize AsAlign = 256;
constexpr unsigned DirectStepsBit = Vulkan::RtLamps::DirectBit;
constexpr double PathAbMinGain = 0.01;
constexpr double PathShadowMinDifference = 0.005, PathShadowExactTolerance = 0.005;
constexpr unsigned PathShadowFrames = 16, EveryFrameFlag = 4;
constexpr unsigned StillLamps = 6, StillGamePick = 2, StillFrames = 60, StillWarmFrames = 20, StillFollowFrames = 3;
constexpr float StillFlickerStep = 0.25f;
constexpr double StillMaxChange = 0.005, StillMaxFlicker = 0.3;
constexpr unsigned GameLampPick = 1;
constexpr unsigned QualityRounds = 5;
struct QualityRow {
    const char* name;
    bool direct;
    int quality;
};
constexpr std::array<QualityRow, 4> QualityRows{{
    {"ray traced (the game's pick, 2 + 1)", false, Vulkan::PathLight::QualityHigh},
    {"path traced, Fast (LANTERN_RT_PATH_QUALITY=0)", true, Vulkan::PathLight::QualityFast},
    {"path traced, High (LANTERN_RT_PATH_QUALITY=1)", true, Vulkan::PathLight::QualityHigh},
    {"path traced, every lamp (LANTERN_RT_PATH_QUALITY=2)", true, Vulkan::PathLight::QualityEveryLamp}}};
Vulkan::PathLight::LampTrace QualityTrace(std::size_t row) {
    return Vulkan::PathLight::LampTraceFor(QualityRows[row].direct, StillGamePick, true, QualityRows[row].quality);
}
constexpr float PenumbraX = 2.5f, PenumbraFrom = 3.0f, PenumbraTo = 5.0f, PenumbraStep = 0.005f;
constexpr float PenumbraLow = 0.1f, PenumbraHigh = 0.9f;
constexpr unsigned PenumbraFrames = 32;
constexpr double PenumbraMinMetres = 0.08, PenumbraMinRatio = 3.0;

constexpr double BandingLimit = 0.25, MoreRaysNoiseRatio = 0.9;
constexpr int BandingBox = 2, BandingNear = 3, BandingFar = 6;

template <typename Solid>
double Banding(const std::vector<float>& rgba, unsigned w, unsigned h, Solid solid) {
    std::vector<double> luma(std::size_t(w) * h, 0.0), residual(luma.size(), 0.0);
    std::vector<unsigned char> used(luma.size(), 0);
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) {
            const std::size_t i = std::size_t(y) * w + x;
            const float* v = &rgba[i * 4];
            luma[i] = 0.2126 * v[0] + 0.7152 * v[1] + 0.0722 * v[2];
            used[i] = solid(x, y) && std::isfinite(luma[i]);
        }
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) {
            const std::size_t i = std::size_t(y) * w + x;
            if (!used[i]) continue;
            double sum = 0;
            unsigned n = 0;
            for (int dy = -BandingBox; dy <= BandingBox; ++dy)
                for (int dx = -BandingBox; dx <= BandingBox; ++dx) {
                    const int qx = int(x) + dx, qy = int(y) + dy;
                    if (qx < 0 || qy < 0 || qx >= int(w) || qy >= int(h)) continue;
                    const std::size_t j = std::size_t(qy) * w + std::size_t(qx);
                    if (!used[j]) continue;
                    sum += luma[j];
                    ++n;
                }
            residual[i] = luma[i] - sum / double(n);
        }
    double worst = 0;
    for (int oy = -BandingFar; oy <= BandingFar; ++oy)
        for (int ox = 0; ox <= BandingFar; ++ox) {
            if (std::max(std::abs(ox), std::abs(oy)) < BandingNear || (ox == 0 && oy < 0)) continue;
            double cross = 0, a2 = 0, b2 = 0;
            for (unsigned y = 0; y < h; ++y)
                for (unsigned x = 0; x < w; ++x) {
                    const int qx = int(x) + ox, qy = int(y) + oy;
                    if (qx < 0 || qy < 0 || qx >= int(w) || qy >= int(h)) continue;
                    const std::size_t i = std::size_t(y) * w + x, j = std::size_t(qy) * w + std::size_t(qx);
                    if (!used[i] || !used[j]) continue;
                    cross += residual[i] * residual[j];
                    a2 += residual[i] * residual[i];
                    b2 += residual[j] * residual[j];
                }
            if (a2 > 0 && b2 > 0) worst = std::max(worst, std::abs(cross) / std::sqrt(a2 * b2));
        }
    return worst;
}

struct Vec3 { float x, y, z; };
Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 operator*(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 Cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
Vec3 Norm(Vec3 a) { return a * (1.0f / std::sqrt(Dot(a, a))); }

struct Mat4 {
    std::array<float, 16> m{};
    float& at(int r, int c) { return m[r * 4 + c]; }
    float at(int r, int c) const { return m[r * 4 + c]; }
};
Mat4 Identity() { Mat4 r; for (int i = 0; i < 4; ++i) r.at(i, i) = 1; return r; }
Mat4 operator*(const Mat4& a, const Mat4& b) {
    Mat4 r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k) r.at(i, j) += a.at(i, k) * b.at(k, j);
    return r;
}
Mat4 Inverse(const Mat4& a) {
    std::array<double, 32> t{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) t[r * 8 + c] = a.at(r, c);
        t[r * 8 + 4 + r] = 1;
    }
    for (int p = 0; p < 4; ++p) {
        int best = p;
        for (int r = p; r < 4; ++r) if (std::abs(t[r * 8 + p]) > std::abs(t[best * 8 + p])) best = r;
        for (int c = 0; c < 8; ++c) std::swap(t[p * 8 + c], t[best * 8 + c]);
        const double d = 1.0 / t[p * 8 + p];
        for (int c = 0; c < 8; ++c) t[p * 8 + c] *= d;
        for (int r = 0; r < 4; ++r) {
            if (r == p) continue;
            const double f = t[r * 8 + p];
            for (int c = 0; c < 8; ++c) t[r * 8 + c] -= f * t[p * 8 + c];
        }
    }
    Mat4 r;
    for (int i = 0; i < 4; ++i)
        for (int c = 0; c < 4; ++c) r.at(i, c) = float(t[i * 8 + 4 + c]);
    return r;
}
Mat4 LookTo(Vec3 eye, Vec3 forward) {
    const Vec3 z = Norm(forward);
    const Vec3 x = Norm(Cross({0, 1, 0}, z));
    const Vec3 y = Cross(z, x);
    Mat4 r = Identity();
    r.at(0, 0) = x.x; r.at(0, 1) = x.y; r.at(0, 2) = x.z; r.at(0, 3) = -Dot(x, eye);
    r.at(1, 0) = y.x; r.at(1, 1) = y.y; r.at(1, 2) = y.z; r.at(1, 3) = -Dot(y, eye);
    r.at(2, 0) = z.x; r.at(2, 1) = z.y; r.at(2, 2) = z.z; r.at(2, 3) = -Dot(z, eye);
    return r;
}

struct Mesh {
    std::vector<Vec3> vertices;
    std::vector<std::uint32_t> indices;
    Vec3 position{};
    bool skinned = false;
    Vec3 scale{1, 1, 1};
};

void AddGrid(Mesh& mesh, Vec3 origin, Vec3 du, Vec3 dv, unsigned n) {
    const auto base = std::uint32_t(mesh.vertices.size());
    for (unsigned j = 0; j <= n; ++j)
        for (unsigned i = 0; i <= n; ++i)
            mesh.vertices.push_back(origin + du * (float(i) / n) + dv * (float(j) / n));
    for (unsigned j = 0; j < n; ++j)
        for (unsigned i = 0; i < n; ++i) {
            const std::uint32_t a = base + j * (n + 1) + i, b = a + 1, c = a + n + 1, d = c + 1;
            mesh.indices.insert(mesh.indices.end(), {a, b, c, b, d, c});
        }
}

Mesh Box(Vec3 size, unsigned triangles) {
    Mesh mesh;
    const auto n = std::max(1u, unsigned(std::sqrt(float(triangles) / 12.0f)));
    const Vec3 x{size.x, 0, 0}, y{0, size.y, 0}, z{0, 0, size.z}, o{-size.x / 2, 0, -size.z / 2};
    AddGrid(mesh, o, x, y, n);
    AddGrid(mesh, o + z, y, x, n);
    AddGrid(mesh, o, y, z, n);
    AddGrid(mesh, o + x, z, y, n);
    AddGrid(mesh, o, z, x, n);
    AddGrid(mesh, o + y, x, z, n);
    return mesh;
}

Mesh Capsule(float height, float radius, unsigned triangles) {
    Mesh mesh;
    const auto n = std::max(4u, unsigned(std::sqrt(float(triangles) / 2.0f)));
    for (unsigned j = 0; j <= n; ++j) {
        const float v = float(j) / n, a = v * 3.14159265f;
        for (unsigned i = 0; i <= n; ++i) {
            const float u = float(i) / n * 6.2831853f;
            const float r = radius * std::sin(a);
            mesh.vertices.push_back({r * std::cos(u), height * (0.5f + 0.5f * std::cos(a)), r * std::sin(u)});
        }
    }
    for (unsigned j = 0; j < n; ++j)
        for (unsigned i = 0; i < n; ++i) {
            const std::uint32_t a = j * (n + 1) + i, b = a + 1, c = a + n + 1, d = c + 1;
            mesh.indices.insert(mesh.indices.end(), {a, c, b, b, c, d});
        }
    return mesh;
}

std::vector<Mesh> MakeScene(unsigned total_triangles, unsigned draws) {
    std::mt19937 rng(7);
    const auto range = [&](float lo, float hi) { return std::uniform_real_distribution<float>(lo, hi)(rng); };
    std::vector<Mesh> scene;
    const unsigned character_triangles = 30000, characters = 6;
    const unsigned static_triangles = total_triangles - std::min(total_triangles, characters * character_triangles);
    const unsigned per_draw = std::max(12u, static_triangles / draws);
    Mesh ground = Box({400, 1, 400}, per_draw);
    ground.position = {0, -1, 60};
    scene.push_back(std::move(ground));
    for (unsigned i = 1; i < draws; ++i) {
        const unsigned kind = i % 10;
        if (kind < 4) {
            Mesh m = Box({range(4, 14), range(6, 30), range(4, 14)}, per_draw);
            const float side = i % 2 ? 1.0f : -1.0f;
            m.position = {side * range(11, 40), 0, range(-20, 220)};
            scene.push_back(std::move(m));
        } else if (kind < 7) {
            Mesh m = Box({0.08f, range(1, 4), 0.08f}, per_draw);
            m.position = {range(-9, 9), 0, range(2, 60)};
            scene.push_back(std::move(m));
        } else if (kind < 8) {
            Mesh m = Box({range(0.8f, 2.5f), range(0.5f, 2.0f), range(0.8f, 2.5f)}, per_draw);
            m.position = {range(-9, 9), 0, range(3, 90)};
            scene.push_back(std::move(m));
        } else if (kind < 9) {
            Mesh m = Box({range(3, 8), 0.2f, range(1, 3)}, per_draw);
            m.position = {range(-10, 10), range(2.5f, 6), range(3, 90)};
            scene.push_back(std::move(m));
        } else {
            Mesh m = Box({0.05f, 0.05f, range(2, 8)}, per_draw);
            m.position = {range(-9, 9), range(0.5f, 3), range(2, 60)};
            scene.push_back(std::move(m));
        }
    }
    for (unsigned i = 0; i < characters; ++i) {
        Mesh m = Capsule(1.8f, 0.3f, character_triangles);
        m.position = {range(-5, 5), 0, 4.0f + 4.0f * float(i)};
        m.skinned = true;
        scene.push_back(std::move(m));
    }
    return scene;
}

struct Buffer {
    VkBuffer buffer{};
    VkDeviceMemory memory{};
    void* data{};
    VkDeviceAddress address{};
    VkDeviceSize size{};
};
struct Image {
    VkImage image{};
    VkDeviceMemory memory{};
    VkImageView view{};
};
struct Pipeline {
    VkDescriptorSetLayout set{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{};
};

struct Vk {
    VkInstance instance{};
    VkPhysicalDevice gpu{};
    VkDevice device{};
    VkQueue queue{};
    VkPhysicalDeviceMemoryProperties memory{};
    VkCommandPool pool{};
    VkCommandBuffer cmd{};
    VkQueryPool stamps{};
    VkQueryPool compact_query{};
    VkSampler sampler{};
    float period = 0;
    std::uint64_t mask = ~std::uint64_t{0};
    PFN_vkCmdPushDescriptorSetKHR push{};
    PFN_vkCreateAccelerationStructureKHR create_as{};
    PFN_vkGetAccelerationStructureBuildSizesKHR sizes{};
    PFN_vkCmdBuildAccelerationStructuresKHR build{};
    PFN_vkGetAccelerationStructureDeviceAddressKHR as_address{};
    PFN_vkCmdWriteAccelerationStructuresPropertiesKHR write_props{};
    PFN_vkDestroyAccelerationStructureKHR destroy_as{};
    char name[256]{};

    unsigned Memory(unsigned bits, VkMemoryPropertyFlags flags, VkMemoryPropertyFlags without = 0) {
        for (unsigned i = 0; i < memory.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & flags) == flags &&
                (memory.memoryTypes[i].propertyFlags & without) == 0) return i;
        std::fprintf(stderr, "no memory type\n");
        std::exit(1);
    }
    Buffer MakeBuffer(VkDeviceSize bytes, VkBufferUsageFlags usage, bool host, bool system = false) {
        Buffer b;
        b.size = bytes;
        VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
            .usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
        CHECK(vkCreateBuffer(device, &info, nullptr, &b.buffer));
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(device, b.buffer, &req);
        VkMemoryAllocateFlagsInfo flags{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
            .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
        VkMemoryAllocateInfo alloc{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &flags,
            .allocationSize = req.size, .memoryTypeIndex = Memory(req.memoryTypeBits,
                host || system ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                               : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                system ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT : 0)};
        CHECK(vkAllocateMemory(device, &alloc, nullptr, &b.memory));
        CHECK(vkBindBufferMemory(device, b.buffer, b.memory, 0));
        if (host || system) CHECK(vkMapMemory(device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.data));
        VkBufferDeviceAddressInfo address{.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = b.buffer};
        b.address = vkGetBufferDeviceAddress(device, &address);
        return b;
    }
    void Free(Buffer& b) {
        if (!b.buffer) return;
        if (b.data) vkUnmapMemory(device, b.memory);
        vkDestroyBuffer(device, b.buffer, nullptr);
        vkFreeMemory(device, b.memory, nullptr);
        b = {};
    }
    Image MakeImage(unsigned w, unsigned h, VkFormat format) {
        Image i;
        VkImageCreateInfo info{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D, .format = format, .extent = {w, h, 1},
            .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT |
                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        CHECK(vkCreateImage(device, &info, nullptr, &i.image));
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(device, i.image, &req);
        VkMemoryAllocateInfo alloc{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = req.size, .memoryTypeIndex = Memory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
        CHECK(vkAllocateMemory(device, &alloc, nullptr, &i.memory));
        CHECK(vkBindImageMemory(device, i.image, i.memory, 0));
        VkImageViewCreateInfo view{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = i.image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        CHECK(vkCreateImageView(device, &view, nullptr, &i.view));
        return i;
    }
    Pipeline MakePipeline(std::initializer_list<VkDescriptorType> types, unsigned push_bytes,
                          const std::uint32_t* code, std::size_t code_bytes, VkPipelineCreateFlags create_flags = 0,
                          const VkSpecializationInfo* specialization = nullptr) {
        Pipeline p;
        std::vector<VkDescriptorSetLayoutBinding> bindings;
        for (const auto type : types)
            bindings.push_back({unsigned(bindings.size()), type, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        VkDescriptorSetLayoutCreateInfo si{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
            .bindingCount = unsigned(bindings.size()), .pBindings = bindings.data()};
        CHECK(vkCreateDescriptorSetLayout(device, &si, nullptr, &p.set));
        VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, push_bytes};
        VkPipelineLayoutCreateInfo li{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 1, .pSetLayouts = &p.set, .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
        CHECK(vkCreatePipelineLayout(device, &li, nullptr, &p.layout));
        VkShaderModule module;
        VkShaderModuleCreateInfo mi{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = code_bytes, .pCode = code};
        CHECK(vkCreateShaderModule(device, &mi, nullptr, &module));
        VkComputePipelineCreateInfo pc{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .flags = create_flags, .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main",
                .pSpecializationInfo = specialization}, .layout = p.layout};
        CHECK(vkCreateComputePipelines(device, {}, 1, &pc, nullptr, &p.pipeline));
        vkDestroyShaderModule(device, module, nullptr);
        return p;
    }
    Vk() {
        VkApplicationInfo app{.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pApplicationName = "rt-shadow-test", .apiVersion = VK_API_VERSION_1_3};
        VkInstanceCreateInfo ci{.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
        CHECK(vkCreateInstance(&ci, nullptr, &instance));
        unsigned count = 0;
        CHECK(vkEnumeratePhysicalDevices(instance, &count, nullptr));
        std::vector<VkPhysicalDevice> devices(count);
        CHECK(vkEnumeratePhysicalDevices(instance, &count, devices.data()));
        gpu = devices.at(0);
        for (const auto candidate : devices) {
            VkPhysicalDeviceProperties p;
            vkGetPhysicalDeviceProperties(candidate, &p);
            if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) { gpu = candidate; break; }
        }
        vkGetPhysicalDeviceMemoryProperties(gpu, &memory);
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(gpu, &properties);
        std::strncpy(name, properties.deviceName, sizeof(name) - 1);
        period = properties.limits.timestampPeriod;
        unsigned family_count = 0, family = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(gpu, &family_count, nullptr);
        std::vector<VkQueueFamilyProperties> families(family_count);
        vkGetPhysicalDeviceQueueFamilyProperties(gpu, &family_count, families.data());
        while (family < family_count && !(families[family].queueFlags & VK_QUEUE_COMPUTE_BIT)) ++family;
        if (families[family].timestampValidBits < 64) mask = (std::uint64_t{1} << families[family].timestampValidBits) - 1;
        const float priority = 1;
        VkDeviceQueueCreateInfo qi{.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
        const std::array<const char*, 4> extensions{
            VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
            VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME, VK_KHR_RAY_QUERY_EXTENSION_NAME};
        VkPhysicalDeviceRayQueryFeaturesKHR rq{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR, .rayQuery = VK_TRUE};
        VkPhysicalDeviceAccelerationStructureFeaturesKHR as{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR,
            .pNext = &rq, .accelerationStructure = VK_TRUE};
        VkPhysicalDeviceVulkan12Features v12{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
            .pNext = &as, .scalarBlockLayout = VK_TRUE, .bufferDeviceAddress = VK_TRUE};
        VkPhysicalDeviceFeatures2 f2{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &v12};
        f2.features.shaderStorageImageExtendedFormats = VK_TRUE;
        VkDeviceCreateInfo di{.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f2,
            .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi,
            .enabledExtensionCount = unsigned(extensions.size()), .ppEnabledExtensionNames = extensions.data()};
        CHECK(vkCreateDevice(gpu, &di, nullptr, &device));
        vkGetDeviceQueue(device, family, 0, &queue);
#define LOAD(field, type, fn) field = reinterpret_cast<type>(vkGetDeviceProcAddr(device, fn))
        LOAD(push, PFN_vkCmdPushDescriptorSetKHR, "vkCmdPushDescriptorSetKHR");
        LOAD(create_as, PFN_vkCreateAccelerationStructureKHR, "vkCreateAccelerationStructureKHR");
        LOAD(sizes, PFN_vkGetAccelerationStructureBuildSizesKHR, "vkGetAccelerationStructureBuildSizesKHR");
        LOAD(build, PFN_vkCmdBuildAccelerationStructuresKHR, "vkCmdBuildAccelerationStructuresKHR");
        LOAD(as_address, PFN_vkGetAccelerationStructureDeviceAddressKHR, "vkGetAccelerationStructureDeviceAddressKHR");
        LOAD(write_props, PFN_vkCmdWriteAccelerationStructuresPropertiesKHR, "vkCmdWriteAccelerationStructuresPropertiesKHR");
        LOAD(destroy_as, PFN_vkDestroyAccelerationStructureKHR, "vkDestroyAccelerationStructureKHR");
#undef LOAD
        VkCommandPoolCreateInfo pi{.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family};
        CHECK(vkCreateCommandPool(device, &pi, nullptr, &pool));
        VkCommandBufferAllocateInfo ai{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        CHECK(vkAllocateCommandBuffers(device, &ai, &cmd));
        VkQueryPoolCreateInfo query{.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
        CHECK(vkCreateQueryPool(device, &query, nullptr, &stamps));
        VkSamplerCreateInfo sm{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
            .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
        CHECK(vkCreateSampler(device, &sm, nullptr, &sampler));
    }
    void Begin() {
        CHECK(vkResetCommandBuffer(cmd, 0));
        VkCommandBufferBeginInfo begin{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        CHECK(vkBeginCommandBuffer(cmd, &begin));
        vkCmdResetQueryPool(cmd, stamps, 0, 2);
    }
    void Stamp(unsigned i) { vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, stamps, i); }
    void Barrier() {
        VkMemoryBarrier b{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0, nullptr, 0, nullptr);
    }
    void ToGeneral(VkImage image) {
        VkImageMemoryBarrier b{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    }
    double End() {
        CHECK(vkEndCommandBuffer(cmd));
        VkSubmitInfo submit{.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
        CHECK(vkQueueSubmit(queue, 1, &submit, {}));
        CHECK(vkQueueWaitIdle(queue));
        std::array<std::uint64_t, 2> t{};
        const VkResult r = vkGetQueryPoolResults(device, stamps, 0, 2, sizeof t, t.data(), sizeof(std::uint64_t),
                                                 VK_QUERY_RESULT_64_BIT);
        return r == VK_SUCCESS ? double((t[1] - t[0]) & mask) * period / 1e6 : 0.0;
    }
};

struct Blas {
    VkAccelerationStructureKHR handle{};
    VkDeviceAddress address{};
    VkDeviceSize offset{}, bytes{}, scratch{}, update_scratch{};
    unsigned triangles{}, vertices{};
    VkDeviceSize vertex_offset{}, index_offset{};
};

struct Scene {
    Vk& vk;
    std::vector<Mesh> meshes;
    Buffer geometry{}, staging{}, storage{}, scratch{};
    std::vector<Blas> blas;
    VkDeviceSize total_bytes = 0, total_scratch = 0;
    unsigned triangles = 0;
    bool system = false;

    VkAccelerationStructureGeometryKHR Geometry(const Blas& b) const {
        VkAccelerationStructureGeometryKHR g{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
            .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR, .flags = VK_GEOMETRY_OPAQUE_BIT_KHR};
        g.geometry.triangles = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
            .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT, .vertexStride = sizeof(Vec3),
            .maxVertex = b.vertices - 1, .indexType = VK_INDEX_TYPE_UINT32};
        g.geometry.triangles.vertexData.deviceAddress = geometry.address + b.vertex_offset;
        g.geometry.triangles.indexData.deviceAddress = geometry.address + b.index_offset;
        return g;
    }
    void Create(VkBuildAccelerationStructureFlagsKHR flags) {
        const VkDeviceSize alignment = 16;
        VkDeviceSize bytes = 0;
        blas.resize(meshes.size());
        for (std::size_t i = 0; i < meshes.size(); ++i) {
            blas[i].vertex_offset = bytes;
            bytes += (meshes[i].vertices.size() * sizeof(Vec3) + alignment - 1) & ~(alignment - 1);
            blas[i].index_offset = bytes;
            bytes += (meshes[i].indices.size() * 4 + alignment - 1) & ~(alignment - 1);
            blas[i].vertices = unsigned(meshes[i].vertices.size());
            blas[i].triangles = unsigned(meshes[i].indices.size() / 3);
            triangles += blas[i].triangles;
        }
        staging = vk.MakeBuffer(bytes, 0, true);
        for (std::size_t i = 0; i < meshes.size(); ++i) {
            std::memcpy(static_cast<char*>(staging.data) + blas[i].vertex_offset, meshes[i].vertices.data(), meshes[i].vertices.size() * sizeof(Vec3));
            std::memcpy(static_cast<char*>(staging.data) + blas[i].index_offset, meshes[i].indices.data(), meshes[i].indices.size() * 4);
        }
        geometry = vk.MakeBuffer(bytes, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, false);
        vk.Begin();
        VkBufferCopy copy{0, 0, bytes};
        vkCmdCopyBuffer(vk.cmd, staging.buffer, geometry.buffer, 1, &copy);
        vk.Barrier();
        vk.Stamp(0); vk.Stamp(1);
        vk.End();
        Sizes(flags);
    }
    void Sizes(VkBuildAccelerationStructureFlagsKHR flags) {
        total_bytes = total_scratch = 0;
        for (auto& b : blas) {
            const auto g = Geometry(b);
            VkAccelerationStructureBuildGeometryInfoKHR info{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
                .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, .flags = flags,
                .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .geometryCount = 1, .pGeometries = &g};
            VkAccelerationStructureBuildSizesInfoKHR s{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
            vk.sizes(vk.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, &b.triangles, &s);
            b.offset = total_bytes;
            b.bytes = s.accelerationStructureSize;
            b.scratch = s.buildScratchSize;
            b.update_scratch = s.updateScratchSize;
            total_bytes += (s.accelerationStructureSize + AsAlign - 1) & ~(AsAlign - 1);
            total_scratch += (std::max(s.buildScratchSize, s.updateScratchSize) + AsAlign - 1) & ~(AsAlign - 1);
        }
    }
    void Allocate() {
        for (auto& b : blas) if (b.handle) { vk.destroy_as(vk.device, b.handle, nullptr); b.handle = {}; }
        vk.Free(storage);
        vk.Free(scratch);
        storage = vk.MakeBuffer(total_bytes, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, false, system);
        scratch = vk.MakeBuffer(total_scratch, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, system);
        for (auto& b : blas) {
            VkAccelerationStructureCreateInfoKHR ci{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
                .buffer = storage.buffer, .offset = b.offset, .size = b.bytes,
                .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR};
            CHECK(vk.create_as(vk.device, &ci, nullptr, &b.handle));
            VkAccelerationStructureDeviceAddressInfoKHR ai{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, .accelerationStructure = b.handle};
            b.address = vk.as_address(vk.device, &ai);
        }
    }
    double BuildAll(VkBuildAccelerationStructureFlagsKHR flags) {
        std::vector<VkAccelerationStructureGeometryKHR> geometries;
        geometries.reserve(blas.size());
        std::vector<VkAccelerationStructureBuildGeometryInfoKHR> infos;
        std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges;
        std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> pointers;
        VkDeviceSize at = 0;
        for (auto& b : blas) {
            geometries.push_back(Geometry(b));
            VkAccelerationStructureBuildGeometryInfoKHR info{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
                .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, .flags = flags,
                .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .dstAccelerationStructure = b.handle,
                .geometryCount = 1, .pGeometries = &geometries.back()};
            info.scratchData.deviceAddress = scratch.address + at;
            at += (std::max(b.scratch, b.update_scratch) + AsAlign - 1) & ~(AsAlign - 1);
            infos.push_back(info);
            ranges.push_back({b.triangles, 0, 0, 0});
        }
        for (auto& r : ranges) pointers.push_back(&r);
        vk.Begin();
        vk.Stamp(0);
        vk.build(vk.cmd, unsigned(infos.size()), infos.data(), pointers.data());
        vk.Stamp(1);
        vk.Barrier();
        return vk.End();
    }
    double Refit(VkBuildAccelerationStructureFlagsKHR flags, bool update, int percent = -1) {
        std::vector<VkAccelerationStructureGeometryKHR> geometries;
        geometries.reserve(blas.size());
        std::vector<VkAccelerationStructureBuildGeometryInfoKHR> infos;
        std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges;
        std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> pointers;
        VkDeviceSize at = 0;
        ranges.reserve(blas.size());
        for (std::size_t i = 0; i < blas.size(); ++i) {
            auto& b = blas[i];
            const VkDeviceSize scratch_at = at;
            at += (std::max(b.scratch, b.update_scratch) + AsAlign - 1) & ~(AsAlign - 1);
            if (percent < 0 ? !meshes[i].skinned : i * 100 >= blas.size() * std::size_t(percent)) continue;
            geometries.push_back(Geometry(b));
            VkAccelerationStructureBuildGeometryInfoKHR info{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
                .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, .flags = flags,
                .mode = update ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
                .srcAccelerationStructure = update ? b.handle : VK_NULL_HANDLE, .dstAccelerationStructure = b.handle,
                .geometryCount = 1, .pGeometries = &geometries.back()};
            info.scratchData.deviceAddress = scratch.address + scratch_at;
            infos.push_back(info);
            ranges.push_back({b.triangles, 0, 0, 0});
            pointers.push_back(&ranges.back());
        }
        vk.Begin();
        vk.Stamp(0);
        vk.build(vk.cmd, unsigned(infos.size()), infos.data(), pointers.data());
        vk.Stamp(1);
        vk.Barrier();
        return vk.End();
    }
};

struct Tlas {
    VkAccelerationStructureKHR handle{};
    Buffer instances{}, storage{}, scratch{};
    unsigned count = 0;
};

double Median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

void WriteTlasInstances(Tlas& t, const Scene& scene, const Mat4& view) {
    auto* out = static_cast<VkAccelerationStructureInstanceKHR*>(t.instances.data);
    for (std::size_t i = 0; i < scene.blas.size(); ++i) {
        Mat4 model = Identity();
        model.at(0, 3) = scene.meshes[i].position.x;
        model.at(1, 3) = scene.meshes[i].position.y;
        model.at(2, 3) = scene.meshes[i].position.z;
        const Mat4 m = view * model;
        VkAccelerationStructureInstanceKHR inst{};
        std::memcpy(inst.transform.matrix, m.m.data(), 12 * sizeof(float));
        inst.mask = 0xff;
        inst.accelerationStructureReference = scene.blas[i].address;
        out[i] = inst;
    }
}

double BuildTlas(Vk& vk, Tlas& t, const Scene& scene, const Mat4& view, bool time_upload) {
    if (time_upload || !t.handle) WriteTlasInstances(t, scene, view);
    VkAccelerationStructureGeometryKHR g{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
        .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR, .flags = VK_GEOMETRY_OPAQUE_BIT_KHR};
    g.geometry.instances = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
    g.geometry.instances.data.deviceAddress = t.instances.address;
    VkAccelerationStructureBuildGeometryInfoKHR info{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR,
        .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .dstAccelerationStructure = t.handle,
        .geometryCount = 1, .pGeometries = &g};
    info.scratchData.deviceAddress = t.scratch.address;
    VkAccelerationStructureBuildRangeInfoKHR range{t.count, 0, 0, 0};
    const VkAccelerationStructureBuildRangeInfoKHR* pointer = &range;
    vk.Begin();
    vk.Stamp(0);
    vk.build(vk.cmd, 1, &info, &pointer);
    vk.Stamp(1);
    vk.Barrier();
    return vk.End();
}

Tlas CreateTlas(Vk& vk, const Scene& scene) {
    Tlas t;
    t.count = unsigned(scene.blas.size());
    t.instances = vk.MakeBuffer(t.count * sizeof(VkAccelerationStructureInstanceKHR),
                                VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, true);
    VkAccelerationStructureGeometryKHR g{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
        .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR, .flags = VK_GEOMETRY_OPAQUE_BIT_KHR};
    g.geometry.instances = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
    VkAccelerationStructureBuildGeometryInfoKHR info{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR,
        .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .geometryCount = 1, .pGeometries = &g};
    VkAccelerationStructureBuildSizesInfoKHR s{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vk.sizes(vk.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, &t.count, &s);
    t.storage = vk.MakeBuffer(s.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, false);
    t.scratch = vk.MakeBuffer(s.buildScratchSize + AsAlign, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
    VkAccelerationStructureCreateInfoKHR ci{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
        .buffer = t.storage.buffer, .size = s.accelerationStructureSize, .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR};
    CHECK(vk.create_as(vk.device, &ci, nullptr, &t.handle));
    return t;
}

struct Views {
    Mat4 view, proj, inv_proj;
    std::array<Mat4, 4> cascade, cascade_inverse;
    std::array<float, 3> splits{};
};

Views MakeViews(Vec3 eye, Vec3 forward, Vec3 sun) {
    Views v;
    v.view = LookTo(eye, forward);
    const float fy = 1.0f / std::tan(0.5f * 0.87f), fx = fy * H / W, near = 0.1f, far = 3000.0f;
    v.proj.at(0, 0) = fx; v.proj.at(1, 1) = fy;
    v.proj.at(2, 2) = far / (far - near); v.proj.at(2, 3) = -near * far / (far - near);
    v.proj.at(3, 2) = 1;
    v.inv_proj = Inverse(v.proj);
    v.splits = {8, 25, 80};
    const std::array<float, 4> half{8, 22, 60, 170};
    const std::array<float, 4> centers{4, 16, 50, 150};
    const Mat4 inv_view = Inverse(v.view);
    for (int c = 0; c < 4; ++c) {
        const Vec3 center = eye + Norm(forward) * centers[c];
        const Mat4 light = LookTo(center + sun * 300.0f, sun * -1.0f);
        Mat4 ortho = Identity();
        ortho.at(0, 0) = 1.0f / half[c]; ortho.at(1, 1) = 1.0f / half[c];
        ortho.at(2, 2) = 1.0f / 800.0f;
        Mat4 tile = Identity();
        tile.at(0, 0) = 0.25f; tile.at(0, 3) = 0.25f + 0.5f * float(c & 1);
        tile.at(1, 1) = 0.25f; tile.at(1, 3) = 0.25f + 0.5f * float(c >> 1);
        const Mat4 view_to_atlas = tile * ortho * light * inv_view;
        v.cascade_inverse[c] = Inverse(view_to_atlas);
        v.cascade[c] = view_to_atlas * v.inv_proj;
    }
    return v;
}

struct Metric { double mean{}, off10{}, off25{}, signed_bias{}; };
Metric Compare(const std::vector<float>& reference, const std::vector<float>& value, const std::vector<float>& depth) {
    Metric m;
    std::size_t counted = 0;
    for (std::size_t i = 0; i < reference.size(); ++i) {
        if (!(depth[i] < 1.0f)) continue;
        const double d = double(value[i]) - reference[i];
        m.mean += std::abs(d);
        m.signed_bias += d;
        m.off10 += std::abs(d) > 0.1;
        m.off25 += std::abs(d) > 0.25;
        ++counted;
    }
    counted = std::max<std::size_t>(counted, 1);
    m.mean /= counted; m.signed_bias /= counted;
    m.off10 *= 100.0 / counted; m.off25 *= 100.0 / counted;
    return m;
}

void WritePgm(const char* path, const std::vector<float>& image) {
    std::ofstream out(path, std::ios::binary);
    out << "P5\n" << W << ' ' << H << "\n255\n";
    std::vector<unsigned char> bytes(image.size());
    for (std::size_t i = 0; i < image.size(); ++i) bytes[i] = (unsigned char)(std::clamp(image[i], 0.0f, 1.0f) * 255.0f + 0.5f);
    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

struct PcssPush {
    unsigned offsets = 0, frame = 0;
    float width = W, height = H, length = 0.6f, thickness = 0.35f, strength = 0.75f, flip = 1;
    unsigned debug = 0, contact = 0, pcss = 1;
    float light = 0.02f, maximum = 0.3f, minimum = 0.0f, bias = 0.04f;
    unsigned filter = 1;
    float blend = 0.1f;
};
static_assert(sizeof(PcssPush) == 68);
struct RtPush {
    unsigned offsets = 0, frame = 0;
    float width = W, height = H;
    unsigned rays = 1;
    float light = 0.02f, bias = 0.01f, distance = 500.0f;
};
static_assert(sizeof(RtPush) == 32);
struct FilterPush {
    unsigned offsets = 0;
    int radius = 2;
    float width = W, height = H;
    unsigned keep_map = 0;
};
struct LabPush {
    Mat4 to_view;
    float width, height, min_x, min_y, max_x, max_y;
    unsigned perspective;
};

struct Lab {
    Vk& vk;
    Pipeline lab, rt, filter, pcss;
    Buffer cb, ub, readback;
    Image depth, atlas, raw, shadow;
    bool laid_out = false;

    explicit Lab(Vk& v) : vk(v) {
        using enum VkDescriptorType;
        lab = vk.MakePipeline({VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR}, sizeof(LabPush), RT_LAB_COMP, sizeof(RT_LAB_COMP));
        rt = vk.MakePipeline({VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR}, sizeof(RtPush), RT_SHADOW_COMP, sizeof(RT_SHADOW_COMP));
        filter = vk.MakePipeline({VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, sizeof(FilterPush), RT_SHADOW_FILTER_COMP, sizeof(RT_SHADOW_FILTER_COMP));
        pcss = vk.MakePipeline({VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, sizeof(PcssPush), CONTACT_SHADOW_COMP, sizeof(CONTACT_SHADOW_COMP));
        cb = vk.MakeBuffer(4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
        ub = vk.MakeBuffer(4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
        readback = vk.MakeBuffer(W * H * 4, 0, true);
        depth = vk.MakeImage(W, H, VK_FORMAT_R32_SFLOAT);
        atlas = vk.MakeImage(Atlas, Atlas, VK_FORMAT_R32_SFLOAT);
        raw = vk.MakeImage(W, H, VK_FORMAT_R8_UNORM);
        shadow = vk.MakeImage(W, H, VK_FORMAT_R8G8B8A8_UNORM);
        auto* u = static_cast<float*>(ub.data);
        u[72] = 2000; u[73] = 1;
    }
    void LayOut() {
        if (laid_out) return;
        laid_out = true;
        for (auto image : {depth.image, atlas.image, raw.image, shadow.image}) vk.ToGeneral(image);
    }
    void SetCamera(const Views& v) {
        auto* c = static_cast<float*>(cb.data);
        for (int r = 0; r < 4; ++r)
            for (int k = 0; k < 4; ++k) {
                c[r * 4 + k] = v.inv_proj.at(r, k);
                for (int cascade = 0; cascade < 4; ++cascade)
                    c[16 + 16 * cascade + r * 4 + k] = v.cascade[cascade].at(r, k);
            }
        c[80] = v.splits[0]; c[81] = v.splits[1]; c[82] = v.splits[2];
    }
    void Lab1(VkAccelerationStructureKHR tlas, Image& target, const Mat4& to_view, float w, float h, std::array<float, 4> region, bool perspective) {
        VkDescriptorImageInfo image{{}, target.view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSetAccelerationStructureKHR as{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
            .accelerationStructureCount = 1, .pAccelerationStructures = &tlas};
        const std::array<VkWriteDescriptorSet, 2> writes{{
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &image},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .pNext = &as, .dstBinding = 1, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR}}};
        LabPush push{to_view, w, h, region[0], region[1], region[2], region[3], perspective ? 1u : 0u};
        vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, lab.pipeline);
        vk.push(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, lab.layout, 0, 2, writes.data());
        vkCmdPushConstants(vk.cmd, lab.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
        vkCmdDispatch(vk.cmd, (unsigned(w) + 7) / 8, (unsigned(h) + 7) / 8, 1);
        vk.Barrier();
    }
    void Prepare(VkAccelerationStructureKHR tlas, const Views& v) {
        SetCamera(v);
        vk.Begin();
        LayOut();
        vk.Barrier();
        Lab1(tlas, depth, v.inv_proj, W, H, {0, 0, 1, 1}, true);
        for (int c = 0; c < 4; ++c) {
            const float x = 0.5f * float(c & 1), y = 0.5f * float(c >> 1);
            Lab1(tlas, atlas, v.cascade_inverse[c], Atlas, Atlas, {x, y, x + 0.5f, y + 0.5f}, false);
        }
        vk.Stamp(0); vk.Stamp(1);
        vk.End();
    }
    void Rt(VkAccelerationStructureKHR tlas, RtPush p) {
        VkDescriptorBufferInfo c{cb.buffer, 0, 4096};
        VkDescriptorImageInfo d{vk.sampler, depth.view, VK_IMAGE_LAYOUT_GENERAL}, r{{}, raw.view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSetAccelerationStructureKHR as{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
            .accelerationStructureCount = 1, .pAccelerationStructures = &tlas};
        const std::array<VkWriteDescriptorSet, 4> writes{{
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &c},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &d},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &r},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .pNext = &as, .dstBinding = 3, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR}}};
        vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, rt.pipeline);
        vk.push(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, rt.layout, 0, 4, writes.data());
        vkCmdPushConstants(vk.cmd, rt.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
        vkCmdDispatch(vk.cmd, (W + 7) / 8, (H + 7) / 8, 1);
    }
    void Filter(int radius) {
        VkDescriptorBufferInfo c{cb.buffer, 0, 4096}, u{ub.buffer, 0, 4096};
        VkDescriptorImageInfo d{vk.sampler, depth.view, VK_IMAGE_LAYOUT_GENERAL}, r{vk.sampler, raw.view, VK_IMAGE_LAYOUT_GENERAL}, s{{}, shadow.view, VK_IMAGE_LAYOUT_GENERAL};
        const std::array<VkWriteDescriptorSet, 5> writes{{
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &c},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &d},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &r},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 3, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &s},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 4, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &u}}};
        FilterPush p;
        p.radius = radius;
        vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, filter.pipeline);
        vk.push(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, filter.layout, 0, 5, writes.data());
        vkCmdPushConstants(vk.cmd, filter.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
        vkCmdDispatch(vk.cmd, (W + 7) / 8, (H + 7) / 8, 1);
    }
    void Pcss(PcssPush p) {
        VkDescriptorBufferInfo c{cb.buffer, 0, 4096}, u{ub.buffer, 0, 4096};
        VkDescriptorImageInfo d{vk.sampler, depth.view, VK_IMAGE_LAYOUT_GENERAL}, m{vk.sampler, atlas.view, VK_IMAGE_LAYOUT_GENERAL}, s{{}, shadow.view, VK_IMAGE_LAYOUT_GENERAL};
        const std::array<VkWriteDescriptorSet, 5> writes{{
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &c},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &d},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &s},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 3, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &m},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 4, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &u}}};
        vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pcss.pipeline);
        vk.push(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pcss.layout, 0, 5, writes.data());
        vkCmdPushConstants(vk.cmd, pcss.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
        vkCmdDispatch(vk.cmd, (W + 7) / 8, (H + 7) / 8, 1);
    }
    std::vector<float> Read(Image& image, VkFormat format) {
        vk.Begin();
        vk.Barrier();
        VkBufferImageCopy copy{.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {W, H, 1}};
        vkCmdCopyImageToBuffer(vk.cmd, image.image, VK_IMAGE_LAYOUT_GENERAL, readback.buffer, 1, &copy);
        vk.Barrier();
        vk.Stamp(0); vk.Stamp(1);
        vk.End();
        std::vector<float> out(W * H);
        const auto* bytes = static_cast<const unsigned char*>(readback.data);
        for (std::size_t i = 0; i < out.size(); ++i) {
            if (format == VK_FORMAT_R32_SFLOAT) std::memcpy(&out[i], bytes + i * 4, 4);
            else if (format == VK_FORMAT_R8_UNORM) out[i] = bytes[i] / 255.0f;
            else out[i] = bytes[i * 4 + 3] / 255.0f;
        }
        return out;
    }
    void ClearShadow() {
        VkClearColorValue color{};
        color.float32[0] = color.float32[1] = color.float32[2] = color.float32[3] = 1;
        VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(vk.cmd, shadow.image, VK_IMAGE_LAYOUT_GENERAL, &color, 1, &range);
        vk.Barrier();
    }
};
using ReflectPush = Vulkan::RtReflect::Push;

float HalfToFloat(std::uint16_t h) {
    const unsigned sign = (h >> 15) & 1, exponent = (h >> 10) & 31, mantissa = h & 1023;
    float v;
    if (exponent == 0) v = std::ldexp(float(mantissa), -24);
    else if (exponent == 31) v = mantissa ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity();
    else v = std::ldexp(float(mantissa | 1024), int(exponent) - 25);
    return sign ? -v : v;
}

std::uint32_t PackUnorm(float r, float g, float b, float a) {
    const auto q = [](float v) { return std::uint32_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
    return q(r) | (q(g) << 8) | (q(b) << 16) | (q(a) << 24);
}

int ReflectBench(Vk& vk, Lab& lab, unsigned total) {
    constexpr unsigned RW = 1280, RH = 720, Frames = 40, Warmup = 8;
    constexpr float GlossCut = 0.2f;
    constexpr auto Trace = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    Scene scene{vk, MakeScene(total, total / 1875)};
    scene.Create(Trace);
    scene.Allocate();
    scene.BuildAll(Trace);
    const Vec3 sun_world = Norm({-0.5f, 0.75f, 0.4f});
    std::printf("== Reflections: %u triangles in %zu BLAS, %ux%u, one ray a glossy pixel\n", scene.triangles,
                scene.blas.size(), RW, RH);

    const Pipeline trace = vk.MakePipeline({VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                            VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                            VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER},
                                           sizeof(ReflectPush), RT_REFLECT_TRACE_COMP, sizeof(RT_REFLECT_TRACE_COMP));
    const Pipeline resolve = vk.MakePipeline({VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                              VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                              VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                              VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
                                             sizeof(ReflectPush), RT_REFLECT_RESOLVE_COMP, sizeof(RT_REFLECT_RESOLVE_COMP));
    Buffer cb = vk.MakeBuffer(65536, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true);
    Buffer shadow_cb = vk.MakeBuffer(65536, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true);
    Image depth = vk.MakeImage(RW, RH, VK_FORMAT_R32_SFLOAT);
    Image normal = vk.MakeImage(RW, RH, VK_FORMAT_R8G8B8A8_UNORM);
    Image gloss = vk.MakeImage(RW, RH, VK_FORMAT_R8G8B8A8_UNORM);
    Image spec = vk.MakeImage(RW, RH, VK_FORMAT_R8G8B8A8_UNORM);
    Image color = vk.MakeImage(RW, RH, VK_FORMAT_R32G32B32A32_SFLOAT);
    Image raw = vk.MakeImage(RW, RH, VK_FORMAT_R16G16B16A16_SFLOAT);
    Image fallback = vk.MakeImage(RW, RH, VK_FORMAT_R16G16B16A16_SFLOAT);
    std::array<Image, 2> history{vk.MakeImage(RW, RH, VK_FORMAT_R16G16B16A16_SFLOAT),
                                 vk.MakeImage(RW, RH, VK_FORMAT_R16G16B16A16_SFLOAT)};
    Buffer depth_read = vk.MakeBuffer(VkDeviceSize(RW) * RH * 4, 0, true);
    Buffer bytes_up = vk.MakeBuffer(VkDeviceSize(RW) * RH * 4, 0, true);
    Buffer color_up = vk.MakeBuffer(VkDeviceSize(RW) * RH * 16, 0, true);
    Buffer raw_read = vk.MakeBuffer(VkDeviceSize(RW) * RH * 8, 0, true);
    const VkBufferImageCopy full{.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {RW, RH, 1}};
    const auto submit = [&](auto&& record) {
        vk.Begin();
        vk.Barrier();
        record();
        vk.Barrier();
        vk.Stamp(0); vk.Stamp(1);
        vk.End();
    };
    submit([&] {
        for (auto image : {depth.image, normal.image, gloss.image, spec.image, color.image, raw.image, fallback.image,
                           history[0].image, history[1].image})
            vk.ToGeneral(image);
        vk.Barrier();
        const VkClearColorValue zero{};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        for (auto image : {fallback.image, history[0].image, history[1].image})
            vkCmdClearColorImage(vk.cmd, image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
    });
    const auto upload_bytes = [&](Image& image, const std::vector<std::uint32_t>& texels) {
        std::memcpy(bytes_up.data, texels.data(), texels.size() * 4);
        submit([&] { vkCmdCopyBufferToImage(vk.cmd, bytes_up.buffer, image.image, VK_IMAGE_LAYOUT_GENERAL, 1, &full); });
    };

    const std::array<std::array<Vec3, 2>, 2> cameras{{
        {{{0, 1.6f, -2}, {0.1f, -0.05f, 1}}},
        {{{-4, 2.5f, 12}, {0.6f, -0.45f, 0.7f}}},
    }};
    const std::array<float, 3> shares{1.0f, 0.5f, 0.25f};
    struct Row { double trace = 0, resolve = 0, traced = 0, resolved = 0, sky = 0, none = 0; unsigned bad = 0; };
    std::array<std::array<std::array<Row, 2>, 3>, 2> rows{};
    for (std::size_t cam = 0; cam < cameras.size(); ++cam) {
        const Views views = MakeViews(cameras[cam][0], cameras[cam][1], sun_world);
        Tlas tlas = CreateTlas(vk, scene);
        BuildTlas(vk, tlas, scene, views.view, true);
        auto* c = static_cast<float*>(cb.data);
        std::memset(c, 0, 65536);
        for (int r = 0; r < 4; ++r)
            for (int k = 0; k < 4; ++k) {
                c[r * 4 + k] = views.inv_proj.at(r, k);
                c[16 + r * 4 + k] = views.proj.at(r, k);
                c[48 + r * 4 + k] = r == k ? 1.0f : 0.0f;
            }
        c[32] = c[37] = c[42] = 1.0f;
        lab.SetCamera(views);
        std::memset(shadow_cb.data, 0, 65536);
        std::memcpy(shadow_cb.data, lab.cb.data, 4096);
        submit([&] {
            lab.Lab1(tlas.handle, depth, views.inv_proj, RW, RH, {0, 0, 1, 1}, true);
            vkCmdCopyImageToBuffer(vk.cmd, depth.image, VK_IMAGE_LAYOUT_GENERAL, depth_read.buffer, 1, &full);
        });
        const auto* d = static_cast<const float*>(depth_read.data);
        const float fx = views.proj.at(0, 0), fy = views.proj.at(1, 1), a = views.proj.at(2, 2), b = views.proj.at(2, 3);
        std::vector<Vec3> pos(std::size_t(RW) * RH);
        std::vector<bool> solid(pos.size());
        for (unsigned y = 0; y < RH; ++y)
            for (unsigned x = 0; x < RW; ++x) {
                const std::size_t i = std::size_t(y) * RW + x;
                solid[i] = d[i] < 1.0f && d[i] > 0.0f;
                const float z = solid[i] ? b / (d[i] - a) : 0.0f;
                const float nx = (float(x) + 0.5f) / RW * 2 - 1, ny = (float(y) + 0.5f) / RH * 2 - 1;
                pos[i] = {nx * z / fx, -ny * z / fy, z};
            }
        std::vector<std::uint32_t> normals(pos.size()), specs(pos.size(), PackUnorm(0.45f, 0.45f, 0.45f, 0.0f));
        auto* lit = static_cast<float*>(color_up.data);
        unsigned solid_pixels = 0;
        for (unsigned y = 0; y < RH; ++y)
            for (unsigned x = 0; x < RW; ++x) {
                const std::size_t i = std::size_t(y) * RW + x;
                float* cp = lit + i * 4;
                if (!solid[i]) {
                    normals[i] = PackUnorm(0.5f, 0.5f, 0.0f, 0.0f);
                    cp[0] = 0.2f; cp[1] = 0.24f; cp[2] = 0.32f; cp[3] = 1;
                    continue;
                }
                ++solid_pixels;
                const auto side = [&](int dx, int dy) {
                    const int sx = int(x) + dx, sy = int(y) + dy;
                    if (sx < 0 || sy < 0 || sx >= int(RW) || sy >= int(RH)) return Vec3{0, 0, 1e9f};
                    const std::size_t j = std::size_t(sy) * RW + unsigned(sx);
                    if (!solid[j]) return Vec3{0, 0, 1e9f};
                    const float s = float(dx + dy);
                    return Vec3{(pos[j].x - pos[i].x) * s, (pos[j].y - pos[i].y) * s, (pos[j].z - pos[i].z) * s};
                };
                const auto pick = [](Vec3 u, Vec3 v) { return std::fabs(u.z) < std::fabs(v.z) ? u : v; };
                const Vec3 du = pick(side(1, 0), side(-1, 0)), dv = pick(side(0, 1), side(0, -1));
                Vec3 n = Cross(du, dv);
                const float len = std::sqrt(Dot(n, n));
                n = len > 1e-12f && std::fabs(du.z) < 1e8f && std::fabs(dv.z) < 1e8f ? n * (1.0f / len) : Vec3{0, 0, -1};
                if (Dot(n, pos[i]) > 0) n = n * -1.0f;
                normals[i] = PackUnorm(n.x * 0.5f + 0.5f, n.y * 0.5f + 0.5f, n.z * 0.5f + 0.5f, 0.0f);
                const float shade = 0.2f + 0.8f * std::max(0.0f, n.y);
                const float albedo = 0.35f + 0.15f * float((x / 16 + y / 16) & 1);
                cp[0] = albedo * shade * 1.2f; cp[1] = albedo * shade * 1.1f; cp[2] = albedo * shade; cp[3] = 1;
            }
        upload_bytes(normal, normals);
        upload_bytes(spec, specs);
        submit([&] { vkCmdCopyBufferToImage(vk.cmd, color_up.buffer, color.image, VK_IMAGE_LAYOUT_GENERAL, 1, &full); });

        for (std::size_t s = 0; s < shares.size(); ++s) {
            std::vector<std::uint32_t> glosses(pos.size());
            for (unsigned y = 0; y < RH; ++y)
                for (unsigned x = 0; x < RW; ++x) {
                    std::uint32_t h = (x / 24) * 73856093u ^ (y / 24) * 19349663u;
                    h = (h ^ (h >> 13)) * 0x5bd1e995u;
                    const float u = float((h >> 8) & 0xffffu) / 65536.0f;
                    glosses[std::size_t(y) * RW + x] = PackUnorm(u < shares[s] ? 0.45f + 0.5f * u : 0.05f, 0.0f, 0.0f, 0.0f);
                }
            upload_bytes(gloss, glosses);
            for (int with_sun = 0; with_sun < 2; ++with_sun) {
                std::vector<double> trace_ms, resolve_ms;
                for (unsigned f = 0; f < Frames; ++f) {
                    ReflectPush p;
                    p.frame = f;
                    p.size[0] = RW; p.size[1] = RH;
                    p.sun_off = 0;
                    p.sun_scale = 1.0f;
                    p.sun_color[0] = 3.0f; p.sun_color[1] = 2.8f; p.sun_color[2] = 2.5f; p.sun_color[3] = 1.0f;
                    p.flags = Vulkan::RtReflect::Flags(f != 0, with_sun != 0, true);
                    Image& cur = history[f & 1];
                    Image& old = history[(f & 1) ^ 1];
                    const VkDescriptorBufferInfo cbi{cb.buffer, 0, 65536}, sbi{shadow_cb.buffer, 0, 65536};
                    const VkDescriptorImageInfo di{vk.sampler, depth.view, VK_IMAGE_LAYOUT_GENERAL},
                        ni{vk.sampler, normal.view, VK_IMAGE_LAYOUT_GENERAL}, ci{vk.sampler, color.view, VK_IMAGE_LAYOUT_GENERAL},
                        gi{{}, gloss.view, VK_IMAGE_LAYOUT_GENERAL}, si{{}, spec.view, VK_IMAGE_LAYOUT_GENERAL},
                        ri{{}, raw.view, VK_IMAGE_LAYOUT_GENERAL}, fi{vk.sampler, fallback.view, VK_IMAGE_LAYOUT_GENERAL},
                        hi{vk.sampler, old.view, VK_IMAGE_LAYOUT_GENERAL}, oi{{}, cur.view, VK_IMAGE_LAYOUT_GENERAL};
                    VkWriteDescriptorSetAccelerationStructureKHR as{
                        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
                        .accelerationStructureCount = 1, .pAccelerationStructures = &tlas.handle};
                    const auto w = [](unsigned binding, VkDescriptorType type, const VkDescriptorImageInfo* info) {
                        return VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = binding,
                                                    .descriptorCount = 1, .descriptorType = type, .pImageInfo = info};
                    };
                    const VkWriteDescriptorSet cb_write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0,
                        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &cbi};
                    const VkWriteDescriptorSet shadow_write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 8,
                        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &sbi};
                    const std::array<VkWriteDescriptorSet, 9> trace_writes{{
                        cb_write, w(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di),
                        w(2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ni), w(3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ci),
                        w(4, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &gi), w(5, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &si),
                        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .pNext = &as, .dstBinding = 6, .descriptorCount = 1,
                         .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR},
                        w(7, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ri), shadow_write}};
                    const std::array<VkWriteDescriptorSet, 7> resolve_writes{{
                        cb_write, w(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di), w(2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &gi),
                        w(3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ri), w(4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &fi),
                        w(5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &hi), w(6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &oi)}};
                    const auto dispatch = [&](const Pipeline& pipe, const auto& writes) {
                        vk.Begin();
                        vk.Barrier();
                        vk.Stamp(0);
                        vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe.pipeline);
                        vk.push(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe.layout, 0, unsigned(writes.size()), writes.data());
                        vkCmdPushConstants(vk.cmd, pipe.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
                        vkCmdDispatch(vk.cmd, (RW + 7) / 8, (RH + 7) / 8, 1);
                        vk.Stamp(1);
                        vk.Barrier();
                        return vk.End();
                    };
                    const double t_ms = dispatch(trace, trace_writes);
                    const double r_ms = dispatch(resolve, resolve_writes);
                    if (f >= Warmup) {
                        trace_ms.push_back(t_ms);
                        resolve_ms.push_back(r_ms);
                    }
                }
                Row& row = rows[cam][s][with_sun];
                row.trace = Median(trace_ms);
                row.resolve = Median(resolve_ms);
                submit([&] { vkCmdCopyImageToBuffer(vk.cmd, raw.image, VK_IMAGE_LAYOUT_GENERAL, raw_read.buffer, 1, &full); });
                const auto* hb = static_cast<const std::uint16_t*>(raw_read.data);
                unsigned traced = 0, resolved = 0, sky = 0, none = 0;
                for (std::size_t i = 0; i < pos.size(); ++i) {
                    float v[4];
                    for (int k = 0; k < 4; ++k) v[k] = HalfToFloat(hb[i * 4 + k]);
                    for (int k = 0; k < 4; ++k)
                        if (!std::isfinite(v[k]) || v[k] < 0.0f) { ++row.bad; break; }
                    if (!solid[i] || float(glosses[i] & 0xffu) / 255.0f < GlossCut) continue;
                    ++traced;
                    if (v[3] <= 0.0f) ++none;
                    else if (v[3] >= 999.0f) ++sky;
                    else ++resolved;
                }
                const double share = traced ? 100.0 / traced : 0.0;
                row.traced = 100.0 * traced / std::max(solid_pixels, 1u);
                row.resolved = resolved * share;
                row.sky = sky * share;
                row.none = none * share;
            }
        }
    }
    std::printf("%-28s %-8s %9s %11s %9s %8s %7s %7s\n", "Camera, glossy blocks", "sun ray", "trace ms", "resolve ms",
                "traced %", "hit %", "sky %", "none %");
    bool ok = true;
    for (std::size_t cam = 0; cam < cameras.size(); ++cam)
        for (std::size_t s = 0; s < shares.size(); ++s)
            for (int with_sun = 0; with_sun < 2; ++with_sun) {
                const Row& r = rows[cam][s][with_sun];
                char label[64];
                std::snprintf(label, sizeof(label), "camera %zu, %3.0f%%", cam, double(shares[s]) * 100.0);
                std::printf("%-28s %-8s %9.3f %11.3f %9.1f %8.1f %7.1f %7.1f\n", label, with_sun ? "on" : "off", r.trace,
                            r.resolve, r.traced, r.resolved, r.sky, r.none);
                ok = ok && r.bad == 0;
            }
    for (std::size_t cam = 0; cam < cameras.size(); ++cam)
        for (std::size_t s = 0; s < shares.size(); ++s)
            if (rows[cam][s][1].resolved < rows[cam][s][0].resolved + 10.0) {
                std::printf("Reflections: the sun from the shadow constants lit too few hits (camera %zu)\n", cam);
                ok = false;
            }
    std::printf("Reflections: %s\n", ok ? "every texel finite and non-negative" : "FAILED: texels not finite or negative");
    return ok ? 0 : 1;
}

}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* dump = argc > 1 ? argv[1] : nullptr;
    Vk vk;
    std::printf("GPU: %s, %ux%u, atlas %u\n", vk.name, W, H, Atlas);
    Lab lab(vk);
    vk.MakePipeline({VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, 56, RT_UNPROJECT_COMP, sizeof(RT_UNPROJECT_COMP));
    vk.MakePipeline({VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                     VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
                    64, POINT_SHADOW_RAY_COMP, sizeof(POINT_SHADOW_RAY_COMP));
    vk.MakePipeline({VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                     VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                     VK_DESCRIPTOR_TYPE_STORAGE_BUFFER},
                    128, SSGI_GATHER_RAY_COMP, sizeof(SSGI_GATHER_RAY_COMP));
    const Pipeline boxed = vk.MakePipeline({VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, 60,
                                           RT_UNPROJECT_BOUNDS_COMP, sizeof(RT_UNPROJECT_BOUNDS_COMP));
    if (argc > 1 && std::strcmp(argv[1], "--pipelines") == 0) {
        std::puts("RT pipelines: built");
        return 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "--reflect") == 0) {
        return ReflectBench(vk, lab, argc > 2 ? unsigned(std::strtoul(argv[2], nullptr, 10)) : 1500000u);
    }
    if (argc > 1 && std::strcmp(argv[1], "--bounds") == 0) {
        namespace R = Vulkan::RtRules;
        const Pipeline plain = vk.MakePipeline({VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, 56, RT_UNPROJECT_COMP,
                                               sizeof(RT_UNPROJECT_COMP));
        const unsigned first = 17, count = 100003, total = first + count + 50;
        Buffer a = vk.MakeBuffer(VkDeviceSize(total) * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
        Buffer b = vk.MakeBuffer(VkDeviceSize(total) * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
        Buffer box = vk.MakeBuffer(2 * 6 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
        std::mt19937 rng(3);
        std::uniform_real_distribution<float> spread(-50.0f, 50.0f), wide(0.5f, 2.0f);
        auto* pa = static_cast<float*>(a.data);
        for (unsigned i = 0; i < total * 4; ++i) pa[i] = (i % 4 == 3) ? wide(rng) : spread(rng);
        std::memcpy(b.data, a.data, VkDeviceSize(total) * 16);
        auto* words = static_cast<std::uint32_t*>(box.data);
        for (int s = 0; s < 2; ++s)
            for (int k = 0; k < 3; ++k) { words[s * 6 + k] = R::EmptyLow; words[s * 6 + 3 + k] = R::EmptyHigh; }
        struct BoundsPush { float rows[12]; std::uint32_t first, count, box; };
        static_assert(sizeof(BoundsPush) == 60);
        BoundsPush push{{0.9f, 0.1f, 0.0f, 3.0f, -0.2f, 1.1f, 0.3f, -7.0f, 0.05f, 0.0f, 1.3f, 120.0f}, first, count, 1};
        vk.Begin();
        const auto bind = [&](const Pipeline& p, std::initializer_list<VkBuffer> buffers, unsigned bytes) {
            std::vector<VkDescriptorBufferInfo> infos;
            for (VkBuffer buffer : buffers) infos.push_back({buffer, 0, VK_WHOLE_SIZE});
            std::vector<VkWriteDescriptorSet> writes;
            for (unsigned i = 0; i < infos.size(); ++i)
                writes.push_back({.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = i, .descriptorCount = 1,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[i]});
            vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.pipeline);
            vk.push(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.layout, 0, unsigned(writes.size()), writes.data());
            vkCmdPushConstants(vk.cmd, p.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, bytes, &push);
            vkCmdDispatch(vk.cmd, (count + 63) / 64, 1, 1);
        };
        bind(plain, {a.buffer}, 56);
        bind(boxed, {b.buffer, box.buffer}, 60);
        vk.Barrier();
        vk.Stamp(0); vk.Stamp(1);
        vk.End();
        const bool same = std::memcmp(a.data, b.data, VkDeviceSize(total) * 16) == 0;
        R::Box want{{1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}};
        const auto* pb = static_cast<const float*>(b.data);
        for (unsigned i = first; i < first + count; ++i)
            for (int k = 0; k < 3; ++k) {
                want.lo[k] = std::min(want.lo[k], pb[i * 4 + k]);
                want.hi[k] = std::max(want.hi[k], pb[i * 4 + k]);
            }
        R::Box got, untouched;
        const bool read = R::BoxFromBits(words + 6, got);
        const bool exact = read && got.lo == want.lo && got.hi == want.hi;
        const bool empty = !R::BoxFromBits(words, untouched);
        std::printf("Bounds: positions %s the plain unproject; box %s (%.3f %.3f %.3f .. %.3f %.3f %.3f); other slot %s\n",
                    same ? "identical to" : "DIFFER from", exact ? "exact" : "WRONG", got.lo[0], got.lo[1], got.lo[2],
                    got.hi[0], got.hi[1], got.hi[2], empty ? "untouched" : "WRITTEN");
        return same && exact && empty ? 0 : 1;
    }
    if (argc > 1 && std::strcmp(argv[1], "--bounce") == 0) {
        constexpr unsigned BW = 1280, BH = 720, HW = (BW + 1) / 2, HH = (BH + 1) / 2;
        const unsigned total = argc > 2 ? unsigned(std::strtoul(argv[2], nullptr, 10)) : 1500000u;
        constexpr auto Trace = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        Scene scene{vk, MakeScene(total, total / 1875)};
        scene.Create(Trace);
        scene.Allocate();
        scene.BuildAll(Trace);
        const Vec3 eye{0, 1.6f, -2}, forward{0.1f, -0.05f, 1};
        const Views views = MakeViews(eye, forward, Norm({-0.5f, 0.75f, 0.4f}));
        Tlas tlas = CreateTlas(vk, scene);
        BuildTlas(vk, tlas, scene, views.view, true);
        const float fx = views.proj.at(0, 0), fy = views.proj.at(1, 1);
        const float a = views.proj.at(2, 2), b = views.proj.at(2, 3);
        std::printf("== Bounce: %u triangles in %zu BLAS, %ux%u, bounce %ux%u\n", scene.triangles, scene.blas.size(), BW, BH, HW, HH);

        Image depth = vk.MakeImage(BW, BH, VK_FORMAT_R32_SFLOAT);
        Image geo = vk.MakeImage(BW, BH, VK_FORMAT_R32G32B32A32_SFLOAT);
        Image color = vk.MakeImage(BW, BH, VK_FORMAT_R32G32B32A32_SFLOAT);
        std::array<Image, 2> light{vk.MakeImage(HW, HH, VK_FORMAT_R16G16B16A16_SFLOAT), vk.MakeImage(HW, HH, VK_FORMAT_R16G16B16A16_SFLOAT)};
        Buffer depth_read = vk.MakeBuffer(VkDeviceSize(BW) * BH * 4, 0, true);
        Buffer geo_up = vk.MakeBuffer(VkDeviceSize(BW) * BH * 16, 0, true);
        Buffer color_up = vk.MakeBuffer(VkDeviceSize(BW) * BH * 16, 0, true);
        Buffer light_read = vk.MakeBuffer(VkDeviceSize(HW) * HH * 8, 0, true);
        vk.Begin();
        for (auto image : {depth.image, geo.image, color.image, light[0].image, light[1].image}) vk.ToGeneral(image);
        vk.Barrier();
        lab.Lab1(tlas.handle, depth, views.inv_proj, BW, BH, {0, 0, 1, 1}, true);
        VkBufferImageCopy full{.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {BW, BH, 1}};
        vkCmdCopyImageToBuffer(vk.cmd, depth.image, VK_IMAGE_LAYOUT_GENERAL, depth_read.buffer, 1, &full);
        vk.Barrier();
        vk.Stamp(0); vk.Stamp(1);
        vk.End();

        const auto* d = static_cast<const float*>(depth_read.data);
        std::vector<Vec3> pos(std::size_t(BW) * BH);
        std::vector<bool> solid(pos.size());
        for (unsigned y = 0; y < BH; ++y)
            for (unsigned x = 0; x < BW; ++x) {
                const std::size_t i = std::size_t(y) * BW + x;
                solid[i] = d[i] < 1.0f && d[i] > a - 1.0f;
                const float z = solid[i] ? b / (d[i] - a) : 0.0f;
                const float nx = (float(x) + 0.5f) / BW * 2 - 1, ny = (float(y) + 0.5f) / BH * 2 - 1;
                pos[i] = {nx * z / fx, -ny * z / fy, z};
            }
        const Vec3 torch{0.35f, -0.35f, 1.2f};
        const Vec3 torch_color{6.0f, 3.2f, 1.2f};
        const Vec3 sky{0.20f, 0.24f, 0.32f};
        auto* g = static_cast<float*>(geo_up.data);
        auto* c = static_cast<float*>(color_up.data);
        unsigned solid_pixels = 0;
        for (unsigned y = 0; y < BH; ++y)
            for (unsigned x = 0; x < BW; ++x) {
                const std::size_t i = std::size_t(y) * BW + x;
                float* gp = g + i * 4;
                float* cp = c + i * 4;
                if (!solid[i]) {
                    gp[0] = gp[1] = gp[2] = gp[3] = 0;
                    cp[0] = sky.x; cp[1] = sky.y; cp[2] = sky.z; cp[3] = 1;
                    continue;
                }
                ++solid_pixels;
                const auto side = [&](int dx, int dy) {
                    const int sx = int(x) + dx, sy = int(y) + dy;
                    if (sx < 0 || sy < 0 || sx >= int(BW) || sy >= int(BH)) return Vec3{0, 0, 1e9f};
                    const std::size_t j = std::size_t(sy) * BW + unsigned(sx);
                    if (!solid[j]) return Vec3{0, 0, 1e9f};
                    const float s = float(dx + dy);
                    return Vec3{(pos[j].x - pos[i].x) * s, (pos[j].y - pos[i].y) * s, (pos[j].z - pos[i].z) * s};
                };
                const auto pick = [](Vec3 u, Vec3 v) { return std::fabs(u.z) < std::fabs(v.z) ? u : v; };
                const Vec3 du = pick(side(1, 0), side(-1, 0)), dv = pick(side(0, 1), side(0, -1));
                Vec3 n = Cross(du, dv);
                const float len = std::sqrt(Dot(n, n));
                n = len > 1e-12f && std::fabs(du.z) < 1e8f && std::fabs(dv.z) < 1e8f ? n * (1.0f / len) : Vec3{0, 0, -1};
                if (Dot(n, pos[i]) > 0) n = n * -1.0f;
                gp[0] = n.x; gp[1] = n.y; gp[2] = n.z; gp[3] = pos[i].z;
                const Vec3 to{torch.x - pos[i].x, torch.y - pos[i].y, torch.z - pos[i].z};
                const float d2 = Dot(to, to);
                const float lit = std::max(Dot(n, to * (1.0f / std::sqrt(d2))), 0.0f) / (d2 + 0.25f);
                const float albedo = 0.35f + 0.15f * float((x / 16 + y / 16) & 1);
                cp[0] = albedo * (torch_color.x * lit + 0.02f);
                cp[1] = albedo * (torch_color.y * lit + 0.02f);
                cp[2] = albedo * (torch_color.z * lit + 0.02f);
                cp[3] = 1;
            }
        vk.Begin();
        vkCmdCopyBufferToImage(vk.cmd, geo_up.buffer, geo.image, VK_IMAGE_LAYOUT_GENERAL, 1, &full);
        vkCmdCopyBufferToImage(vk.cmd, color_up.buffer, color.image, VK_IMAGE_LAYOUT_GENERAL, 1, &full);
        vk.Barrier();
        vk.Stamp(0); vk.Stamp(1);
        vk.End();

        const Pipeline gather = vk.MakePipeline({VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                                 VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER},
                                                128, SSGI_GATHER_RAY_COMP, sizeof(SSGI_GATHER_RAY_COMP));
        Buffer bounce_lights = vk.MakeBuffer(4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
        std::memset(bounce_lights.data, 0, 4096);
        struct BouncePush {
            float proj[4];
            float reproject[12];
            float size[2], jitter[2], prev_jitter[2], prev_proj[2];
            unsigned frame, history;
            float strength, radius, feedback, ao_amount, albedo_on, step_size;
        };
        static_assert(sizeof(BouncePush) == 128);
        const auto half_to_float = [](std::uint16_t h) {
            const unsigned sign = (h >> 15) & 1, exponent = (h >> 10) & 31, mantissa = h & 1023;
            float v;
            if (exponent == 0) v = std::ldexp(float(mantissa), -24);
            else if (exponent == 31) v = mantissa ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity();
            else v = std::ldexp(float(mantissa | 1024), int(exponent) - 25);
            return sign ? -v : v;
        };
        const auto read_light = [&](Image& image) {
            vk.Begin();
            vk.Barrier();
            VkBufferImageCopy copy{.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {HW, HH, 1}};
            vkCmdCopyImageToBuffer(vk.cmd, image.image, VK_IMAGE_LAYOUT_GENERAL, light_read.buffer, 1, &copy);
            vk.Barrier();
            vk.Stamp(0); vk.Stamp(1);
            vk.End();
            std::vector<float> out(std::size_t(HW) * HH * 4);
            const auto* h = static_cast<const std::uint16_t*>(light_read.data);
            for (std::size_t i = 0; i < out.size(); ++i) out[i] = half_to_float(h[i]);
            return out;
        };
        struct BounceResult { double ms_first, ms_median; unsigned bad; double mean, lit, noise, banding; };
        constexpr unsigned Frames = 48;
        const auto run = [&](bool path, bool more = false) {
            BounceResult r{};
            vk.Begin();
            VkClearColorValue zero{};
            VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            for (auto& image : light) vkCmdClearColorImage(vk.cmd, image.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
            vk.Barrier();
            vk.Stamp(0); vk.Stamp(1);
            vk.End();
            std::vector<double> times;
            for (unsigned f = 0; f < Frames; ++f) {
                BouncePush p{};
                p.proj[0] = fx; p.proj[1] = -fy;
                p.reproject[0] = p.reproject[5] = p.reproject[10] = 1;
                p.size[0] = BW; p.size[1] = BH;
                p.prev_proj[0] = fx; p.prev_proj[1] = -fy;
                p.frame = f;
                p.history = (f ? 1u : 0u) | (path ? 8u : 0u) | (path && more ? Vulkan::PathTrace::HistoryMoreRays : 0u);
                p.strength = 48.0f;
                p.radius = 3.0f;
                p.feedback = path ? 1.0f : 0.8f;
                p.step_size = 1.0f;
                Image& cur = light[f & 1];
                Image& old = light[(f & 1) ^ 1];
                const VkDescriptorImageInfo geo_info{{}, geo.view, VK_IMAGE_LAYOUT_GENERAL}, color_info{{}, color.view, VK_IMAGE_LAYOUT_GENERAL},
                    old_info{{}, old.view, VK_IMAGE_LAYOUT_GENERAL}, cur_info{{}, cur.view, VK_IMAGE_LAYOUT_GENERAL};
                VkWriteDescriptorSetAccelerationStructureKHR as{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
                    .accelerationStructureCount = 1, .pAccelerationStructures = &tlas.handle};
                const auto image_write = [](unsigned binding, VkDescriptorType type, const VkDescriptorImageInfo* info) {
                    return VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = binding, .descriptorCount = 1,
                                                .descriptorType = type, .pImageInfo = info};
                };
                const VkDescriptorBufferInfo bounce_info{bounce_lights.buffer, 0, 4096};
                const std::array<VkWriteDescriptorSet, 8> writes{{
                    image_write(0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &geo_info),
                    image_write(1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &color_info),
                    image_write(2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &old_info),
                    image_write(3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cur_info),
                    image_write(4, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &geo_info),
                    {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .pNext = &as, .dstBinding = 5, .descriptorCount = 1,
                     .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR},
                    image_write(6, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &geo_info),
                    {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 7, .descriptorCount = 1,
                     .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bounce_info}}};
                vk.Begin();
                vk.Barrier();
                vk.Stamp(0);
                vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gather.pipeline);
                vk.push(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gather.layout, 0, unsigned(writes.size()), writes.data());
                vkCmdPushConstants(vk.cmd, gather.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
                vkCmdDispatch(vk.cmd, (HW + 7) / 8, (HH + 7) / 8, 1);
                vk.Stamp(1);
                vk.Barrier();
                const double ms = vk.End();
                if (f == 0) r.ms_first = ms;
                if (f >= 8) times.push_back(ms);
            }
            r.ms_median = Median(times);
            const auto last = read_light(light[(Frames - 1) & 1]);
            const auto before = read_light(light[Frames & 1]);
            unsigned counted = 0, lit = 0;
            for (unsigned y = 0; y < HH; ++y)
                for (unsigned x = 0; x < HW; ++x) {
                    const std::size_t i = std::size_t(y) * HW + x;
                    const float* v = &last[i * 4];
                    for (int k = 0; k < 4; ++k)
                        if (!std::isfinite(v[k]) || v[k] < 0.0f) { ++r.bad; break; }
                    const unsigned px = std::min(x * 2, BW - 1), py = std::min(y * 2, BH - 1);
                    if (!solid[std::size_t(py) * BW + px]) continue;
                    const double l = 0.2126 * v[0] + 0.7152 * v[1] + 0.0722 * v[2];
                    const float* o = &before[i * 4];
                    const double lo = 0.2126 * o[0] + 0.7152 * o[1] + 0.0722 * o[2];
                    r.mean += l;
                    r.noise += std::fabs(l - lo);
                    lit += l > 1e-4;
                    ++counted;
                }
            counted = std::max(counted, 1u);
            r.mean /= counted;
            r.noise /= counted;
            r.lit = 100.0 * lit / counted;
            r.banding = Banding(last, HW, HH, [&](unsigned x, unsigned y) {
                return solid[std::size_t(std::min(y * 2, BH - 1)) * BW + std::min(x * 2, BW - 1)] != 0;
            });
            return r;
        };
        const BounceResult normal = run(false), path = run(true), more = run(true, true);
        std::printf("Lab scene: %u of %u pixels are geometry, torch at view (%.2f %.2f %.2f)\n", solid_pixels, BW * BH, torch.x, torch.y, torch.z);
        for (const auto& [name, r] : {std::pair{"normal bounce", normal}, std::pair{"path mode    ", path},
                                      std::pair{"path, 8 rays ", more}})
            std::printf("%s: %.3f ms a frame (median of %u, first %.3f ms); mean %.4f, lit %.1f%% of geometry, frame-to-frame change %.5f; "
                        "%u texels not finite or negative; banding %.3f\n",
                        name, r.ms_median, Frames - 8, r.ms_first, r.mean, r.lit, r.noise, r.bad, r.banding);
        const bool banded = !(normal.banding < BandingLimit) || !(path.banding < BandingLimit);
        if (banded) {
            std::printf("FAIL: the bounce noise repeats along a pattern (correlation %.3f and %.3f, want < %.2f), "
                        "which shows as light and dark bands\n", normal.banding, path.banding, BandingLimit);
        }
        const bool calmer = more.noise < path.noise * MoreRaysNoiseRatio && more.banding < BandingLimit && more.bad == 0;
        std::printf("Path traced bounce samples (LANTERN_RT_PATH_SAMPLES): 8 rays change %.5f a frame against %.5f with 4 "
                    "(want under %.2fx), %.3f against %.3f ms a frame\n",
                    more.noise, path.noise, MoreRaysNoiseRatio, more.ms_median, path.ms_median);
        if (!calmer) {
            std::printf("FAIL: more path traced bounce rays do not calm the bounce\n");
        }
        const bool ok = normal.bad == 0 && path.bad == 0 && path.mean > 0.0 && normal.mean > 0.0 && !banded && calmer;
        std::printf("Bounce: %s\n", ok ? "both modes finite and non-negative" : "FAILED");
        return ok ? 0 : 1;
    }
    const Vec3 sun = Norm({-0.5f, 0.75f, 0.4f});
    constexpr auto Trace = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    constexpr auto Fast = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
    constexpr auto Update = VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
    const std::array<std::array<Vec3, 2>, 3> cameras{{
        {{{0, 1.6f, -2}, {0.1f, -0.05f, 1}}},
        {{{-4, 1.7f, 12}, {0.8f, -0.25f, 0.5f}}},
        {{{5, 3, 30}, {-0.5f, -0.5f, 1}}},
    }};
    if (argc > 1 && std::strcmp(argv[1], "--build-pass") == 0) {
        namespace R = Vulkan::RtRules;
        const auto arg = [&](int i, unsigned fallback) {
            return argc > i ? unsigned(std::strtoul(argv[i], nullptr, 10)) : fallback;
        };
        const unsigned total = arg(2, 4400000u), draws = arg(3, 734u), refit_count = arg(4, 650u),
                       full_count = arg(5, 8u), full_cap = arg(6, 200000u);
        const char* place = argc > 7 ? argv[7] : "device";
        const auto has = [&](const char* token) { return std::strstr(place, token) != nullptr; };
        const bool system_blas = has("blas-sys") || has("all-sys");
        const bool system_all = has("all-sys");
        const bool system_index = has("index-sys") || has("all-sys");
        const bool no_box = has("box-none");
        const bool device_box = has("box-dev");
        for (unsigned i = 0; i < vk.memory.memoryTypeCount; ++i)
            std::printf("Memory type %u: flags 0x%x, heap %u (%llu MB%s)\n", i, vk.memory.memoryTypes[i].propertyFlags,
                        vk.memory.memoryTypes[i].heapIndex,
                        (unsigned long long)(vk.memory.memoryHeaps[vk.memory.memoryTypes[i].heapIndex].size >> 20),
                        vk.memory.memoryHeaps[vk.memory.memoryTypes[i].heapIndex].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT
                            ? ", device" : "");
        Scene scene{vk, MakeScene(total, draws)};
        scene.system = system_blas;
        scene.Create(Trace | Update);
        scene.Allocate();
        const unsigned n = unsigned(scene.blas.size());
        std::vector<unsigned> home(n);
        std::vector<VkDeviceSize> scratch_at(n);
        unsigned vertices = 0;
        {
            VkDeviceSize at = 0;
            for (unsigned i = 0; i < n; ++i) {
                home[i] = vertices;
                vertices += scene.blas[i].vertices;
                scratch_at[i] = at;
                at += (std::max(scene.blas[i].scratch, scene.blas[i].update_scratch) + AsAlign - 1) & ~(AsAlign - 1);
            }
        }
        Buffer clip = vk.MakeBuffer(VkDeviceSize(vertices) * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
        {
            auto* out = static_cast<float*>(clip.data);
            for (unsigned i = 0; i < n; ++i)
                for (std::size_t v = 0; v < scene.meshes[i].vertices.size(); ++v) {
                    const Vec3 p = scene.meshes[i].vertices[v] + scene.meshes[i].position;
                    float* o = out + (std::size_t(home[i]) + v) * 4;
                    o[0] = p.x; o[1] = p.y; o[2] = p.z; o[3] = 1.0f;
                }
        }
        Buffer positions = vk.MakeBuffer(VkDeviceSize(vertices) * 16,
                                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                             VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
                                         false, system_all);
        Buffer bounds_host = vk.MakeBuffer(VkDeviceSize(n) * 24, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
        Buffer bounds_device = vk.MakeBuffer(VkDeviceSize(n) * 24, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
        const Buffer& bounds = device_box ? bounds_device : bounds_host;
        struct BatchRange { float rows[12]; std::uint32_t first, count, box, group; };
        static_assert(sizeof(BatchRange) == 64);
        Buffer table_host = vk.MakeBuffer(VkDeviceSize(n) * sizeof(BatchRange), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
        Buffer table = vk.MakeBuffer(VkDeviceSize(n) * sizeof(BatchRange), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
        VkDeviceSize index_bytes = 0;
        for (unsigned i = 0; i < n; ++i) index_bytes += scene.meshes[i].indices.size() * 4;
        Buffer index_system{};
        std::vector<VkDeviceSize> index_at(n);
        if (system_index) {
            index_system = vk.MakeBuffer(index_bytes, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
                                         false, true);
            VkDeviceSize at = 0;
            for (unsigned i = 0; i < n; ++i) {
                index_at[i] = at;
                std::memcpy(static_cast<char*>(index_system.data) + at, scene.meshes[i].indices.data(),
                            scene.meshes[i].indices.size() * 4);
                at += scene.meshes[i].indices.size() * 4;
            }
        }
        const Pipeline batch = vk.MakePipeline({VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER},
                                               8, RT_UNPROJECT_BATCH_COMP, sizeof(RT_UNPROJECT_BATCH_COMP));
        constexpr unsigned Stamps = 6;
        VkQueryPool pool{};
        {
            VkQueryPoolCreateInfo query{.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = Stamps};
            CHECK(vkCreateQueryPool(vk.device, &query, nullptr, &pool));
        }
        const auto geometry = [&](unsigned i, unsigned store) {
            VkAccelerationStructureGeometryKHR g{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
                .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR, .flags = VK_GEOMETRY_OPAQUE_BIT_KHR};
            g.geometry.triangles = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
                .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT, .vertexStride = 16,
                .maxVertex = scene.blas[i].vertices - 1, .indexType = VK_INDEX_TYPE_UINT32};
            g.geometry.triangles.vertexData.deviceAddress = positions.address + VkDeviceSize(store) * 16;
            g.geometry.triangles.indexData.deviceAddress =
                system_index ? index_system.address + index_at[i] : scene.geometry.address + scene.blas[i].index_offset;
            return g;
        };
        struct Build { unsigned entry, store; bool update; };
        struct Recorded {
            std::vector<VkAccelerationStructureGeometryKHR> geometries;
            std::vector<VkAccelerationStructureBuildGeometryInfoKHR> full, refit;
            std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges;
            std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> full_ranges, refit_ranges;
        };
        const auto prepare = [&](const std::vector<Build>& builds, Recorded& r) {
            r.geometries.reserve(builds.size());
            r.ranges.reserve(builds.size());
            for (const Build& b : builds) {
                r.geometries.push_back(geometry(b.entry, b.store));
                VkAccelerationStructureBuildGeometryInfoKHR info{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
                    .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, .flags = Trace | Update,
                    .mode = b.update ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
                    .srcAccelerationStructure = b.update ? scene.blas[b.entry].handle : VK_NULL_HANDLE,
                    .dstAccelerationStructure = scene.blas[b.entry].handle,
                    .geometryCount = 1, .pGeometries = &r.geometries.back()};
                info.scratchData.deviceAddress = scene.scratch.address + scratch_at[b.entry];
                r.ranges.push_back({scene.blas[b.entry].triangles, 0, 0, 0});
                (b.update ? r.refit : r.full).push_back(info);
                (b.update ? r.refit_ranges : r.full_ranges).push_back(&r.ranges.back());
            }
        };
        const auto memory = [&](VkPipelineStageFlags src, VkAccessFlags src_access, VkPipelineStageFlags dst,
                                VkAccessFlags dst_access) {
            VkMemoryBarrier b{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = src_access, .dstAccessMask = dst_access};
            vkCmdPipelineBarrier(vk.cmd, src, dst, 0, 1, &b, 0, nullptr, 0, nullptr);
        };
        constexpr auto ComputeStage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        constexpr auto BuildStage = VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
        const auto submit = [&]() {
            CHECK(vkEndCommandBuffer(vk.cmd));
            VkSubmitInfo s{.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &vk.cmd};
            CHECK(vkQueueSubmit(vk.queue, 1, &s, {}));
            CHECK(vkQueueWaitIdle(vk.queue));
        };
        const auto begin = [&]() {
            CHECK(vkResetCommandBuffer(vk.cmd, 0));
            VkCommandBufferBeginInfo b{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            CHECK(vkBeginCommandBuffer(vk.cmd, &b));
            vkCmdResetQueryPool(vk.cmd, pool, 0, Stamps);
        };
        {
            std::vector<Build> all;
            for (unsigned i = 0; i < n; ++i) all.push_back({i, home[i], false});
            Recorded r;
            prepare(all, r);
            begin();
            VkBufferCopy copy{0, 0, VkDeviceSize(vertices) * 16};
            vkCmdCopyBuffer(vk.cmd, clip.buffer, positions.buffer, 1, &copy);
            memory(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, BuildStage,
                   VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT);
            vk.build(vk.cmd, unsigned(r.full.size()), r.full.data(), r.full_ranges.data());
            submit();
        }
        struct Shape { bool unproject, full, refit, batched; };
        struct Parts { double lead = 0, unproject = 0, barriers = 0, full = 0, refit = 0, total = 0; };
        unsigned full_cursor = 0, refit_cursor = 0;
        double last_full_triangles = 0, last_refit_triangles = 0, last_vertices = 0;
        unsigned last_full = 0, last_refit = 0;
        unsigned long long boxes_checked = 0, boxes_wrong = 0;
        const auto run = [&](Shape shape, unsigned frames) {
            std::vector<std::array<double, 6>> samples;
            full_cursor = 0;
            refit_cursor = 0;
            for (unsigned f = 0; f < frames + 3; ++f) {
                std::vector<bool> taken(n, false);
                std::vector<Build> builds;
                unsigned store = 0;
                double full_triangles = 0, refit_triangles = 0;
                unsigned new_triangles = 0, fulls = 0;
                for (unsigned k = 0; k < n && fulls < full_count && new_triangles < full_cap; ++k) {
                    const unsigned i = (full_cursor + k) % n;
                    taken[i] = true;
                    new_triangles += scene.blas[i].triangles;
                    full_triangles += scene.blas[i].triangles;
                    ++fulls;
                }
                full_cursor = (full_cursor + fulls) % n;
                unsigned refits = 0;
                for (unsigned k = 0; k < n && refits < refit_count; ++k) {
                    const unsigned i = (refit_cursor + k) % n;
                    if (taken[i]) continue;
                    taken[i] = true;
                    refit_triangles += scene.blas[i].triangles;
                    ++refits;
                }
                refit_cursor = (refit_cursor + 37) % n;
                std::vector<bool> update(n, true);
                for (unsigned k = 0; k < fulls; ++k) update[(full_cursor + n - fulls + k) % n] = false;
                for (unsigned i = 0; i < n; ++i) {
                    if (!taken[i]) continue;
                    builds.push_back({i, store, update[i]});
                    store += scene.blas[i].vertices;
                }
                last_full_triangles = full_triangles;
                last_refit_triangles = refit_triangles;
                last_vertices = store;
                last_full = fulls;
                last_refit = refits;
                Recorded r;
                prepare(builds, r);
                auto* words = static_cast<std::uint32_t*>(bounds_host.data);
                for (unsigned i = 0; i < n; ++i)
                    for (int k = 0; k < 3; ++k) { words[i * 6 + k] = R::EmptyLow; words[i * 6 + 3 + k] = R::EmptyHigh; }
                struct UnprojectPush { float rows[12]; std::uint32_t first, count, box; };
                static_assert(sizeof(UnprojectPush) == 60);
                const float identity[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
                std::vector<UnprojectPush> pushes;
                unsigned groups = 0;
                auto* ranges = static_cast<BatchRange*>(table_host.data);
                for (std::size_t k = 0; k < builds.size(); ++k) {
                    UnprojectPush p{};
                    std::memcpy(p.rows, identity, sizeof identity);
                    p.first = builds[k].store;
                    p.count = scene.blas[builds[k].entry].vertices;
                    p.box = no_box ? 0xffffffffu : unsigned(k);
                    pushes.push_back(p);
                    BatchRange range{};
                    std::memcpy(range.rows, identity, sizeof identity);
                    range.first = p.first;
                    range.count = p.count;
                    range.box = p.box;
                    range.group = groups;
                    ranges[k] = range;
                    groups += (p.count + 63) / 64;
                }
                begin();
                std::vector<VkBufferCopy> copies;
                for (const Build& b : builds)
                    copies.push_back({VkDeviceSize(home[b.entry]) * 16, VkDeviceSize(b.store) * 16,
                                      VkDeviceSize(scene.blas[b.entry].vertices) * 16});
                vkCmdCopyBuffer(vk.cmd, clip.buffer, positions.buffer, unsigned(copies.size()), copies.data());
                if (!builds.empty()) {
                    const VkBufferCopy table_copy{0, 0, VkDeviceSize(builds.size()) * sizeof(BatchRange)};
                    vkCmdCopyBuffer(vk.cmd, table_host.buffer, table.buffer, 1, &table_copy);
                }
                R::BoxSpan span;
                for (const UnprojectPush& push : pushes) span.Add(push.box);
                const VkBufferCopy box_copy{span.Offset(24), span.Offset(24), span.Bytes(24)};
                const bool copy_boxes = device_box && box_copy.size != 0;
                if (copy_boxes) vkCmdCopyBuffer(vk.cmd, bounds_host.buffer, bounds_device.buffer, 1, &box_copy);
                memory(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
                vkCmdWriteTimestamp(vk.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, pool, 0);
                memory(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, ComputeStage,
                       VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
                vkCmdWriteTimestamp(vk.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, pool, 1);
                if (shape.unproject) {
                    const Pipeline& p = shape.batched ? batch : boxed;
                    const VkDescriptorBufferInfo infos[3] = {{positions.buffer, 0, VK_WHOLE_SIZE},
                                                             {bounds.buffer, 0, VK_WHOLE_SIZE},
                                                             {table.buffer, 0, VK_WHOLE_SIZE}};
                    VkWriteDescriptorSet writes[3];
                    for (unsigned w = 0; w < 3; ++w)
                        writes[w] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = w, .descriptorCount = 1,
                                     .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[w]};
                    vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.pipeline);
                    vk.push(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.layout, 0, shape.batched ? 3u : 2u, writes);
                    if (shape.batched) {
                        const std::uint32_t push[2] = {unsigned(builds.size()), 0};
                        vkCmdPushConstants(vk.cmd, p.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, push);
                        if (groups) vkCmdDispatch(vk.cmd, groups, 1, 1);
                    } else {
                        for (const UnprojectPush& push : pushes) {
                            vkCmdPushConstants(vk.cmd, p.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
                            vkCmdDispatch(vk.cmd, (push.count + 63) / 64, 1, 1);
                        }
                    }
                }
                vkCmdWriteTimestamp(vk.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, pool, 2);
                memory(ComputeStage, VK_ACCESS_SHADER_WRITE_BIT, BuildStage,
                       VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR |
                           VK_ACCESS_SHADER_READ_BIT);
                if (copy_boxes) {
                    memory(ComputeStage, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                    vkCmdCopyBuffer(vk.cmd, bounds_device.buffer, bounds_host.buffer, 1, &box_copy);
                    memory(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                           VK_ACCESS_HOST_READ_BIT);
                } else {
                    memory(ComputeStage, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
                }
                vkCmdWriteTimestamp(vk.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, pool, 3);
                if (shape.full && !r.full.empty())
                    vk.build(vk.cmd, unsigned(r.full.size()), r.full.data(), r.full_ranges.data());
                vkCmdWriteTimestamp(vk.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, pool, 4);
                if (shape.refit && !r.refit.empty())
                    vk.build(vk.cmd, unsigned(r.refit.size()), r.refit.data(), r.refit_ranges.data());
                memory(BuildStage, VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR, BuildStage,
                       VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
                vkCmdWriteTimestamp(vk.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, pool, 5);
                submit();
                if (shape.unproject && !no_box) {
                    const auto* got = static_cast<const std::uint32_t*>(bounds_host.data);
                    for (std::size_t k = 0; k < builds.size(); ++k) {
                        const Mesh& mesh = scene.meshes[builds[k].entry];
                        R::Box want{{1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}};
                        for (const Vec3& v : mesh.vertices) {
                            const Vec3 p = v + mesh.position;
                            const float axes[3] = {p.x, p.y, p.z};
                            for (int a = 0; a < 3; ++a) {
                                want.lo[a] = std::min(want.lo[a], axes[a]);
                                want.hi[a] = std::max(want.hi[a], axes[a]);
                            }
                        }
                        R::Box box;
                        const bool ok = R::BoxFromBits(got + k * 6, box) && box.lo == want.lo && box.hi == want.hi;
                        ++boxes_checked;
                        boxes_wrong += ok ? 0 : 1;
                    }
                }
                std::array<std::uint64_t, Stamps> t{};
                CHECK(vkGetQueryPoolResults(vk.device, pool, 0, Stamps, sizeof t, t.data(), sizeof(std::uint64_t),
                                            VK_QUERY_RESULT_64_BIT));
                const auto ms = [&](unsigned a, unsigned b) { return double((t[b] - t[a]) & vk.mask) * vk.period / 1e6; };
                if (f >= 3) samples.push_back({ms(0, 1), ms(1, 2), ms(2, 3), ms(3, 4), ms(4, 5), ms(0, 5)});
            }
            Parts p;
            double* fields[6] = {&p.lead, &p.unproject, &p.barriers, &p.full, &p.refit, &p.total};
            for (unsigned k = 0; k < 6; ++k) {
                std::vector<double> v;
                for (const auto& s : samples) v.push_back(s[k]);
                *fields[k] = Median(v);
            }
            return p;
        };
        const unsigned frames = arg(8, 40u);
        const Parts engine = run({true, true, true, false}, frames);
        std::printf("== Build pass [%s]: %u BLAS, %u triangles, BLAS memory %s, positions %s, indices %s, boxes %s; a frame %u full builds (%.0f triangles, cap %u), "
                    "%u refits (%.0f triangles), %u unproject dispatches over %.0f vertices\n",
                    place, n, scene.triangles, system_blas ? "system" : "device", system_all ? "system" : "device",
                    system_index ? "system" : "device", no_box ? "none" : device_box ? "device" : "host-visible", last_full,
                    last_full_triangles, full_cap, last_refit, last_refit_triangles, last_full + last_refit, last_vertices);
        const auto line = [](const char* name, const Parts& p) {
            std::printf("%s: total %.3f ms; lead barrier %.3f, unproject %.3f, barriers %.3f, full builds %.3f, refits %.3f\n",
                        name, p.total, p.lead, p.unproject, p.barriers, p.full, p.refit);
        };
        line("Engine shape, one dispatch per build", engine);
        const Parts batched = run({true, true, true, true}, frames);
        line("Engine shape, one batched dispatch", batched);
        const Parts unproject_alone = run({true, false, false, false}, frames);
        const Parts batched_alone = run({true, false, false, true}, frames);
        const Parts full_alone = run({false, true, false, false}, frames);
        const Parts refit_alone = run({false, false, true, false}, frames);
        const Parts empty = run({false, false, false, false}, frames);
        std::printf("Alone: unproject %.3f ms (one dispatch per build), %.3f ms (batched); full builds %.3f ms; refits %.3f ms; "
                    "empty pass %.3f ms\n",
                    unproject_alone.total, batched_alone.total, full_alone.total, refit_alone.total, empty.total);
        const double sum = unproject_alone.total + full_alone.total + refit_alone.total - 2 * empty.total;
        std::printf("Share of the engine-shape pass: unproject %.0f%%, full builds %.0f%%, refits %.0f%%, barriers and "
                    "serialisation %.3f ms\n",
                    100.0 * (unproject_alone.total - empty.total) / engine.total,
                    100.0 * (full_alone.total - empty.total) / engine.total,
                    100.0 * (refit_alone.total - empty.total) / engine.total, engine.total - sum);
        std::printf("Boxes read back from %s: %llu checked against the meshes, %llu wrong\n",
                    device_box ? "video memory through a copy" : "host-visible memory in place", boxes_checked,
                    boxes_wrong);
        return boxes_wrong ? 1 : 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "--refits") == 0) {
        const unsigned total = argc > 2 ? unsigned(std::strtoul(argv[2], nullptr, 10)) : 2600000u;
        const unsigned draws = argc > 3 ? unsigned(std::strtoul(argv[3], nullptr, 10)) : 480u;
        Scene scene{vk, MakeScene(total, draws)};
        scene.Create(Trace | Update);
        scene.Sizes(Trace | Update);
        scene.Allocate();
        scene.BuildAll(Trace | Update);
        for (const int percent : {100, 75, 50, 25, 10}) {
            std::vector<double> times;
            for (int i = 0; i < 9; ++i) times.push_back(scene.Refit(Trace | Update, true, percent));
            std::printf("%zu BLAS, %u triangles: refit %3d%% of them %.3f ms\n", scene.blas.size(), scene.triangles,
                        percent, Median(times));
        }
        return 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "--turn") == 0) {
        const unsigned total = argc > 2 ? unsigned(std::strtoul(argv[2], nullptr, 10)) : 2400000u;
        const float step = argc > 3 ? float(std::strtod(argv[3], nullptr)) : 6.0f;
        const unsigned evict_after = argc > 4 ? unsigned(std::strtoul(argv[4], nullptr, 10)) : 90u;
        std::vector<Mesh> meshes = MakeScene(total, total / 1875);
        std::vector<float> angle(meshes.size(), 0.0f);
        {
            std::mt19937 rng(11);
            std::uniform_real_distribution<float> turn(0.0f, 360.0f), reach(3.0f, 60.0f);
            for (std::size_t i = 1; i < meshes.size(); ++i) {
                angle[i] = turn(rng);
                const float r = reach(rng), a = angle[i] * 3.14159265f / 180.0f;
                meshes[i].position = {r * std::sin(a), meshes[i].position.y, r * std::cos(a)};
            }
        }
        Scene scene{vk, std::move(meshes)};
        scene.Create(Trace);
        scene.Allocate();
        const unsigned n = unsigned(scene.blas.size());
        std::vector<VkDeviceSize> scratch_at(n);
        {
            VkDeviceSize at = 0;
            for (unsigned i = 0; i < n; ++i) {
                scratch_at[i] = at;
                at += (std::max(scene.blas[i].scratch, scene.blas[i].update_scratch) + AsAlign - 1) & ~(AsAlign - 1);
            }
        }
        Tlas tlas = CreateTlas(vk, scene);
        const auto record_builds = [&](const std::vector<unsigned>& list) {
            if (list.empty()) return;
            std::vector<VkAccelerationStructureGeometryKHR> geometries;
            geometries.reserve(list.size());
            std::vector<VkAccelerationStructureBuildGeometryInfoKHR> infos;
            std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges;
            ranges.reserve(list.size());
            std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> pointers;
            for (unsigned i : list) {
                geometries.push_back(scene.Geometry(scene.blas[i]));
                VkAccelerationStructureBuildGeometryInfoKHR info{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
                    .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, .flags = Trace,
                    .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .dstAccelerationStructure = scene.blas[i].handle,
                    .geometryCount = 1, .pGeometries = &geometries.back()};
                info.scratchData.deviceAddress = scene.scratch.address + scratch_at[i];
                infos.push_back(info);
                ranges.push_back({scene.blas[i].triangles, 0, 0, 0});
                pointers.push_back(&ranges.back());
            }
            vk.build(vk.cmd, unsigned(infos.size()), infos.data(), pointers.data());
            vk.Barrier();
        };
        const auto record_tlas = [&](const std::vector<unsigned>& list, const Mat4& view) {
            auto* out = static_cast<VkAccelerationStructureInstanceKHR*>(tlas.instances.data);
            for (std::size_t k = 0; k < list.size(); ++k) {
                Mat4 model = Identity();
                model.at(0, 3) = scene.meshes[list[k]].position.x;
                model.at(1, 3) = scene.meshes[list[k]].position.y;
                model.at(2, 3) = scene.meshes[list[k]].position.z;
                const Mat4 m = view * model;
                VkAccelerationStructureInstanceKHR inst{};
                std::memcpy(inst.transform.matrix, m.m.data(), 12 * sizeof(float));
                inst.mask = 0xff;
                inst.accelerationStructureReference = scene.blas[list[k]].address;
                out[k] = inst;
            }
            VkAccelerationStructureGeometryKHR g{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
                .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR, .flags = VK_GEOMETRY_OPAQUE_BIT_KHR};
            g.geometry.instances = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
            g.geometry.instances.data.deviceAddress = tlas.instances.address;
            VkAccelerationStructureBuildGeometryInfoKHR info{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
                .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, .flags = Fast,
                .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .dstAccelerationStructure = tlas.handle,
                .geometryCount = 1, .pGeometries = &g};
            info.scratchData.deviceAddress = tlas.scratch.address;
            VkAccelerationStructureBuildRangeInfoKHR range{unsigned(list.size()), 0, 0, 0};
            const VkAccelerationStructureBuildRangeInfoKHR* pointer = &range;
            vk.build(vk.cmd, 1, &info, &pointer);
            vk.Barrier();
        };
        const unsigned frames = unsigned(2.0f * 360.0f / step);
        std::printf("== Turn: %u triangles in %u meshes around the camera, %.1f degrees a frame, %u frames, "
                    "unseen meshes leave after %u frames\n", scene.triangles, n, step, frames, evict_after);
        struct Result { std::vector<double> ms; std::vector<unsigned> built; std::vector<unsigned> added; unsigned gone = 0; };
        enum Mode { Draws, World, Persistent };
        std::vector<Vulkan::RtRules::Box> boxes(n);
        for (unsigned i = 0; i < n; ++i) {
            auto& box = boxes[i];
            box.lo = {1e30f, 1e30f, 1e30f};
            box.hi = {-1e30f, -1e30f, -1e30f};
            for (const Vec3& v : scene.meshes[i].vertices) {
                const Vec3 w = v + scene.meshes[i].position;
                const float p[3] = {w.x, w.y, w.z};
                for (int a = 0; a < 3; ++a) {
                    box.lo[a] = std::min(box.lo[a], p[a]);
                    box.hi[a] = std::max(box.hi[a], p[a]);
                }
            }
        }
        const float fy = 1.0f / std::tan(0.5f * 0.87f);
        const std::array<float, 4> turn_proj{fy * H / W, fy, 1.0f, -0.1f};
        const auto run = [&](Mode mode) {
            const bool from_draws = mode != World;
            Result result;
            std::vector<int> last_seen(n, -1000000);
            std::vector<int> gone(n, -1);
            std::vector<bool> built(n, false);
            if (!from_draws) {
                std::vector<unsigned> all(n);
                for (unsigned i = 0; i < n; ++i) all[i] = i;
                vk.Begin();
                record_builds(all);
                vk.Stamp(0); vk.Stamp(1);
                vk.End();
            }
            for (unsigned f = 0; f < frames; ++f) {
                const float yaw = float(f) * step;
                const float y = yaw * 3.14159265f / 180.0f;
                const Mat4 view = LookTo({0, 1.6f, 0}, {std::sin(y), -0.1f, std::cos(y)});
                std::vector<unsigned> visible, fresh, scene_list;
                for (unsigned i = 0; i < n; ++i) {
                    float d = std::fmod(std::fabs(angle[i] - std::fmod(yaw, 360.0f)), 360.0f);
                    if (d > 180.0f) d = 360.0f - d;
                    if (i == 0 || d <= 50.0f) visible.push_back(i);
                }
                if (from_draws) {
                    for (unsigned i : visible) {
                        if (!built[i]) { fresh.push_back(i); built[i] = true; }
                        last_seen[i] = int(f);
                    }
                    for (unsigned i = 0; i < n; ++i) {
                        if ((mode == Draws || scene.meshes[i].skinned) && built[i] && int(f) - last_seen[i] > int(evict_after))
                            built[i] = false;
                    }
                    scene_list = visible;
                    if (mode == Persistent) {
                        namespace R = Vulkan::RtRules;
                        std::array<float, 12> rows{};
                        std::memcpy(rows.data(), view.m.data(), sizeof(rows));
                        const float eye[3] = {0, 1.6f, 0};
                        std::vector<R::Caster> casters;
                        for (unsigned i = 0; i < n; ++i) {
                            if (!built[i] || last_seen[i] == int(f) || scene.meshes[i].skinned ||
                                !R::RecentCaster(std::uint64_t(f + 1), std::uint64_t(last_seen[i] + 1)) ||
                                R::Hidden(std::uint64_t(last_seen[i] + 1), std::uint64_t(gone[i] + 1))) {
                                continue;
                            }
                            const float distance = R::BoxDistance(boxes[i], eye);
                            const auto kind = R::ClassifyUndrawn(R::OutsideFrustum(boxes[i], rows, turn_proj), distance,
                                                                 R::ShadowReachMeters);
                            if (kind == R::Undrawn::Add) {
                                casters.push_back({i, distance});
                            } else if (kind == R::Undrawn::Gone) {
                                gone[i] = int(f);
                                ++result.gone;
                            }
                        }
                        R::KeepNearest(casters, 8192 - visible.size());
                        for (const auto& caster : casters) scene_list.push_back(caster.id);
                        result.added.push_back(unsigned(casters.size()));
                    }
                } else {
                    scene_list.resize(n);
                    for (unsigned i = 0; i < n; ++i) scene_list[i] = i;
                }
                vk.Begin();
                vk.Stamp(0);
                record_builds(fresh);
                record_tlas(scene_list, view);
                vk.Stamp(1);
                result.ms.push_back(vk.End());
                result.built.push_back(unsigned(fresh.size()));
            }
            return result;
        };
        const auto report = [](const char* name, Result r) {
            const double mean = std::accumulate(r.ms.begin(), r.ms.end(), 0.0) / double(r.ms.size());
            std::vector<double> sorted = r.ms;
            std::sort(sorted.begin(), sorted.end());
            const double p95 = sorted[sorted.size() * 95 / 100], max = sorted.back();
            const unsigned max_built = *std::max_element(r.built.begin(), r.built.end());
            const double mean_built = std::accumulate(r.built.begin(), r.built.end(), 0.0) / double(r.built.size());
            std::printf("Turn, %s: GPU %.3f ms a frame, p95 %.3f, max %.3f; new BLAS %.1f a frame, max %u\n", name, mean, p95,
                        max, mean_built, max_built);
        };
        report("scene from this frame's draws", run(Draws));
        report("scene from the loaded world", run(World));
        const Result kept = run(Persistent);
        report("persistent scene, still meshes kept, undrawn ones outside the view within 40 m added", kept);
        const double mean_added = std::accumulate(kept.added.begin(), kept.added.end(), 0.0) / double(kept.added.size());
        std::printf("Turn, persistent scene: %.1f casters outside the view added a frame, max %u; %u marked gone\n",
                    mean_added, *std::max_element(kept.added.begin(), kept.added.end()), kept.gone);
        return 0;
    }
    if (argc > 1 && (std::strcmp(argv[1], "--speed") == 0 || std::strcmp(argv[1], "--lamps") == 0 ||
                     std::strcmp(argv[1], "--lamp-casters") == 0 || std::strcmp(argv[1], "--lamp-still") == 0)) {
        const bool lamps_only = std::strcmp(argv[1], "--lamps") == 0;
        const bool still_only = std::strcmp(argv[1], "--lamp-still") == 0;
        const bool casters_only = std::strcmp(argv[1], "--lamp-casters") == 0 || still_only;
        const unsigned total = argc > 2 ? unsigned(std::strtoul(argv[2], nullptr, 10)) : 1500000u;
        Scene scene{vk, MakeScene(total, total / 1875)};
        scene.Create(Trace | Update);
        scene.Allocate();
        scene.BuildAll(Trace | Update);
        const unsigned n = unsigned(scene.blas.size());
        std::printf("== Speed: %u triangles in %u BLAS\n", scene.triangles, n);
        struct Variant { const char* name; VkBuildAccelerationStructureFlagsKHR flags; bool doubled; };
        const std::array<Variant, 3> variants{{{"TLAS fast build", Fast, false},
                                               {"TLAS fast trace", Trace, false},
                                               {"TLAS fast build, every mesh twice", Fast, true}}};
        const auto make_tlas = [&](unsigned count, VkBuildAccelerationStructureFlagsKHR flags) {
            Tlas t;
            t.count = count;
            t.instances = vk.MakeBuffer(count * sizeof(VkAccelerationStructureInstanceKHR),
                                        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, true);
            VkAccelerationStructureGeometryKHR g{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
                .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR, .flags = VK_GEOMETRY_OPAQUE_BIT_KHR};
            g.geometry.instances = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
            VkAccelerationStructureBuildGeometryInfoKHR info{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
                .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, .flags = flags,
                .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .geometryCount = 1, .pGeometries = &g};
            VkAccelerationStructureBuildSizesInfoKHR s{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
            vk.sizes(vk.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, &t.count, &s);
            t.storage = vk.MakeBuffer(s.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, false);
            t.scratch = vk.MakeBuffer(s.buildScratchSize + AsAlign, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
            VkAccelerationStructureCreateInfoKHR ci{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
                .buffer = t.storage.buffer, .size = s.accelerationStructureSize, .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR};
            CHECK(vk.create_as(vk.device, &ci, nullptr, &t.handle));
            return t;
        };
        const auto build_tlas = [&](Tlas& t, const Mat4& view, VkBuildAccelerationStructureFlagsKHR flags, bool doubled) {
            auto* out = static_cast<VkAccelerationStructureInstanceKHR*>(t.instances.data);
            for (unsigned copy = 0; copy < (doubled ? 2u : 1u); ++copy) {
                for (unsigned i = 0; i < n; ++i) {
                    Mat4 model = Identity();
                    model.at(0, 3) = scene.meshes[i].position.x;
                    model.at(1, 3) = scene.meshes[i].position.y;
                    model.at(2, 3) = scene.meshes[i].position.z;
                    const Mat4 m = view * model;
                    VkAccelerationStructureInstanceKHR inst{};
                    std::memcpy(inst.transform.matrix, m.m.data(), 12 * sizeof(float));
                    inst.mask = doubled ? (copy ? 2 : 1) : 3;
                    inst.accelerationStructureReference = scene.blas[i].address;
                    out[copy * n + i] = inst;
                }
            }
            VkAccelerationStructureGeometryKHR g{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
                .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR, .flags = VK_GEOMETRY_OPAQUE_BIT_KHR};
            g.geometry.instances = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
            g.geometry.instances.data.deviceAddress = t.instances.address;
            VkAccelerationStructureBuildGeometryInfoKHR info{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
                .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, .flags = flags,
                .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .dstAccelerationStructure = t.handle,
                .geometryCount = 1, .pGeometries = &g};
            info.scratchData.deviceAddress = t.scratch.address;
            VkAccelerationStructureBuildRangeInfoKHR range{doubled ? 2 * n : n, 0, 0, 0};
            const VkAccelerationStructureBuildRangeInfoKHR* pointer = &range;
            vk.Begin();
            vk.Stamp(0);
            vk.build(vk.cmd, 1, &info, &pointer);
            vk.Stamp(1);
            vk.Barrier();
            return vk.End();
        };
        struct LampPush {
            unsigned first_light = 0, frame = 0;
            float width = W, height = H, length = 0, thickness = 0, strength = 1, fade_start = 60, fade_end = 100;
            unsigned count = 1, steps = 0;
            float bias = 0.02f;
            std::array<int, 4> rect{};
        };
        static_assert(sizeof(LampPush) == 64);
        Pipeline lamp = vk.MakePipeline({VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                         VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                         VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                         VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                         VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
                                        64, POINT_SHADOW_RAY_COMP, sizeof(POINT_SHADOW_RAY_COMP),
                                        VK_PIPELINE_CREATE_DISPATCH_BASE_BIT);
        Buffer lights = vk.MakeBuffer(64 * 1024 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
        Image zero_image = vk.MakeImage(W, H, VK_FORMAT_B10G11R11_UFLOAT_PACK32);
        std::array<Image, 2> history{vk.MakeImage(W, H, VK_FORMAT_R16G16B16A16_SFLOAT),
                                     vk.MakeImage(W, H, VK_FORMAT_R16G16B16A16_SFLOAT)};
        std::array<Image, 4> lamp_images{};
        for (auto& image : lamp_images) image = vk.MakeImage(W, H, VK_FORMAT_B10G11R11_UFLOAT_PACK32);
        vk.Begin();
        for (auto& image : lamp_images) vk.ToGeneral(image.image);
        vk.ToGeneral(zero_image.image);
        for (auto& image : history) vk.ToGeneral(image.image);
        {
            VkClearColorValue zero{};
            const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(vk.cmd, zero_image.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
        }
        vk.Stamp(0); vk.Stamp(1);
        vk.End();
        if (lamps_only) {
            const Views views = MakeViews(cameras[0][0], cameras[0][1], sun);
            Tlas tlas = make_tlas(n, Trace);
            build_tlas(tlas, views.view, Trace, false);
            lab.Prepare(tlas.handle, views);
            auto* words = static_cast<float*>(lights.data);
            for (int r = 0; r < 4; ++r)
                for (int k = 0; k < 4; ++k) words[r * 4 + k] = views.inv_proj.at(r, k);
            std::mt19937 rng(5);
            std::uniform_real_distribution<float> across(-14.0f, 14.0f), deep(2.0f, 70.0f), up(0.3f, 6.0f);
            const std::array<unsigned, 3> counts{10, 100, 300};
            std::array<std::array<double, 5>, 3> ms{};
            for (std::size_t c = 0; c < counts.size(); ++c) {
                std::vector<std::array<int, 4>> rects;
                unsigned used = 16;
                const float radius = 6.0f;
                while (rects.size() < counts[c]) {
                    const Vec3 world{across(rng), up(rng), deep(rng)};
                    Vec3 v{};
                    for (int r = 0; r < 3; ++r) {
                        const float value = views.view.at(r, 0) * world.x + views.view.at(r, 1) * world.y +
                                            views.view.at(r, 2) * world.z + views.view.at(r, 3);
                        (r == 0 ? v.x : r == 1 ? v.y : v.z) = value;
                    }
                    if (v.z - radius <= 0.1f) continue;
                    float x0 = float(W), y0 = float(H), x1 = 0, y1 = 0;
                    for (int k = 0; k < 8; ++k) {
                        const Vec3 corner{v.x + (k & 1 ? radius : -radius), v.y + (k & 2 ? radius : -radius),
                                          v.z + (k & 4 ? radius : -radius)};
                        const float px = (views.proj.at(0, 0) * corner.x / corner.z * 0.5f + 0.5f) * W;
                        const float py = (0.5f - views.proj.at(1, 1) * corner.y / corner.z * 0.5f) * H;
                        x0 = std::min(x0, px); x1 = std::max(x1, px);
                        y0 = std::min(y0, py); y1 = std::max(y1, py);
                    }
                    const std::array<int, 4> rect{std::clamp(int(x0), 0, int(W)), std::clamp(int(y0), 0, int(H)),
                                                  std::clamp(int(x1) + 1, 0, int(W)), std::clamp(int(y1) + 1, 0, int(H))};
                    if (rect[0] >= rect[2] || rect[1] >= rect[3]) continue;
                    const std::array<float, 16> light{v.x, v.y, v.z, 1.0f / (radius * radius), 1.0f, 0.8f, 0.6f};
                    std::memcpy(words + used, light.data(), sizeof(light));
                    used += 16;
                    rects.push_back(rect);
                }
                const unsigned table = used;
                for (std::size_t t = 0; t < rects.size(); ++t) {
                    const std::array<std::uint32_t, 8> row{unsigned(rects[t][0]), unsigned(rects[t][1]), unsigned(rects[t][2]),
                                                           unsigned(rects[t][3]), 16u + unsigned(t) * 16u, 1u, 0u, 0u};
                    std::memcpy(words + used, row.data(), sizeof(row));
                    used += 8;
                }
                const auto run = [&](std::size_t batch, unsigned pick) {
                    vk.Begin();
                    VkClearColorValue one{};
                    one.float32[0] = one.float32[1] = one.float32[2] = 1.0f;
                    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                    vkCmdClearColorImage(vk.cmd, lamp_images[0].image, VK_IMAGE_LAYOUT_GENERAL, &one, 1, &range);
                    vkCmdClearColorImage(vk.cmd, lamp_images[2].image, VK_IMAGE_LAYOUT_GENERAL, &one, 1, &range);
                    vk.Barrier();
                    VkDescriptorBufferInfo data{lights.buffer, 0, (used + 32) * 4};
                    VkDescriptorImageInfo depth{vk.sampler, lab.depth.view, VK_IMAGE_LAYOUT_GENERAL};
                    std::array<VkDescriptorImageInfo, 4> images{};
                    for (int k = 0; k < 4; ++k) images[k] = {{}, lamp_images[k].view, VK_IMAGE_LAYOUT_GENERAL};
                    VkWriteDescriptorSetAccelerationStructureKHR as{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
                        .accelerationStructureCount = 1, .pAccelerationStructures = &tlas.handle};
                    VkDescriptorImageInfo history_prev{{}, history[1].view, VK_IMAGE_LAYOUT_GENERAL};
                    VkDescriptorImageInfo history_cur{{}, history[0].view, VK_IMAGE_LAYOUT_GENERAL};
                    std::array<VkWriteDescriptorSet, 9> writes{};
                    for (unsigned k = 0; k < 9; ++k) writes[k] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = k, .descriptorCount = 1};
                    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; writes[0].pBufferInfo = &data;
                    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; writes[1].pImageInfo = &depth;
                    for (int k = 0; k < 4; ++k) { writes[2 + k].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; writes[2 + k].pImageInfo = &images[k]; }
                    writes[6].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR; writes[6].pNext = &as;
                    writes[7].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; writes[7].pImageInfo = &history_prev;
                    writes[8].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; writes[8].pImageInfo = &history_cur;
                    vk.Stamp(0);
                    for (std::size_t start = 0; start < rects.size(); start += batch) {
                        const std::size_t end = std::min(rects.size(), start + batch);
                        const VkImageCopy region{.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .extent = {W, H, 1}};
                        vkCmdCopyImage(vk.cmd, zero_image.image, VK_IMAGE_LAYOUT_GENERAL, lamp_images[1].image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
                        vkCmdCopyImage(vk.cmd, zero_image.image, VK_IMAGE_LAYOUT_GENERAL, lamp_images[3].image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
                        vk.Barrier();
                        std::array<int, 4> covered{int(W), int(H), 0, 0};
                        for (std::size_t t = start; t < end; ++t) {
                            covered = {std::min(covered[0], rects[t][0]), std::min(covered[1], rects[t][1]),
                                       std::max(covered[2], rects[t][2]), std::max(covered[3], rects[t][3])};
                        }
                        LampPush push;
                        push.first_light = table + unsigned(start) * 8;
                        push.count = unsigned(end - start);
                        push.rect = covered;
                        push.steps = pick;
                        vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, lamp.pipeline);
                        vk.push(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, lamp.layout, 0, 9, writes.data());
                        vkCmdPushConstants(vk.cmd, lamp.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
                        const unsigned gx0 = unsigned(covered[0]) / 8, gy0 = unsigned(covered[1]) / 8;
                        const unsigned gx1 = (unsigned(covered[2]) + 7) / 8, gy1 = (unsigned(covered[3]) + 7) / 8;
                        vkCmdDispatchBase(vk.cmd, gx0, gy0, 0, gx1 - gx0, gy1 - gy0, 1);
                        vk.Barrier();
                    }
                    vk.Stamp(1);
                    vk.Barrier();
                    return vk.End();
                };
                const std::array<std::pair<std::size_t, unsigned>, 5> modes{{{4, 1}, {rects.size(), 1}, {rects.size(), 2}, {rects.size(), 0},
                                                                             {rects.size(), Vulkan::PathLight::PathLampKeep}}};
                for (std::size_t m = 0; m < modes.size(); ++m) {
                    std::vector<double> samples;
                    for (int i = 0; i < 11; ++i) samples.push_back(run(modes[m].first, modes[m].second));
                    ms[c][m] = Median(samples);
                }
            }
            std::printf("%-58s %9s %9s %9s\n", "Lamp pass GPU ms, 1920x1080, lights:", "10", "100", "300");
            const std::array<const char*, 5> names{"before: batches of 4 lights, strongest + 1 sampled",
                                                   "one batch, strongest + 1 sampled",
                                                   "after: one batch, strongest 2 + 1 sampled",
                                                   "one batch, every light traced (exact)",
                                                   "one batch, strongest 3 + 1 sampled (path traced)"};
            for (std::size_t m = 0; m < names.size(); ++m) {
                std::printf("%-58s %9.3f %9.3f %9.3f\n", names[m], ms[0][m], ms[1][m], ms[2][m]);
            }
            vk.destroy_as(vk.device, tlas.handle, nullptr);
            vk.Free(tlas.instances); vk.Free(tlas.storage); vk.Free(tlas.scratch);
            return 0;
        }
        const auto decode = [](std::uint32_t v) {
            const unsigned e = (v >> 6) & 31u, m = v & 63u;
            return e == 0 ? float(m) / 64.0f * std::ldexp(1.0f, -14) : std::ldexp(1.0f + float(m) / 64.0f, int(e) - 15);
        };
        if (casters_only) {
            const Views views = MakeViews({0, 3, -2}, {0, -0.8f, 1}, sun);
            const auto to_view = [&](Vec3 world) {
                Vec3 v{};
                for (int r = 0; r < 3; ++r) {
                    const float value = views.view.at(r, 0) * world.x + views.view.at(r, 1) * world.y +
                                        views.view.at(r, 2) * world.z + views.view.at(r, 3);
                    (r == 0 ? v.x : r == 1 ? v.y : v.z) = value;
                }
                return v;
            };
            std::vector<Mesh> parts(3);
            parts[0] = Box({40, 0.1f, 40}, 12);
            parts[0].position = {0, -0.1f, 4};
            parts[1] = Box({0.5f, 1.8f, 0.5f}, 12);
            parts[1].position = {1.5f, 0, 4};
            const std::array<float, 5> blades{-0.24f, -0.12f, 0.0f, 0.12f, 0.24f};
            for (const float x : blades) AddGrid(parts[2], {x - 0.03f, 0, 0}, {0.06f, 0, 0}, {0, 0.6f, 0}, 1);
            parts[2].position = {0, 0, 3};
            Scene casters{vk, std::move(parts)};
            casters.Create(Trace);
            casters.Allocate();
            casters.BuildAll(Trace);
            Tlas tlas = CreateTlas(vk, casters);
            const auto load = [&](std::initializer_list<std::array<unsigned, 2>> instances) {
                auto* out = static_cast<VkAccelerationStructureInstanceKHR*>(tlas.instances.data);
                tlas.count = 0;
                for (const auto& [mesh, mask] : instances) {
                    Mat4 model = Identity();
                    model.at(0, 3) = casters.meshes[mesh].position.x;
                    model.at(1, 3) = casters.meshes[mesh].position.y;
                    model.at(2, 3) = casters.meshes[mesh].position.z;
                    const Mat4 m = views.view * model;
                    VkAccelerationStructureInstanceKHR inst{};
                    std::memcpy(inst.transform.matrix, m.m.data(), 12 * sizeof(float));
                    inst.mask = mask;
                    inst.accelerationStructureReference = casters.blas[mesh].address;
                    out[tlas.count++] = inst;
                }
                BuildTlas(vk, tlas, casters, views.view, false);
            };
            auto* words = static_cast<float*>(lights.data);
            for (int r = 0; r < 4; ++r)
                for (int k = 0; k < 4; ++k) words[r * 4 + k] = views.inv_proj.at(r, k);
            const auto place = [&](const std::vector<Vec3>& lamps) {
                unsigned used = 16;
                for (const Vec3& world : lamps) {
                    const Vec3 v = to_view(world);
                    const std::array<float, 16> light{v.x, v.y, v.z, 1.0f / 36.0f, 1.0f, 0.8f, 0.6f};
                    std::memcpy(words + used, light.data(), sizeof(light));
                    used += 16;
                }
                const std::array<std::uint32_t, 8> row{0u, 0u, W, H, 16u, unsigned(lamps.size()), 0u, 0u};
                std::memcpy(words + used, row.data(), sizeof(row));
                return used;
            };
            const std::uint32_t cut_mask = 0xffu & ~(4u | 8u);
            const VkSpecializationMapEntry mask_entry{0, 0, sizeof(cut_mask)};
            const VkSpecializationInfo mask_info{1, &mask_entry, sizeof(cut_mask), &cut_mask};
            const Pipeline lamp_cut = vk.MakePipeline({VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                                       VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                                       VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                                       VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                                       VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
                                                      64, POINT_SHADOW_RAY_COMP, sizeof(POINT_SHADOW_RAY_COMP),
                                                      VK_PIPELINE_CREATE_DISPATCH_BASE_BIT, &mask_info);
            const auto shade = [&](const Pipeline& pipe, unsigned table, unsigned pick, unsigned frame = 0) {
                vk.Begin();
                VkClearColorValue one{}, zero{};
                one.float32[0] = one.float32[1] = one.float32[2] = 1.0f;
                const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                for (int k = 0; k < 4; ++k)
                    vkCmdClearColorImage(vk.cmd, lamp_images[k].image, VK_IMAGE_LAYOUT_GENERAL, k % 2 ? &zero : &one, 1, &range);
                vk.Barrier();
                VkDescriptorBufferInfo data{lights.buffer, 0, VkDeviceSize(table + 40) * 4};
                VkDescriptorImageInfo depth{vk.sampler, lab.depth.view, VK_IMAGE_LAYOUT_GENERAL};
                std::array<VkDescriptorImageInfo, 4> images{};
                for (int k = 0; k < 4; ++k) images[k] = {{}, lamp_images[k].view, VK_IMAGE_LAYOUT_GENERAL};
                VkWriteDescriptorSetAccelerationStructureKHR as{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
                    .accelerationStructureCount = 1, .pAccelerationStructures = &tlas.handle};
                VkDescriptorImageInfo history_prev{{}, history[1].view, VK_IMAGE_LAYOUT_GENERAL};
                VkDescriptorImageInfo history_cur{{}, history[0].view, VK_IMAGE_LAYOUT_GENERAL};
                std::array<VkWriteDescriptorSet, 9> writes{};
                for (unsigned k = 0; k < 9; ++k) writes[k] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = k, .descriptorCount = 1};
                writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; writes[0].pBufferInfo = &data;
                writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; writes[1].pImageInfo = &depth;
                for (int k = 0; k < 4; ++k) { writes[2 + k].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; writes[2 + k].pImageInfo = &images[k]; }
                writes[6].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR; writes[6].pNext = &as;
                writes[7].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; writes[7].pImageInfo = &history_prev;
                writes[8].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; writes[8].pImageInfo = &history_cur;
                LampPush push;
                push.first_light = table;
                push.thickness = 0.6f;
                push.bias = 0.03f;
                push.steps = pick;
                push.frame = frame;
                push.rect = {0, 0, int(W), int(H)};
                vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe.pipeline);
                vk.push(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe.layout, 0, 9, writes.data());
                vkCmdPushConstants(vk.cmd, pipe.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
                vk.Stamp(0);
                vkCmdDispatch(vk.cmd, (W + 7) / 8, (H + 7) / 8, 1);
                vk.Stamp(1);
                vk.Barrier();
                return vk.End();
            };
            const auto scales = [&] {
                const auto raw = lab.Read(lamp_images[0], VK_FORMAT_R32_SFLOAT);
                std::vector<float> out(raw.size());
                for (std::size_t k = 0; k < raw.size(); ++k) {
                    std::uint32_t bits;
                    std::memcpy(&bits, &raw[k], 4);
                    out[k] = decode(bits);
                }
                return out;
            };
            const auto sample = [&](const std::vector<float>& image, const std::vector<Vec3>& points) {
                double sum = 0;
                unsigned count = 0;
                for (const Vec3& world : points) {
                    const Vec3 v = to_view(world);
                    const int px = int((views.proj.at(0, 0) * v.x / v.z * 0.5f + 0.5f) * W);
                    const int py = int((0.5f - views.proj.at(1, 1) * v.y / v.z * 0.5f) * H);
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx, ++count)
                            sum += image[std::size_t(std::clamp(py + dy, 0, int(H) - 1)) * W + std::size_t(std::clamp(px + dx, 0, int(W) - 1))];
                }
                return sum / count;
            };
            bool all = true;
            const auto verdict = [&](bool ok) { all = all && ok; return ok ? "PASS" : "FAIL"; };
            if (still_only) {
                constexpr unsigned GameWeightBit = 0x40000000u;
                const auto halton = [](unsigned i, unsigned base) {
                    float f = 1.0f, r = 0.0f;
                    for (; i > 0; i /= base) {
                        f /= float(base);
                        r += f * float(i % base);
                    }
                    return r;
                };
                const auto jittered = [&](float jx, float jy) {
                    Views v = views;
                    v.proj.at(0, 2) = 2.0f * jx / float(W);
                    v.proj.at(1, 2) = -2.0f * jy / float(H);
                    v.inv_proj = Inverse(v.proj);
                    return v;
                };
                constexpr unsigned HistoryWords = 30;
                const auto frame = [&](unsigned table, unsigned steps, unsigned flags, unsigned f, unsigned pattern,
                                       const Views& now, const Mat4& last_proj) {
                    const unsigned history_at = table + 8;
                    auto* block = reinterpret_cast<std::uint32_t*>(words) + history_at;
                    for (int r = 0; r < 4; ++r)
                        for (int k = 0; k < 4; ++k) words[r * 4 + k] = now.inv_proj.at(r, k);
                    block[0] = flags;
                    block[1] = f;
                    const std::array<float, 12> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
                    std::memcpy(block + 2, identity.data(), sizeof(identity));
                    std::memcpy(block + 14, last_proj.m.data(), 64);
                    vk.Begin();
                    VkClearColorValue one{}, zero{};
                    one.float32[0] = one.float32[1] = one.float32[2] = 1.0f;
                    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                    for (int k = 0; k < 4; ++k)
                        vkCmdClearColorImage(vk.cmd, lamp_images[k].image, VK_IMAGE_LAYOUT_GENERAL, k % 2 ? &zero : &one, 1, &range);
                    vkCmdClearColorImage(vk.cmd, history[f & 1u].image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
                    vk.Barrier();
                    VkDescriptorBufferInfo data{lights.buffer, 0, VkDeviceSize(history_at + HistoryWords + 2) * 4};
                    VkDescriptorImageInfo depth{vk.sampler, lab.depth.view, VK_IMAGE_LAYOUT_GENERAL};
                    std::array<VkDescriptorImageInfo, 4> images{};
                    for (int k = 0; k < 4; ++k) images[k] = {{}, lamp_images[k].view, VK_IMAGE_LAYOUT_GENERAL};
                    VkWriteDescriptorSetAccelerationStructureKHR as{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
                        .accelerationStructureCount = 1, .pAccelerationStructures = &tlas.handle};
                    VkDescriptorImageInfo history_prev{{}, history[(f + 1u) & 1u].view, VK_IMAGE_LAYOUT_GENERAL};
                    VkDescriptorImageInfo history_cur{{}, history[f & 1u].view, VK_IMAGE_LAYOUT_GENERAL};
                    std::array<VkWriteDescriptorSet, 9> writes{};
                    for (unsigned k = 0; k < 9; ++k) writes[k] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = k, .descriptorCount = 1};
                    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; writes[0].pBufferInfo = &data;
                    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; writes[1].pImageInfo = &depth;
                    for (int k = 0; k < 4; ++k) { writes[2 + k].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; writes[2 + k].pImageInfo = &images[k]; }
                    writes[6].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR; writes[6].pNext = &as;
                    writes[7].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; writes[7].pImageInfo = &history_prev;
                    writes[8].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; writes[8].pImageInfo = &history_cur;
                    LampPush push;
                    push.first_light = table;
                    push.thickness = 0.6f;
                    push.bias = 0.03f;
                    push.steps = steps;
                    push.frame = pattern;
                    std::memcpy(&push.length, &history_at, 4);
                    push.rect = {0, 0, int(W), int(H)};
                    vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, lamp.pipeline);
                    vk.push(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, lamp.layout, 0, 9, writes.data());
                    vkCmdPushConstants(vk.cmd, lamp.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
                    vk.Stamp(0);
                    vkCmdDispatch(vk.cmd, (W + 7) / 8, (H + 7) / 8, 1);
                    vk.Stamp(1);
                    vk.Barrier();
                    return vk.End();
                };
                load({{0, 2}, {1, 2}, {2, 2}});
                std::vector<Vec3> ring;
                for (unsigned i = 0; i < StillLamps; ++i) {
                    const float a = 0.4f + 6.2831853f * float(i) / float(StillLamps);
                    ring.push_back({1.5f + 2.2f * std::cos(a), 0.9f + 0.15f * float(i % 3), 3.6f + 2.2f * std::sin(a)});
                }
                const unsigned ring_table = place(ring);
                struct Mode { const char* name; unsigned steps, flags; };
                const auto rt = Vulkan::PathLight::LampTraceFor(false, StillGamePick);
                const auto pt_soft = Vulkan::PathLight::LampTraceFor(true, StillGamePick, true);
                const auto pt_hard = Vulkan::PathLight::LampTraceFor(true, StillGamePick, false);
                const auto pt_fast = Vulkan::PathLight::LampTraceFor(true, StillGamePick, true, Vulkan::PathLight::QualityFast);
                const auto flags_for = [](const Vulkan::PathLight::LampTrace& t) { return 2u | (t.every_frame ? EveryFrameFlag : 0u); };
                const std::array<Mode, 4> modes{{
                    {"ray traced", Vulkan::PathLight::LampSteps(rt) | GameWeightBit, flags_for(rt)},
                    {"path traced, soft lamps", Vulkan::PathLight::LampSteps(pt_soft) | GameWeightBit | DirectStepsBit, flags_for(pt_soft)},
                    {"path traced, hard lamps", Vulkan::PathLight::LampSteps(pt_hard) | GameWeightBit | DirectStepsBit, flags_for(pt_hard)},
                    {"path traced, Fast", Vulkan::PathLight::LampSteps(pt_fast) | GameWeightBit | DirectStepsBit, flags_for(pt_fast)},
                }};
                struct Still { double step = 0, flicker = 0, ms = 0; };
                const auto run_still = [&](const Mode& mode, bool jitter, bool moving_pattern) {
                    const std::size_t pixels = std::size_t(W) * H;
                    std::vector<float> prev(pixels, 1.0f), sum(pixels, 0.0f), worst(pixels, 0.0f), lowest(pixels, 1.0f);
                    std::vector<float> dmin(pixels, 1e30f), dmax(pixels, -1e30f), depth;
                    std::vector<double> ms;
                    Mat4 last = views.proj;
                    for (unsigned f = 0; f < StillFrames; ++f) {
                        const float jx = jitter ? halton(f + 1, 2) - 0.5f : 0.0f;
                        const float jy = jitter ? halton(f + 1, 3) - 0.5f : 0.0f;
                        const Views now = jittered(jx, jy);
                        if (jitter || f == 0) {
                            vk.Begin();
                            lab.LayOut();
                            vk.Barrier();
                            lab.Lab1(tlas.handle, lab.depth, now.inv_proj, W, H, {0, 0, 1, 1}, true);
                            vk.Stamp(0); vk.Stamp(1);
                            vk.End();
                            depth = lab.Read(lab.depth, VK_FORMAT_R32_SFLOAT);
                        }
                        ms.push_back(frame(ring_table, mode.steps, mode.flags | (f == 0 ? 0u : 1u), f, moving_pattern ? f : 0u, now, last));
                        last = now.proj;
                        const auto value = scales();
                        for (std::size_t k = 0; k < pixels; ++k) {
                            dmin[k] = std::min(dmin[k], depth[k]);
                            dmax[k] = std::max(dmax[k], depth[k]);
                            lowest[k] = std::min(lowest[k], value[k]);
                            if (f >= StillWarmFrames) {
                                const float d = std::abs(value[k] - prev[k]);
                                sum[k] += d;
                                worst[k] = std::max(worst[k], d);
                            }
                        }
                        prev = value;
                    }
                    Still out;
                    std::size_t region = 0, flickering = 0;
                    double total = 0;
                    for (std::size_t k = 0; k < pixels; ++k) {
                        if (!(dmin[k] > 0.0f) || !(dmax[k] < 1.0f) || dmax[k] - dmin[k] > 0.01f * std::abs(dmax[k]) ||
                            !(lowest[k] < 0.98f)) {
                            continue;
                        }
                        ++region;
                        total += sum[k] / float(StillFrames - StillWarmFrames);
                        flickering += worst[k] > StillFlickerStep ? 1u : 0u;
                    }
                    out.step = region ? total / double(region) : 0.0;
                    out.flicker = region ? 100.0 * double(flickering) / double(region) : 0.0;
                    out.ms = Median(ms);
                    return out;
                };
                std::printf("Still camera, %u lamps around the pillar, %u frames (the first %u not counted), 1920x1080:\n",
                            StillLamps, StillFrames, StillWarmFrames);
                std::printf("%-29s %-34s %12s %13s %9s\n", "", "", "mean change", "flicker px %", "GPU ms");
                for (const Mode& mode : modes) {
                    const Still fixed = run_still(mode, false, false);
                    const Still moving = run_still(mode, false, true);
                    const Still dlss = run_still(mode, true, true);
                    std::printf("     %-24s %-34s %12.5f %13.3f %9.3f\n", mode.name, "still, sample pattern fixed",
                                fixed.step, fixed.flicker, fixed.ms);
                    std::printf("     %-24s %-34s %12.5f %13.3f %9.3f\n", "", "still, sample pattern each frame",
                                moving.step, moving.flicker, moving.ms);
                    const bool ok = dlss.step < StillMaxChange && dlss.flicker < StillMaxFlicker &&
                                    moving.step < StillMaxChange && moving.flicker < StillMaxFlicker;
                    std::printf("%s %-24s %-34s %12.5f %13.3f %9.3f (want both under %.4f and %.2f%%)\n", verdict(ok), "",
                                "still, upscaler jitter", dlss.step, dlss.flicker, dlss.ms, StillMaxChange, StillMaxFlicker);
                    std::vector<double> warm;
                    for (unsigned f = 0; f < StillFrames; ++f)
                        warm.push_back(frame(ring_table, mode.steps, mode.flags | (f == 0 ? 0u : 1u), f, f, views, views.proj));
                    std::printf("     %-24s %-34s %12s %13s %9.3f\n", "", "dispatches back to back, no readback", "", "",
                                Median(warm));
                }
                const std::vector<Vec3> left_floor{{0.7f, 0, 4}, {0.3f, 0, 4}, {0.7f, 0, 4.1f}};
                const std::vector<Vec3> right_floor{{2.3f, 0, 4}, {2.7f, 0, 4}, {2.3f, 0, 4.1f}};
                load({{0, 2}, {1, 2}});
                lab.Prepare(tlas.handle, views);
                for (const Mode& mode : modes) {
                    const unsigned left = place({{0.9f, 1.2f, 4}});
                    for (unsigned f = 0; f < 24; ++f) frame(left, mode.steps, mode.flags | (f == 0 ? 0u : 1u), f, f, views, views.proj);
                    const unsigned right = place({{2.1f, 1.2f, 4}});
                    unsigned followed = 0;
                    for (unsigned f = 24; f < 24 + StillFollowFrames && followed == 0; ++f) {
                        frame(right, mode.steps, mode.flags | 1u, f, f, views, views.proj);
                        const auto value = scales();
                        if (sample(value, left_floor) < 0.5 && sample(value, right_floor) > 0.9) followed = f - 23;
                    }
                    const unsigned allowed = StillFollowFrames;
                    std::printf("%s %s: the torch moves across the pillar after 24 still frames, the shadow follows in %u "
                                "frame%s (want 1 to %u)\n", verdict(followed != 0 && followed <= allowed), mode.name,
                                followed, followed == 1 ? "" : "s", allowed);
                }
                vk.destroy_as(vk.device, tlas.handle, nullptr);
                vk.Free(tlas.instances); vk.Free(tlas.storage); vk.Free(tlas.scratch);
                return all ? 0 : 1;
            }
            const std::vector<Vec3> behind_solid{{2.5f, 0, 4}, {3, 0, 4}, {2.5f, 0, 3.9f}};
            const std::vector<Vec3> beside{{-2.5f, 0, 4}, {-3, 0, 4}, {-2.5f, 0, 3.9f}};
            std::vector<Vec3> behind_thin;
            for (const float x : blades) behind_thin.push_back({1.6f * x, 0, 2.4f});
            const Vec3 lamp_at{0, 1, 4};
            const unsigned one_lamp = place({lamp_at});
            load({{0, 2}});
            lab.Prepare(tlas.handle, views);
            shade(lamp, one_lamp, 0);
            const auto bare = scales();
            const float lowest = *std::min_element(bare.begin(), bare.end());
            std::printf("%s case 3: floor without casters, lowest lamp scale %.3f (want > 0.98)\n", verdict(lowest > 0.98f), lowest);
            for (const unsigned caster_mask : {2u, 8u}) {
                load({{0u, 2u}, {1u, caster_mask}});
                for (const bool cut : {false, true}) {
                    shade(cut ? lamp_cut : lamp, one_lamp, 0);
                    const double s = sample(scales(), behind_solid);
                    const bool dark = !(cut && caster_mask == 8u);
                    std::printf("%s case 4: caster instance mask %u, RAY_MASK 0x%02x, scale behind it %.3f (want %s)\n",
                                verdict(dark ? s < 0.5 : s > 0.9), caster_mask, cut ? cut_mask : 0xffu, s,
                                dark ? "< 0.5" : "> 0.9");
                }
            }
            load({{0, 2}, {1, 2}});
            lab.Prepare(tlas.handle, views);
            constexpr unsigned GameWeight = 0x40000000u;
            const std::vector<Vec3> right_floor{{2.3f, 0, 4}, {2.7f, 0, 4}, {2.3f, 0, 4.1f}};
            const std::vector<Vec3> left_floor{{0.7f, 0, 4}, {0.3f, 0, 4}, {0.7f, 0, 4.1f}};
            const unsigned torch_left = place({{0.9f, 1.2f, 4}});
            shade(lamp, torch_left, 2u | GameWeight);
            const auto held_left = scales();
            const double lr = sample(held_left, right_floor), ll = sample(held_left, left_floor);
            std::printf("%s case 5a: torch held left of the pillar, floor right of it %.3f (want < 0.5), left %.3f (want > 0.9)\n",
                        verdict(lr < 0.5 && ll > 0.9), lr, ll);
            const unsigned torch_right = place({{2.1f, 1.2f, 4}});
            shade(lamp, torch_right, 2u | GameWeight);
            const auto held_right = scales();
            const double rr = sample(held_right, right_floor), rl = sample(held_right, left_floor);
            std::printf("%s case 5b: torch moved right of the pillar, the shadow follows: floor left %.3f (want < 0.5), right %.3f (want > 0.9)\n",
                        verdict(rl < 0.5 && rr > 0.9), rl, rr);
            place({lamp_at});
            load({{0, 2}, {1, 2}, {2, 2}});
            lab.Prepare(tlas.handle, views);
            load({{0, 2}, {1, 2}});
            shade(lamp, one_lamp, 0);
            const auto lit = scales();
            const double shadowed = sample(lit, behind_solid), open = sample(lit, beside), fringe = sample(lit, behind_thin);
            std::printf("%s case 1: solid caster in the ray scene, scale behind it %.3f (want < 0.5), beside it %.3f (want > 0.9)\n",
                        verdict(shadowed < 0.5 && open > 0.9), shadowed, open);
            std::printf("%s case 2: thin caster only in depth, scale behind it %.3f (want < 0.5, needs the screen-space march)\n",
                        verdict(fringe < 0.5), fringe);
            const auto penumbra = [&](const std::vector<float>& image) {
                unsigned soft_steps = 0;
                for (float z = PenumbraFrom; z < PenumbraTo; z += PenumbraStep) {
                    const Vec3 v = to_view({PenumbraX, 0, z});
                    const int px = int((views.proj.at(0, 0) * v.x / v.z * 0.5f + 0.5f) * W);
                    const int py = int((0.5f - views.proj.at(1, 1) * v.y / v.z * 0.5f) * H);
                    const float value = image[std::size_t(std::clamp(py, 0, int(H) - 1)) * W + std::size_t(std::clamp(px, 0, int(W) - 1))];
                    soft_steps += value > PenumbraLow && value < PenumbraHigh ? 1u : 0u;
                }
                return double(soft_steps) * PenumbraStep;
            };
            const unsigned soft_steps =
                Vulkan::PathLight::LampSteps(Vulkan::PathLight::LampTraceFor(true, 0u)) | DirectStepsBit;
            const unsigned hard_steps =
                Vulkan::PathLight::LampSteps(Vulkan::PathLight::LampTraceFor(false, 0u));
            std::vector<double> hard_ms, soft_ms;
            for (int i = 0; i < 9; ++i) hard_ms.push_back(shade(lamp, one_lamp, hard_steps));
            const double hard_width = penumbra(scales());
            std::vector<float> soft_sum(std::size_t(W) * H, 0.0f);
            for (unsigned f = 0; f < PenumbraFrames; ++f) {
                soft_ms.push_back(shade(lamp, one_lamp, soft_steps, f));
                const auto one = scales();
                for (std::size_t k = 0; k < one.size(); ++k) soft_sum[k] += one[k] / float(PenumbraFrames);
            }
            const double soft_width = penumbra(soft_sum);
            std::printf("%s case 6: lamp penumbra across the pillar's shadow, ray traced %.1f cm, path traced soft lamps "
                        "%.1f cm over %u frames (want at least %.0f cm and %.0fx ray traced)\n",
                        verdict(soft_width >= PenumbraMinMetres && soft_width >= PenumbraMinRatio * std::max(hard_width, double(PenumbraStep))),
                        hard_width * 100.0, soft_width * 100.0, PenumbraFrames, PenumbraMinMetres * 100.0, PenumbraMinRatio);
            std::printf("Lamp shadow cost, one lamp, 1920x1080: hard %.3f ms, soft %.3f ms a dispatch\n", Median(hard_ms),
                        Median(soft_ms));
            std::printf("%-44s %9s %9s %9s\n", "Lamp casters GPU ms per dispatch, 1920x1080:", "1", "4", "16");
            const std::array<unsigned, 3> counts{1, 4, 16};
            for (const unsigned pick : {0u, 2u, Vulkan::PathLight::PathLampKeep}) {
                std::array<double, 3> ms{};
                for (std::size_t c = 0; c < counts.size(); ++c) {
                    std::vector<Vec3> lamps;
                    for (unsigned i = 0; i < counts[c]; ++i) {
                        const float a = 0.3f + 6.2831853f * float(i) / float(counts[c]);
                        lamps.push_back({2.5f * std::cos(a), 1.0f, 4.0f + 2.5f * std::sin(a)});
                    }
                    const unsigned table = place(lamps);
                    std::vector<double> samples;
                    for (int i = 0; i < 9; ++i) samples.push_back(shade(lamp, table, pick));
                    ms[c] = Median(samples);
                }
                std::printf("%-44s %9.3f %9.3f %9.3f\n",
                            pick == 0 ? "every light traced (exact)"
                                      : pick == 2 ? "strongest 2 + 1 sampled" : "strongest 3 + 1 sampled (path traced)",
                            ms[0], ms[1], ms[2]);
            }
            vk.destroy_as(vk.device, tlas.handle, nullptr);
            vk.Free(tlas.instances); vk.Free(tlas.storage); vk.Free(tlas.scratch);
            return all ? 0 : 1;
        }
        std::vector<std::array<double, 3>> lamp_ms(variants.size()), sun_ms(variants.size());
        std::array<double, 3> per_tile_ms{}, pick_ms{}, reuse_ms{}, reuse_error{};
        std::array<std::array<double, 2>, 3> pick_error{};
        std::array<std::array<double, 3>, QualityRows.size()> quality_lamp_ms{};
        std::array<std::array<double, 3>, 2> quality_sun_ms{};
        std::vector<double> tlas_ms(variants.size());
        double lit_sum = 0;
        unsigned tile_sum = 0;
        for (std::size_t cam = 0; cam < cameras.size(); ++cam) {
            const Views views = MakeViews(cameras[cam][0], cameras[cam][1], sun);
            std::vector<LampPush> tiles;
            auto* words = static_cast<float*>(lights.data);
            for (int r = 0; r < 4; ++r)
                for (int k = 0; k < 4; ++k) words[r * 4 + k] = views.inv_proj.at(r, k);
            unsigned used = 16;
            const float radius = 9.0f;
            for (float z = 2.0f; z < 100.0f; z += 6.5f) {
                for (const float x : {-7.0f, 7.0f, 0.0f}) {
                    if (x == 0.0f && int(z) % 3 != 0) continue;
                    const Vec3 world{x, x == 0.0f ? 1.2f : 3.5f, z + (x > 0 ? 3.0f : 0.0f)};
                    Vec3 v{};
                    for (int r = 0; r < 3; ++r) {
                        const float value = views.view.at(r, 0) * world.x + views.view.at(r, 1) * world.y +
                                            views.view.at(r, 2) * world.z + views.view.at(r, 3);
                        (r == 0 ? v.x : r == 1 ? v.y : v.z) = value;
                    }
                    if (v.z < -radius) continue;
                    float x0 = 0, y0 = 0, x1 = float(W), y1 = float(H);
                    if (v.z - radius > 0.1f) {
                        x0 = float(W); y0 = float(H); x1 = 0; y1 = 0;
                        for (int c = 0; c < 8; ++c) {
                            const Vec3 corner{v.x + (c & 1 ? radius : -radius), v.y + (c & 2 ? radius : -radius),
                                              v.z + (c & 4 ? radius : -radius)};
                            const float nx = views.proj.at(0, 0) * corner.x / corner.z;
                            const float ny = views.proj.at(1, 1) * corner.y / corner.z;
                            const float px = (nx * 0.5f + 0.5f) * W, py = (0.5f - ny * 0.5f) * H;
                            x0 = std::min(x0, px); x1 = std::max(x1, px);
                            y0 = std::min(y0, py); y1 = std::max(y1, py);
                        }
                    }
                    LampPush push;
                    push.rect = {std::clamp(int(x0), 0, int(W)), std::clamp(int(y0), 0, int(H)),
                                 std::clamp(int(x1) + 1, 0, int(W)), std::clamp(int(y1) + 1, 0, int(H))};
                    if (push.rect[0] >= push.rect[2] || push.rect[1] >= push.rect[3]) continue;
                    push.first_light = used;
                    const std::array<float, 16> light{v.x, v.y, v.z, 1.0f / (radius * radius), 1.0f, 0.8f, 0.6f};
                    std::memcpy(words + used, light.data(), sizeof(light));
                    used += 16;
                    tiles.push_back(push);
                }
            }
            tile_sum += unsigned(tiles.size());
            const unsigned table = used;
            std::array<int, 4> covered{int(W), int(H), 0, 0};
            for (const LampPush& tile : tiles) {
                const std::array<std::uint32_t, 8> row{unsigned(tile.rect[0]), unsigned(tile.rect[1]), unsigned(tile.rect[2]),
                                                       unsigned(tile.rect[3]), tile.first_light, 1u, 0u, 0u};
                std::memcpy(words + used, row.data(), sizeof(row));
                used += 8;
                covered = {std::min(covered[0], tile.rect[0]), std::min(covered[1], tile.rect[1]),
                           std::max(covered[2], tile.rect[2]), std::max(covered[3], tile.rect[3])};
            }
            for (std::size_t at = 0; at < variants.size(); ++at) {
                const Variant& variant = variants[at];
                Tlas tlas = make_tlas(variant.doubled ? 2 * n : n, variant.flags);
                std::vector<double> builds;
                for (int i = 0; i < 9; ++i) builds.push_back(build_tlas(tlas, views.view, variant.flags, variant.doubled));
                tlas_ms[at] += Median(builds) / cameras.size();
                if (at == 0) {
                    lab.Prepare(tlas.handle, views);
                }
                std::vector<double> sun_samples, lamp_samples;
                for (int i = 0; i < 15; ++i) {
                    vk.Begin();
                    vk.Stamp(0);
                    RtPush p;
                    p.rays = 2;
                    lab.Rt(tlas.handle, p);
                    vk.Stamp(1);
                    vk.Barrier();
                    sun_samples.push_back(vk.End());
                }
                const unsigned history_at = used;
                const auto run_lamps = [&](bool per_tile, unsigned pick = 0, unsigned frame = 0, int parity = -1,
                                           unsigned extra_flags = 0) {
                    if (parity >= 0) {
                        auto* block = reinterpret_cast<std::uint32_t*>(words) + history_at;
                        block[0] = (frame == 0 ? 2u : 3u) | extra_flags;
                        block[1] = frame;
                        const std::array<float, 12> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
                        std::memcpy(block + 2, identity.data(), sizeof(identity));
                        std::memcpy(block + 14, views.proj.m.data(), 64);
                    }
                    vk.Begin();
                    VkClearColorValue one{};
                    one.float32[0] = one.float32[1] = one.float32[2] = 1.0f;
                    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                    vkCmdClearColorImage(vk.cmd, lamp_images[0].image, VK_IMAGE_LAYOUT_GENERAL, &one, 1, &range);
                    vkCmdClearColorImage(vk.cmd, lamp_images[2].image, VK_IMAGE_LAYOUT_GENERAL, &one, 1, &range);
                    vk.Barrier();
                    VkDescriptorBufferInfo data{lights.buffer, 0, (used + 32) * 4};
                    VkDescriptorImageInfo depth{vk.sampler, lab.depth.view, VK_IMAGE_LAYOUT_GENERAL};
                    std::array<VkDescriptorImageInfo, 4> images{};
                    for (int k = 0; k < 4; ++k) images[k] = {{}, lamp_images[k].view, VK_IMAGE_LAYOUT_GENERAL};
                    VkWriteDescriptorSetAccelerationStructureKHR as{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
                        .accelerationStructureCount = 1, .pAccelerationStructures = &tlas.handle};
                    const int cur_history = parity < 0 ? 0 : parity;
                    VkDescriptorImageInfo history_prev{{}, history[cur_history ^ 1].view, VK_IMAGE_LAYOUT_GENERAL};
                    VkDescriptorImageInfo history_cur{{}, history[cur_history].view, VK_IMAGE_LAYOUT_GENERAL};
                    std::array<VkWriteDescriptorSet, 9> writes{};
                    for (unsigned k = 0; k < 9; ++k) writes[k] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = k, .descriptorCount = 1};
                    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; writes[0].pBufferInfo = &data;
                    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; writes[1].pImageInfo = &depth;
                    for (int k = 0; k < 4; ++k) { writes[2 + k].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; writes[2 + k].pImageInfo = &images[k]; }
                    writes[6].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR; writes[6].pNext = &as;
                    writes[7].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; writes[7].pImageInfo = &history_prev;
                    writes[8].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; writes[8].pImageInfo = &history_cur;
                    const auto snapshot = [&](std::array<int, 4> r) {
                        const VkImageCopy region{.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffset = {r[0], r[1], 0},
                            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffset = {r[0], r[1], 0},
                            .extent = {unsigned(r[2] - r[0]), unsigned(r[3] - r[1]), 1}};
                        vkCmdCopyImage(vk.cmd, zero_image.image, VK_IMAGE_LAYOUT_GENERAL, lamp_images[1].image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
                        vkCmdCopyImage(vk.cmd, zero_image.image, VK_IMAGE_LAYOUT_GENERAL, lamp_images[3].image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
                        vk.Barrier();
                    };
                    const auto dispatch = [&](LampPush push) {
                        vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, lamp.pipeline);
                        vk.push(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, lamp.layout, 0, 9, writes.data());
                        vkCmdPushConstants(vk.cmd, lamp.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
                        const unsigned gx0 = unsigned(push.rect[0]) / 8, gy0 = unsigned(push.rect[1]) / 8;
                        const unsigned gx1 = (unsigned(push.rect[2]) + 7) / 8, gy1 = (unsigned(push.rect[3]) + 7) / 8;
                        vkCmdDispatchBase(vk.cmd, gx0, gy0, 0, gx1 - gx0, gy1 - gy0, 1);
                        vk.Barrier();
                    };
                    vk.Stamp(0);
                    if (parity >= 0) {
                        VkClearColorValue zero{};
                        vkCmdClearColorImage(vk.cmd, history[cur_history].image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
                        vk.Barrier();
                    }
                    if (per_tile) {
                        for (std::size_t t = 0; t < tiles.size(); ++t) {
                            snapshot(tiles[t].rect);
                            LampPush push = tiles[t];
                            push.first_light = table + unsigned(t) * 8;
                            push.count = 1;
                            dispatch(push);
                        }
                    } else if (!tiles.empty()) {
                        snapshot({0, 0, int(W), int(H)});
                        LampPush push = tiles[0];
                        push.first_light = table;
                        push.count = unsigned(tiles.size());
                        push.rect = covered;
                        push.steps = pick;
                        push.frame = frame;
                        if (parity >= 0) std::memcpy(&push.length, &history_at, 4);
                        dispatch(push);
                    }
                    vk.Stamp(1);
                    vk.Barrier();
                    return vk.End();
                };
                if (at == 1) {
                    std::vector<double> per_tile;
                    for (int i = 0; i < 15; ++i) per_tile.push_back(run_lamps(true));
                    per_tile_ms[cam] = Median(per_tile);
                    const auto lamp_values = [&] {
                        const auto raw = lab.Read(lamp_images[0], VK_FORMAT_R32_SFLOAT);
                        std::vector<float> out(raw.size());
                        for (std::size_t k = 0; k < raw.size(); ++k) {
                            std::uint32_t bits;
                            std::memcpy(&bits, &raw[k], 4);
                            out[k] = decode(bits);
                        }
                        return out;
                    };
                    run_lamps(false);
                    const auto exact = lamp_values();
                    std::vector<double> picked;
                    for (int i = 0; i < 15; ++i) picked.push_back(run_lamps(false, 1, unsigned(i)));
                    pick_ms[cam] = Median(picked);
                    std::vector<float> average(exact.size(), 0.0f);
                    double one_frame = 0, sixteen = 0;
                    for (unsigned f = 0; f < 16; ++f) {
                        run_lamps(false, 1, f);
                        const auto one = lamp_values();
                        for (std::size_t k = 0; k < one.size(); ++k) {
                            average[k] += one[k] / 16.0f;
                            if (f == 0) one_frame += std::abs(double(one[k]) - exact[k]);
                        }
                    }
                    for (std::size_t k = 0; k < exact.size(); ++k) sixteen += std::abs(double(average[k]) - exact[k]);
                    pick_error[cam] = {one_frame / double(exact.size()), sixteen / double(exact.size())};
                    std::vector<double> reused;
                    std::vector<float> reuse_average(exact.size(), 0.0f);
                    for (unsigned f = 0; f < 24; ++f) {
                        const double ms = run_lamps(false, 1, f, int(f & 1u));
                        if (f >= 8) reused.push_back(ms);
                        if (f >= 8) {
                            const auto one = lamp_values();
                            for (std::size_t k = 0; k < one.size(); ++k) reuse_average[k] += one[k] / 16.0f;
                        }
                    }
                    reuse_ms[cam] = Median(reused);
                    const auto mean_light = [&](unsigned steps) {
                        run_lamps(false, steps);
                        const auto values = lamp_values();
                        double sum = 0;
                        for (const float v : values) sum += v;
                        return sum / double(values.size());
                    };
                    auto* rows = reinterpret_cast<std::uint32_t*>(words) + table;
                    const double rt_only = mean_light(0);
                    for (std::size_t t = 0; t < tiles.size(); t += 2) rows[t * 8 + 6] = 1u;
                    const double rt_list = mean_light(0);
                    const double path = mean_light(DirectStepsBit);
                    const auto fast = Vulkan::PathLight::LampTraceFor(true, StillGamePick, true, Vulkan::PathLight::QualityFast);
                    const double rt_list_fast = mean_light(Vulkan::PathLight::LampSteps(fast));
                    const double path_fast = mean_light(Vulkan::PathLight::LampSteps(fast) | DirectStepsBit);
                    for (std::size_t t = 0; t < tiles.size(); t += 2) rows[t * 8 + 6] = 0u;
                    const double gain = path - rt_list;
                    const double gain_fast = path_fast - rt_list_fast;
                    std::printf("Path tracing A/B Fast (LANTERN_RT_PATH_QUALITY=0), lamp-lit camera %u: mean light %.4f ray "
                                "traced with the list, %.4f path traced (+%.4f)\n",
                                unsigned(cam), rt_list_fast, path_fast, gain_fast);
                    if (!(gain_fast > PathAbMinGain)) {
                        std::printf("FAIL: Fast path tracing does not change a lamp-lit picture clearly (needs +%.3f)\n",
                                    PathAbMinGain);
                        return 1;
                    }
                    std::printf("Path tracing A/B, lamp-lit camera %u: mean light %.4f ray traced only, %.4f with half "
                                "the lamps from the game's list, %.4f with path traced direct light (+%.4f)\n",
                                unsigned(cam), rt_only, rt_list, path, gain);
                    if (!(gain > PathAbMinGain) || std::abs(rt_list - rt_only) > 1e-6) {
                        std::printf("FAIL: path traced direct light does not change a lamp-lit picture clearly "
                                    "(needs +%.3f), or the list changed the ray traced picture\n", PathAbMinGain);
                        return 1;
                    }
                    const auto ray_traced = Vulkan::PathLight::LampTraceFor(false, GameLampPick);
                    const auto path_traced = Vulkan::PathLight::LampTraceFor(true, GameLampPick, false, Vulkan::PathLight::QualityHigh);
                    run_lamps(false, ray_traced.pick, 0);
                    const auto rt_shadows = lamp_values();
                    double rt_error = 0;
                    for (std::size_t k = 0; k < exact.size(); ++k) rt_error += std::abs(double(rt_shadows[k]) - exact[k]);
                    rt_error /= double(exact.size());
                    for (unsigned f = 0; f < PathShadowFrames; ++f) {
                        run_lamps(false, path_traced.pick | DirectStepsBit, f, int(f & 1u), EveryFrameFlag);
                    }
                    const auto pt_shadows = lamp_values();
                    double pt_error = 0, rt_vs_pt = 0;
                    for (std::size_t k = 0; k < exact.size(); ++k) {
                        pt_error += std::abs(double(pt_shadows[k]) - exact[k]);
                        rt_vs_pt += std::abs(double(pt_shadows[k]) - rt_shadows[k]);
                    }
                    pt_error /= double(exact.size());
                    rt_vs_pt /= double(exact.size());
                    std::printf("Path tracing A/B lamp shadows, camera %u: path traced High, strongest %u lamps and one picked "
                                "every frame, blended over %u frames, mean error %.5f against every lamp traced (ray "
                                "traced pick in one frame %.5f), %.4f mean difference from the ray traced pick\n",
                                unsigned(cam), path_traced.pick, PathShadowFrames, pt_error, rt_error, rt_vs_pt);
                    if (!(pt_error < PathShadowExactTolerance) || !(pt_error < rt_error) ||
                        !(rt_vs_pt > PathShadowMinDifference) || !path_traced.every_frame || ray_traced.every_frame) {
                        std::printf("FAIL: path traced lamp shadows are not every frame, not within %.4f of every lamp "
                                    "traced and nearer to it than ray tracing, or do not differ from ray tracing by %.3f\n",
                                    PathShadowExactTolerance, PathShadowMinDifference);
                        return 1;
                    }
                    double reuse_sum = 0;
                    for (std::size_t k = 0; k < exact.size(); ++k) reuse_sum += std::abs(double(reuse_average[k]) - exact[k]);
                    reuse_error[cam] = reuse_sum / double(exact.size());
                    for (auto& row : quality_lamp_ms) row[cam] = 1e30;
                    for (auto& row : quality_sun_ms) row[cam] = 1e30;
                    for (unsigned round = 0; round < QualityRounds; ++round) {
                        for (std::size_t k = 0; k < QualityRows.size(); ++k) {
                            const auto trace = QualityTrace(k);
                            const unsigned steps = Vulkan::PathLight::LampSteps(trace) | (QualityRows[k].direct ? DirectStepsBit : 0u);
                            std::vector<double> frames;
                            for (unsigned f = 0; f < 24; ++f) {
                                const double ms = run_lamps(false, steps, f, int(f & 1u), trace.every_frame ? EveryFrameFlag : 0u);
                                if (f >= 8) frames.push_back(ms);
                            }
                            quality_lamp_ms[k][cam] = std::min(quality_lamp_ms[k][cam], Median(frames));
                        }
                        for (std::size_t k = 0; k < 2; ++k) {
                            std::vector<double> samples;
                            for (int i = 0; i < 15; ++i) {
                                vk.Begin();
                                vk.Stamp(0);
                                RtPush p;
                                p.rays = k == 0 ? Vulkan::PathLight::PathSunRays : Vulkan::PathLight::PathSunRaysMore;
                                lab.Rt(tlas.handle, p);
                                vk.Stamp(1);
                                vk.Barrier();
                                samples.push_back(vk.End());
                            }
                            quality_sun_ms[k][cam] = std::min(quality_sun_ms[k][cam], Median(samples));
                        }
                    }
                }
                for (int i = 0; i < 15; ++i) lamp_samples.push_back(run_lamps(false));
                sun_ms[at][cam] = Median(sun_samples);
                lamp_ms[at][cam] = Median(lamp_samples);
                if (at == 0) {
                    const auto out = lab.Read(lamp_images[0], VK_FORMAT_R32_SFLOAT);
                    double lit = 0;
                    for (const float f : out) {
                        std::uint32_t bits;
                        std::memcpy(&bits, &f, 4);
                        lit += decode(bits);
                    }
                    lit_sum += lit / double(out.size()) / cameras.size();
                }
                vk.destroy_as(vk.device, tlas.handle, nullptr);
                vk.Free(tlas.instances); vk.Free(tlas.storage); vk.Free(tlas.scratch);
            }
        }
        std::printf("%u lamp tiles over %zu cameras, mean lamp light kept %.4f\n", tile_sum, cameras.size(), lit_sum);
        std::printf("Lamps on the fast-trace TLAS, a snapshot, dispatch and barriers per tile: %.3f %.3f %.3f ms\n",
                    per_tile_ms[0], per_tile_ms[1], per_tile_ms[2]);
        std::printf("Lamps, strongest lamp plus one picked by weight: %.3f %.3f %.3f ms; mean error against every lamp "
                    "%.4f %.4f %.4f in one frame, %.4f %.4f %.4f over 16 frames\n",
                    pick_ms[0], pick_ms[1], pick_ms[2], pick_error[0][0], pick_error[1][0], pick_error[2][0],
                    pick_error[0][1], pick_error[1][1], pick_error[2][1]);
        std::printf("Lamps, picked, reusing still 8x8 blocks (still camera, frames 8-23): %.3f %.3f %.3f ms; mean error "
                    "against every lamp over 16 frames %.4f %.4f %.4f\n",
                    reuse_ms[0], reuse_ms[1], reuse_ms[2], reuse_error[0], reuse_error[1], reuse_error[2]);
        std::printf("Path tracing quality, lamp pass on the fast-trace TLAS, still camera, frames 8-23, fastest of 5 rounds, GPU ms on the "
                    "three cameras:\n");
        for (std::size_t k = 0; k < QualityRows.size(); ++k) {
            std::printf("  %-52s %6.3f %6.3f %6.3f  mean %6.3f\n", QualityRows[k].name, quality_lamp_ms[k][0],
                        quality_lamp_ms[k][1], quality_lamp_ms[k][2],
                        (quality_lamp_ms[k][0] + quality_lamp_ms[k][1] + quality_lamp_ms[k][2]) / 3.0);
        }
        for (std::size_t k = 0; k < 2; ++k) {
            std::printf("  %-52s %6.3f %6.3f %6.3f  mean %6.3f\n",
                        k == 0 ? "sun, 2 rays a pixel (ray traced, Fast)" : "sun, 4 rays a pixel (High)",
                        quality_sun_ms[k][0], quality_sun_ms[k][1], quality_sun_ms[k][2],
                        (quality_sun_ms[k][0] + quality_sun_ms[k][1] + quality_sun_ms[k][2]) / 3.0);
        }
        std::printf("%-36s %9s %21s %21s\n", "", "TLAS ms", "sun 2 rays ms", "lamp rays ms");
        for (std::size_t at = 0; at < variants.size(); ++at) {
            std::printf("%-36s %9.3f   %5.3f %5.3f %5.3f   %5.3f %5.3f %5.3f\n", variants[at].name, tlas_ms[at],
                        sun_ms[at][0], sun_ms[at][1], sun_ms[at][2], lamp_ms[at][0], lamp_ms[at][1], lamp_ms[at][2]);
        }
        return 0;
    }
    for (const auto [total, draws] : std::array<std::array<unsigned, 2>, 3>{{{500000, 400}, {1500000, 800}, {4000000, 1200}}}) {
        Scene scene{vk, MakeScene(total, draws)};
        scene.Create(Trace | Update);
        std::printf("\n== Scene: %u triangles in %zu BLAS\n", scene.triangles, scene.blas.size());
        const auto report_builds = [&](const char* name, VkBuildAccelerationStructureFlagsKHR flags) {
            scene.Sizes(flags);
            scene.Allocate();
            std::vector<double> times;
            for (int i = 0; i < 5; ++i) times.push_back(scene.BuildAll(flags));
            std::printf("All BLAS %-22s build %8.2f ms, %7.1f MB, scratch %7.1f MB\n", name, Median(times),
                        double(scene.total_bytes) / 1048576.0, double(scene.total_scratch) / 1048576.0);
        };
        report_builds("fast build", Fast);
        report_builds("fast trace", Trace);
        report_builds("fast build + update", Fast | Update);
        {
            std::vector<double> refit, rebuild;
            for (int i = 0; i < 9; ++i) refit.push_back(scene.Refit(Fast | Update, true));
            for (int i = 0; i < 9; ++i) rebuild.push_back(scene.Refit(Fast | Update, false));
            std::printf("6 characters, 180k triangles: refit %.3f ms, rebuild %.3f ms\n", Median(refit), Median(rebuild));
        }
        for (const bool fast_blas : {false, true}) {
            const VkBuildAccelerationStructureFlagsKHR flags = fast_blas ? Fast : Trace;
            scene.Sizes(flags);
            scene.Allocate();
            scene.BuildAll(flags);
            Tlas tlas = CreateTlas(vk, scene);
            std::array<double, 5> sums{};
            std::array<Metric, 6> metrics{};
            double tlas_ms = 0;
            for (std::size_t cam = 0; cam < cameras.size(); ++cam) {
                const Views views = MakeViews(cameras[cam][0], cameras[cam][1], sun);
                std::vector<double> times;
                for (int i = 0; i < 9; ++i) times.push_back(BuildTlas(vk, tlas, scene, views.view, true));
                tlas_ms += Median(times) / cameras.size();
                lab.Prepare(tlas.handle, views);
                const auto depth = lab.Read(lab.depth, VK_FORMAT_R32_SFLOAT);
                if (fast_blas) continue;
                const auto covered = std::count_if(depth.begin(), depth.end(), [](float d) { return d < 1.0f; });
                if (covered < depth.size() / 4) {
                    std::fprintf(stderr, "camera %zu sees geometry in only %lld pixels\n", cam, (long long)covered);
                    return 1;
                }
                std::vector<float> truth(W * H, 0.0f);
                for (unsigned frame = 0; frame < 64; ++frame) {
                    vk.Begin();
                    RtPush p;
                    p.frame = frame;
                    p.rays = 16;
                    lab.Rt(tlas.handle, p);
                    vk.Barrier();
                    vk.Stamp(0); vk.Stamp(1);
                    vk.End();
                    const auto one = lab.Read(lab.raw, VK_FORMAT_R8_UNORM);
                    for (std::size_t i = 0; i < truth.size(); ++i) truth[i] += one[i] / 64.0f;
                }
                const auto timed = [&](auto&& body) {
                    std::vector<double> samples;
                    for (int i = 0; i < 16; ++i) {
                        vk.Begin();
                        vk.Stamp(0);
                        body();
                        vk.Stamp(1);
                        vk.Barrier();
                        samples.push_back(vk.End());
                    }
                    return Median(samples);
                };
                const auto add = [&](Metric& into, const Metric& m) {
                    into.mean += m.mean / cameras.size(); into.off10 += m.off10 / cameras.size();
                    into.off25 += m.off25 / cameras.size(); into.signed_bias += m.signed_bias / cameras.size();
                };
                vk.Begin(); lab.ClearShadow(); vk.Stamp(0); vk.Stamp(1); vk.End();
                sums[0] += timed([&] { lab.Pcss({}); }) / cameras.size();
                vk.Begin(); lab.ClearShadow(); vk.Stamp(0); vk.Stamp(1); vk.End();
                vk.Begin(); lab.Pcss({}); vk.Barrier(); vk.Stamp(0); vk.Stamp(1); vk.End();
                const auto pcss = lab.Read(lab.shadow, VK_FORMAT_R8G8B8A8_UNORM);
                add(metrics[0], Compare(truth, pcss, depth));
                unsigned at = 1;
                std::vector<float> rt_best;
                for (unsigned rays : {1u, 2u, 4u, 8u}) {
                    RtPush p;
                    p.rays = rays;
                    sums[at] += timed([&] { lab.Rt(tlas.handle, p); }) / cameras.size();
                    vk.Begin(); lab.Rt(tlas.handle, p); vk.Barrier(); vk.Stamp(0); vk.Stamp(1); vk.End();
                    vk.Begin(); lab.ClearShadow(); lab.Filter(2); vk.Barrier(); vk.Stamp(0); vk.Stamp(1); vk.End();
                    const auto out = lab.Read(lab.shadow, VK_FORMAT_R8G8B8A8_UNORM);
                    add(metrics[at], Compare(truth, out, depth));
                    if (rays == 4) rt_best = out;
                    ++at;
                }
                metrics[5].off10 += timed([&] { lab.Filter(2); }) / cameras.size();
                if (dump && total == 1500000 && cam < 3) {
                    const std::string base = std::string(dump) + "/cam" + std::to_string(cam);
                    WritePgm((base + "_truth.pgm").c_str(), truth);
                    WritePgm((base + "_pcss.pgm").c_str(), pcss);
                    WritePgm((base + "_rt4.pgm").c_str(), rt_best);
                }
            }
            std::printf("TLAS %zu instances on %s BLAS: %.3f ms\n", scene.blas.size(), fast_blas ? "fast-build" : "fast-trace", tlas_ms);
            if (fast_blas) {
                const Views views = MakeViews(cameras[0][0], cameras[0][1], sun);
                BuildTlas(vk, tlas, scene, views.view, true);
                lab.Prepare(tlas.handle, views);
                std::vector<double> samples;
                for (int i = 0; i < 16; ++i) {
                    vk.Begin();
                    vk.Stamp(0);
                    RtPush p;
                    p.rays = 2;
                    lab.Rt(tlas.handle, p);
                    vk.Stamp(1);
                    vk.Barrier();
                    samples.push_back(vk.End());
                }
                std::printf("2 rays per pixel on fast-build BLAS, camera 0: %.3f ms\n", Median(samples));
            } else {
                std::printf("%-20s %8s %9s %8s %8s %8s\n", "Against 1024 rays", "GPU ms", "mean err", ">0.10 %", ">0.25 %", "bias");
                std::printf("%-20s %8.3f %9.4f %8.2f %8.2f %+8.4f\n", "PCSS 4096 atlas", sums[0], metrics[0].mean, metrics[0].off10, metrics[0].off25, metrics[0].signed_bias);
                unsigned at = 1;
                for (unsigned rays : {1u, 2u, 4u, 8u}) {
                    std::printf("RT %u rays + filter  %8.3f %9.4f %8.2f %8.2f %+8.4f\n", rays, sums[at] + metrics[5].off10, metrics[at].mean, metrics[at].off10, metrics[at].off25, metrics[at].signed_bias);
                    ++at;
                }
                std::printf("Filter alone: %.3f ms\n", metrics[5].off10);
            }
            vk.destroy_as(vk.device, tlas.handle, nullptr);
            vk.Free(tlas.instances); vk.Free(tlas.storage); vk.Free(tlas.scratch);
        }
        for (auto& b : scene.blas) if (b.handle) vk.destroy_as(vk.device, b.handle, nullptr);
        vk.Free(scene.storage); vk.Free(scene.scratch); vk.Free(scene.geometry); vk.Free(scene.staging);
    }
    return 0;
}
