// SPDX-License-Identifier: GPL-3.0-or-later
// shader_verify: runs two translations of the same game shader on the GPU with identical inputs and compares every output word.
//
//   nxrt_shader_verify --a <cache>/spirv --b <other>/spirv [--hashes h1,h2|--all] [--seeds 8] [--gpu N] [--out report.tsv]
//
// A is the reference (the Ryujinx translation in the shader cache), B the candidate (a new translator, a SPIR-V pass, an edited module). With
// --b omitted, A runs against itself: that finds shaders whose output is not deterministic (atomics, races), which a comparison must skip.
//
// First stage: compute shaders. Each module is reflected (reflect_spirv) and its bindings get their NVN meaning from the folder's
// results.tsv (apply_harness), so A and B are matched by what a binding *is* (uniform block c[n], the storage buffer at c[0] offset x, the
// texture whose handle is word w of c[n]), not by set and binding numbers, which another translator may number differently. Every resource
// is filled from a seeded generator (floats in a working range, mixed with 0, -0, 1, infinities, NaN, denormals and large integers),
// dispatched, and every storage buffer and storage image is read back. Pass: every 32-bit word equal (in float images any NaN equals any
// NaN; buffers have no type, so they compare bit for bit). Both modules run twice per seed: output that changes between two runs of one
// module is "nondeterministic" ("varies" when listed in --may-vary) and is not compared; shaders in --not-used are "not-used", not run.
// A shader none of whose output words changed in any seed is "untested", not a pass.
//
// Fragment shaders (second stage): drawn as one triangle over 32x32 R32G32B32A32 colour targets (one per output location, filled with
// a pattern first) by our own vertex shader (verify_stub_vs.h), which feeds every Location input per-vertex seeded values (interpolated
// floats, flat integers); the targets are compared like storage images, so a discarded pixel keeps the pattern in both.
// Vertex shaders are drawn with seeded attributes and their outputs captured by transform feedback (verify_xfb.h). Texture pool arrays
// (handles the translator could not pin) get 8 distinct seeded textures repeated over every element, and the point sampler: a pass shows
// A and B read the same element mod 8, at the translator's bindings (the runtime's move to kPoolSet is not covered). The normal (not
// update-after-bind) descriptor limits apply, which some drivers (Mesa ANV) may set below 65536.
// Every loop runs under one budget of header passes per invocation (verify_loopcap.h, --loop-cap), so seeded counts cannot hang the GPU.
// --capture (buffers a game session wrote, [nvn] verify_capture) replaces the seeds for compute shaders.
// --cbuf-values (a TSV with columns bank, word, first (hex) and optionally constant; a test's chosen constants, such as a light count or a
// cascade setting that steers a shader down one path) writes the listed words of each constant bank over the seeded contents in A and B,
// so both read those values (and a module with the words built in as constants gets the same inputs). A
// folder gives each shader its own file; a single file applies only to the shader its name holds (refused with several shaders when its
// name holds no hash).
// Not yet: geometry and tessellation shaders, depth-only fragment shaders, input/output arrays, depth and multisampled textures, texel
// buffers, descriptor arrays other than the pools (reported "unsupported"). Nothing from the game is written by this tool except the report (hashes and counts).
#include <volk.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "nvn_shaders.h"
#include "nvn_subgroup.h"
#include "nvn_verify_key.h"
#include "verify_stub_vs.h"
#include "verify_loopcap.h"
#include "verify_xfb.h"

namespace fs = std::filesystem;
using namespace nxrt::nvn::be;

namespace {

// ---- arguments and files ------------------------------------------------------------------------------------------------------------

struct Args {
    std::string a, b, out, capture;   // capture: [nvn] verify_capture's folder
    std::string cbuf_values;          // --cbuf-values: a TSV of constant-bank words (bank, word, first[, constant]), or a folder of them
    std::vector<std::string> hashes, skip;   // hash prefixes to run / to leave out
    std::vector<std::string> not_used;       // --not-used file: hash prefixes the port never runs (reported "not-used", not run)
    std::vector<std::string> may_vary;       // --may-vary: hash prefixes whose results legitimately vary run to run ("varies")
    bool all = false;
    int seeds = 8, gpu = -1;
    uint32_t groups = 2;   // work groups per dimension used (x, y; z = 1)
    uint32_t loop_cap = 262144;   // loop-header passes per invocation, all loops together (verify_loopcap.h); 0: off
    bool finite = false;          // --finite: seeded words are never inf/NaN or huge as floats (an edit exact only on finite inputs)
    bool stats = false;           // --stats: the driver's register count and binary size of A and B (VK_KHR_pipeline_executable_properties)
    uint32_t tol_ulp = 0;         // --tol-ulp N: A and B float words may differ by up to N ulps (a rewrite that rounds differently); 0: exact
    float tol_abs = 0.0f;         // --tol-abs X: ... or by up to X in value (near zero, where ulps say little); only with --tol-ulp
};

bool g_finite = false;   // Args::finite, read by fill()
bool g_stats = false;    // Args::stats, read by Gpu::init (the extension) and the pipeline creations (the capture flag)

std::string read_text(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}

bool read_words(const fs::path& p, std::vector<uint32_t>& w) {
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    if (!f) return false;
    const auto n = static_cast<size_t>(f.tellg());
    if (n < 20 || n % 4) return false;
    w.resize(n / 4);
    f.seekg(0);
    f.read(reinterpret_cast<char*>(w.data()), static_cast<std::streamsize>(n));
    return w[0] == 0x07230203u;
}

// One translation folder: <hash>.spv files and results.tsv (resources column).
struct Folder {
    fs::path dir;
    std::unordered_map<std::string, std::string> resources;   // hash -> resources column
    bool open(const std::string& d) {
        dir = d;
        const std::string tsv = read_text(dir / "results.tsv");
        if (!tsv.empty()) parse_results_tsv(tsv, resources);
        return fs::is_directory(dir);
    }
};

// A module with its reflection and meaning; error set when it cannot be used.
struct Module {
    std::vector<uint32_t> words;
    ShaderReflection refl;
    std::string error;
    bool has_record = false;   // results.tsv had a row: storage buffers carry their c[0] offsets
};

Module load_module(const Folder& f, const std::string& hash) {
    Module m;
    if (!read_words(f.dir / (hash + ".spv"), m.words)) { m.error = "no module"; return m; }
    if (!reflect_spirv(m.words.data(), m.words.size(), m.refl, &m.error)) return m;
    auto it = f.resources.find(hash);
    if (it != f.resources.end()) {
        std::vector<HarnessResource> res;
        if (!parse_harness_resources(it->second, res) || !apply_harness(m.refl, res)) m.error = "results.tsv resources do not match the module";
        m.has_record = true;
    }
    return m;
}

std::string meaning_key(const DescriptorBinding& b, bool by_slot) {   // nvn_verify_key.h; the pool arrays by their pool binding
    // the length is part of it: the shader clamps the id to its own array, so two lengths read other elements for the same handle
    if (b.nvn.source == NvnSource::SamplerPoolArray) return "pool.samplers/" + std::to_string(b.count);
    if (b.nvn.source == NvnSource::TexturePoolArray) return (pool_binding_of(b) == int(kPoolTexCube) ? "pool.cube/" : "pool.2d/") + std::to_string(b.count);
    return verify_meaning_key(b, by_slot);
}

// ---- seeded inputs ----------------------------------------------------------------------------------------------------------------

uint32_t edge_word(std::mt19937& r) {
    static const uint32_t edges[] = {0x00000000u, 0x80000000u, 0x3f800000u, 0xbf800000u, 0x7f800000u, 0xff800000u, 0x7fc00000u,
                                     0x00000001u, 0x007fffffu, 0x7f7fffffu, 0xffffffffu, 0x7fffffffu, 0x00010000u, 0x3c003c00u};
    return edges[r() % (sizeof edges / sizeof edges[0])];
}

void fill(std::vector<uint32_t>& w, std::mt19937& r) {
    std::uniform_real_distribution<float> f(-4.0f, 4.0f);
    // Counts and times are often floats (a particle update returns unless gid < trunc(c) with c a float word, then compares ages): raw
    // bits or (-4, 4) almost never make such a guard pass, so a quarter of the words are whole floats 1..64 or times 0..1000.
    std::uniform_real_distribution<float> t(0.0f, 1000.0f);
    for (uint32_t& x : w) {
        const uint32_t kind = r() % 16;
        float v;
        if (kind == 0) x = edge_word(r);
        else if (kind < 4) x = r() % 64;     // small integers: indices, counts, enum values
        else if (kind < 5) x = r();          // any bits
        else if (kind < 8) { v = static_cast<float>(1 + r() % 64); std::memcpy(&x, &v, 4); }   // float counts
        else if (kind < 9) { v = t(r); std::memcpy(&x, &v, 4); }                               // times, lifetimes
        else { v = f(r); std::memcpy(&x, &v, 4); }
        // --finite: every image texel and buffer word read as a float is finite and below 65536 in size (inf, NaN and huge values
        // replaced by the working range); denormals and small integers stay. All seeded image formats are 32-bit per component.
        if (g_finite && ((x >> 23) & 0xffu) >= 0x8fu) { v = f(r); std::memcpy(&x, &v, 4); }
    }
}

// A fixed hash (FNV-1a), so a seed gives the same contents with any standard library.
uint32_t fnv(const std::string& s) {
    uint32_t h = 2166136261u;
    for (const unsigned char c : s) h = (h ^ c) * 16777619u;
    return h;
}

// --tol-ulp / --tol-abs: how far two float words are apart, for the A-against-B comparison only (never the determinism runs)
struct Tolerance {
    uint32_t ulp = 0;      // 0: off, words must be equal
    float abs = 0.0f;
    uint64_t max_ulp = 0;  // the largest distance accepted by the ulp rule
    double max_abs = 0.0;  // the largest difference accepted by the abs rule alone
    size_t close = 0;      // words accepted that were not bit-equal
    size_t by_abs = 0;     // ... of them accepted only by the abs rule
    size_t zero_sign = 0;  // ... of them +0 against -0 (a later 1/x, sign() or atan2 can tell them apart)
};

// ulps between two finite floats of any sign (distance on the ordered integer line), or UINT64_MAX when either is inf/NaN
uint64_t ulp_distance(uint32_t a, uint32_t b) {
    if ((a & 0x7f800000u) == 0x7f800000u || (b & 0x7f800000u) == 0x7f800000u) return UINT64_MAX;
    auto ordered = [](uint32_t x) -> int64_t { return (x & 0x80000000u) ? -static_cast<int64_t>(x & 0x7fffffffu) : static_cast<int64_t>(x); };
    const int64_t d = ordered(a) - ordered(b);
    return static_cast<uint64_t>(d < 0 ? -d : d);
}

bool words_equal(uint32_t a, uint32_t b, bool nan_ok) {
    if (a == b) return true;
    if (!nan_ok) return false;
    const bool na = (a & 0x7f800000u) == 0x7f800000u && (a & 0x007fffffu);
    const bool nb = (b & 0x7f800000u) == 0x7f800000u && (b & 0x007fffffu);
    return na && nb;   // any NaN equals any NaN
}

// ---- Vulkan ---------------------------------------------------------------------------------------------------------------------------

// In Verifier::dispatch: the reason goes into the report, and a device loss stops the run.
#define VKCW(x) do { const VkResult r_ = (x); if (r_ != VK_SUCCESS) { why = std::string(#x).substr(0, std::string(#x).find('(')) + " failed (" + \
    std::to_string(r_) + ")"; device_lost = device_lost || r_ == VK_ERROR_DEVICE_LOST; return false; } } while (0)
#define VKC(x) do { const VkResult r_ = (x); if (r_ != VK_SUCCESS) { std::fprintf(stderr, "%s failed: %d\n", #x, r_); return false; } } while (0)

struct Gpu {
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties mem{};
    std::string name;
    nxrt::gfx::DeviceFeatures feat;       // the fields require_guest_subgroup reads
    nxrt::gfx::DeviceLimitsExt limits;
    bool cube_array = false;
    VkPhysicalDeviceLimits vk_limits{};   // descriptor counts, for the texture pool arrays
    bool nonuniform_images = false;       // shaderSampledImageArrayNonUniformIndexing: the pool arrays are indexed per lane
    bool xfb = false;   // VK_EXT_transform_feedback: vertex shaders can be verified
    bool pexe = false;  // --stats and VK_KHR_pipeline_executable_properties: pipelines are made with CAPTURE_STATISTICS
    uint32_t xfb_buffers = 0, xfb_stride = 0, xfb_stream = 0;   // its limits: buffers, bytes per vertex in a buffer / in stream 0

    Gpu() = default;
    Gpu(const Gpu&) = delete;
    Gpu& operator=(const Gpu&) = delete;
    ~Gpu() {
        if (pool) vkDestroyCommandPool(dev, pool, nullptr);
        if (dev) vkDestroyDevice(dev, nullptr);
        if (inst) vkDestroyInstance(inst, nullptr);
    }

    bool init(int pick) {
        VKC(volkInitialize());
        VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
        ai.pApplicationName = "nxrt_shader_verify";
        ai.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo ii = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ii.pApplicationInfo = &ai;
        VKC(vkCreateInstance(&ii, nullptr, &inst));
        volkLoadInstance(inst);
        uint32_t n = 0;
        vkEnumeratePhysicalDevices(inst, &n, nullptr);
        std::vector<VkPhysicalDevice> pds(n);
        vkEnumeratePhysicalDevices(inst, &n, pds.data());
        if (pds.empty()) { std::fprintf(stderr, "no Vulkan device\n"); return false; }
        if (pick >= static_cast<int>(n)) { std::fprintf(stderr, "--gpu %d: there are %u Vulkan devices (0..%u)\n", pick, n, n - 1); return false; }
        pd = pds[pick >= 0 ? pick : 0];
        if (pick < 0)   // the first discrete GPU, like the game's default rule
            for (VkPhysicalDevice p : pds) {
                VkPhysicalDeviceProperties pp;
                vkGetPhysicalDeviceProperties(p, &pp);
                if (pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) { pd = p; break; }
            }
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(pd, &props);
        vk_limits = props.limits;
        name = props.deviceName;
        if (props.apiVersion < VK_API_VERSION_1_3) { std::fprintf(stderr, "%s: Vulkan 1.3 is needed\n", name.c_str()); return false; }
        vkGetPhysicalDeviceMemoryProperties(pd, &mem);
        uint32_t nq = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, nullptr);
        std::vector<VkQueueFamilyProperties> qf(nq);
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf.data());
        for (uint32_t i = 0; i < nq; ++i)
            if ((qf[i].queueFlags & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT)) == (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT)) { family = i; break; }   // fragment shaders draw
        // every core 1.0-1.3 feature the GPU has (the translated shaders use float64, int64, subgroups, ...). Unlike the game, robust buffer
        // access stays on: random indices then read zeros and drop writes out of range in both modules, instead of undefined results
        VkPhysicalDeviceVulkan11Features f11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
        VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f11};
        VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &f12};
        VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f13};
        // transform feedback, for vertex shaders' outputs
        uint32_t next_count = 0;
        vkEnumerateDeviceExtensionProperties(pd, nullptr, &next_count, nullptr);
        std::vector<VkExtensionProperties> exts(next_count);
        vkEnumerateDeviceExtensionProperties(pd, nullptr, &next_count, exts.data());
        bool has_xfb = false, has_pexe = false;
        for (const VkExtensionProperties& e : exts) {
            has_xfb |= std::strcmp(e.extensionName, VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME) == 0;
            has_pexe |= std::strcmp(e.extensionName, VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME) == 0;
        }
        VkPhysicalDeviceTransformFeedbackFeaturesEXT fx = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT};
        if (has_xfb) f11.pNext = &fx;
        VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR fpe = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR};
        if (g_stats && has_pexe) { fpe.pNext = f13.pNext; f13.pNext = &fpe; }   // ahead of f12 -> f11 (-> fx)
        vkGetPhysicalDeviceFeatures2(pd, &f2);
        xfb = has_xfb && fx.transformFeedback;
        pexe = g_stats && has_pexe && fpe.pipelineExecutableInfo;
        if (g_stats && !pexe) std::fprintf(stderr, "--stats: %s does not offer pipeline executable statistics; no register counts\n", props.deviceName);
        if (g_stats && has_pexe && !pexe) f13.pNext = &f12;   // the feature is off: leave it out of the device
        fx.geometryStreams = VK_FALSE;   // not needed
        feat.subgroup_size_control = f13.subgroupSizeControl;
        feat.compute_full_subgroups = f13.computeFullSubgroups;
        cube_array = f2.features.imageCubeArray;
        nonuniform_images = f12.shaderSampledImageArrayNonUniformIndexing;
        VkPhysicalDeviceSubgroupSizeControlProperties sp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES};
        VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &sp};
        vkGetPhysicalDeviceProperties2(pd, &p2);
        limits.min_subgroup_size = sp.minSubgroupSize;
        limits.max_subgroup_size = sp.maxSubgroupSize;
        limits.max_compute_workgroup_subgroups = sp.maxComputeWorkgroupSubgroups;
        limits.required_subgroup_size_stages = sp.requiredSubgroupSizeStages;
        if (xfb) {
            VkPhysicalDeviceTransformFeedbackPropertiesEXT xp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT};
            VkPhysicalDeviceProperties2 px = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &xp};
            vkGetPhysicalDeviceProperties2(pd, &px);
            xfb_buffers = xp.maxTransformFeedbackBuffers;
            xfb_stride = xp.maxTransformFeedbackBufferDataStride;
            xfb_stream = xp.maxTransformFeedbackStreamDataSize;
        }
        const float prio = 1.0f;
        VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qi.queueFamilyIndex = family;
        qi.queueCount = 1;
        qi.pQueuePriorities = &prio;
        VkDeviceCreateInfo di = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2};
        std::vector<const char*> ext_names;
        if (xfb) ext_names.push_back(VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME);
        else f11.pNext = nullptr;
        if (pexe) ext_names.push_back(VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME);
        di.enabledExtensionCount = static_cast<uint32_t>(ext_names.size());
        di.ppEnabledExtensionNames = ext_names.empty() ? nullptr : ext_names.data();
        di.queueCreateInfoCount = 1;
        di.pQueueCreateInfos = &qi;
        VKC(vkCreateDevice(pd, &di, nullptr, &dev));
        volkLoadDevice(dev);
        vkGetDeviceQueue(dev, family, 0, &queue);
        VkCommandPoolCreateInfo ci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        ci.queueFamilyIndex = family;
        VKC(vkCreateCommandPool(dev, &ci, nullptr, &pool));
        return true;
    }

    uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) const {
        for (uint32_t i = 0; i < mem.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & want) == want) return i;
        return UINT32_MAX;
    }
};

// A host-visible buffer (small sizes: the verifier needs no device-local speed).
struct Buffer {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    void* map = nullptr;
    VkDeviceSize size = 0;
    bool make(const Gpu& g, VkDeviceSize bytes, VkBufferUsageFlags usage) {
        size = bytes;
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = bytes;
        bi.usage = usage | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VKC(vkCreateBuffer(g.dev, &bi, nullptr, &buf));
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(g.dev, buf, &mr);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = mr.size;
        ai.memoryTypeIndex = g.mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (ai.memoryTypeIndex == UINT32_MAX) return false;
        VKC(vkAllocateMemory(g.dev, &ai, nullptr, &mem));
        VKC(vkBindBufferMemory(g.dev, buf, mem, 0));
        VKC(vkMapMemory(g.dev, mem, 0, VK_WHOLE_SIZE, 0, &map));
        return true;
    }
    void free(const Gpu& g) {
        if (buf) vkDestroyBuffer(g.dev, buf, nullptr);
        if (mem) vkFreeMemory(g.dev, mem, nullptr);
        buf = VK_NULL_HANDLE, mem = VK_NULL_HANDLE, map = nullptr;
    }
};

// A 2D (array) or 3D or cube image with float/int/uint 32-bit channels, filled from words; sampled or storage.
struct Image {
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent3D extent{};
    uint32_t layers = 1;
    void free(const Gpu& g) {
        if (view) vkDestroyImageView(g.dev, view, nullptr);
        if (img) vkDestroyImage(g.dev, img, nullptr);
        if (mem) vkFreeMemory(g.dev, mem, nullptr);
        view = VK_NULL_HANDLE, img = VK_NULL_HANDLE, mem = VK_NULL_HANDLE;
    }
};

constexpr uint32_t kPoolTextures = 8;           // texture pool arrays: distinct seeded textures, element i is texture i % 8
constexpr uint32_t kVerts = 63;                 // vertex shaders: vertices drawn (21 triangles)
constexpr uint32_t kTargetSize = 32;           // fragment shaders: colour targets this many pixels square
constexpr uint32_t kTexSize = 16;               // texels per side (layers: 6 for cubes, 2 for arrays, 4 deep for 3D)
constexpr VkDeviceSize kUniformBytes = 65536;   // c[n] is declared vec4[4096]
constexpr VkDeviceSize kStorageBytes = 1u << 20;

// The image format for a binding, or UNDEFINED when this stage of the verifier does not handle the shape.
VkFormat format_for(const DescriptorBinding& b, std::string* why) {
    const ImageShape& s = b.image;
    if (s.ms) { *why = "multisampled texture"; return VK_FORMAT_UNDEFINED; }
    if (s.depth) { *why = "depth texture"; return VK_FORMAT_UNDEFINED; }
    if (s.dim == 5) { *why = "texel buffer"; return VK_FORMAT_UNDEFINED; }
    if (s.dim == 0) { *why = "1D texture"; return VK_FORMAT_UNDEFINED; }
    if (s.sampled == 2) {   // storage image: SPIR-V ImageFormat 1 Rgba32f, 21 Rgba32i, 30 Rgba32ui, 3 R32f, 24 R32i, 33 R32ui
        switch (s.format) {
        case 1: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case 21: return VK_FORMAT_R32G32B32A32_SINT;
        case 30: return VK_FORMAT_R32G32B32A32_UINT;
        case 3: return VK_FORMAT_R32_SFLOAT;
        case 24: return VK_FORMAT_R32_SINT;
        case 33: return VK_FORMAT_R32_UINT;
        case 0:   // Unknown: written without a format (shaderStorageImageWriteWithoutFormat); the game's real format (8ab94383: R11G11B10)
                  // would round the stores, a 32-bit format keeps every bit the two translations write, which is what is compared
            switch (s.component) {
            case ScalarType::Sint: return VK_FORMAT_R32G32B32A32_SINT;
            case ScalarType::Uint: return VK_FORMAT_R32G32B32A32_UINT;
            default: return VK_FORMAT_R32G32B32A32_SFLOAT;
            }
        default: *why = "storage image format " + std::to_string(s.format); return VK_FORMAT_UNDEFINED;
        }
    }
    switch (s.component) {
    case ScalarType::Sint: return VK_FORMAT_R32G32B32A32_SINT;
    case ScalarType::Uint: return VK_FORMAT_R32G32B32A32_UINT;
    default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

uint32_t texel_bytes(VkFormat f) {
    return (f == VK_FORMAT_R32_SFLOAT || f == VK_FORMAT_R32_SINT || f == VK_FORMAT_R32_UINT) ? 4 : 16;
}

// ---- one run: build the resources of a key set, dispatch one module, read back --------------------------------------------------------

struct Resource {
    std::string key;
    DescriptorType type{};
    std::vector<uint32_t> init;   // the seeded contents
    Buffer buf;                   // buffers, and the staging copy of images
    Image image;
    bool output = false;          // storage buffers and storage images are compared
    bool nan_ok = false;          // float image: any NaN equals any NaN
    bool attachment = false;      // fragment shaders: a colour target (not a descriptor), compared like a storage image
    uint32_t location = 0;        // colour target / vertex attribute location
    bool attribute = false;       // vertex shaders: a vertex buffer (one R32G32B32A32 element per vertex)
    int xfb = -1;                 // vertex shaders: transform feedback buffer 0 (Location outputs) or 1 (gl_Position)
    std::vector<uint8_t> nan_words;   // when set: per word, whether any NaN equals any NaN there (overrides nan_ok)
    int pool_binding = -1;        // texture pool arrays: the extra textures of binding i (res[i] is the first)
};

// A texture or sampler pool array: a handle the translator could not pin to one binding indexes the pool (nvn_shaders.h, kPoolSet). The
// verifier keeps them where the translator put them and fills every element (no partially bound descriptors needed).
bool is_pool_array(const DescriptorBinding& b) { return b.nvn.source == NvnSource::TexturePoolArray || b.nvn.source == NvnSource::SamplerPoolArray; }

// One output of a run: its words, what it held before the dispatch, and the comparison rule.
struct Output {
    std::vector<uint32_t> words, init;
    bool nan_ok = false;
    std::vector<uint8_t> nan_words;   // per word, when set (vertex outputs: float slots only)
};
using Outputs = std::map<std::string, Output>;

// One captured dispatch ([nvn] verify_capture, nvn_replay.cpp): buffer bytes by meaning key, and the work-group counts (0: unknown,
// an indirect dispatch; the default --groups then apply).
struct Capture {
    std::string name;
    std::map<std::string, std::vector<uint8_t>> bufs;
    uint32_t x = 0, y = 0, z = 0;
};

std::vector<Capture> load_captures(const fs::path& root, const std::string& hash) {
    std::vector<Capture> out;
    std::error_code ec;
    const fs::path dir = root / hash;
    if (!fs::is_directory(dir, ec)) return out;
    std::vector<fs::path> subs;
    for (const auto& e : fs::directory_iterator(dir, ec))
        if (e.is_directory() && fs::exists(e.path() / "bindings.tsv")) subs.push_back(e.path());   // complete captures only
    std::sort(subs.begin(), subs.end(), [](const fs::path& a, const fs::path& b) {
        return std::atoi(a.filename().string().c_str()) < std::atoi(b.filename().string().c_str());
    });
    for (const fs::path& d : subs) {
        Capture c;
        c.name = d.filename().string();
        std::istringstream dsp(read_text(d / "dispatch.txt"));
        uint32_t ind = 0;
        if (!(dsp >> c.x >> c.y >> c.z >> ind)) continue;
        if (ind) c.x = c.y = c.z = 0;
        std::istringstream list(read_text(d / "bindings.tsv"));
        std::string line;
        std::getline(list, line);   // header
        while (std::getline(list, line)) {
            const size_t t1 = line.find('\t'), t2 = t1 == std::string::npos ? t1 : line.find('\t', t1 + 1);
            if (t2 == std::string::npos) continue;
            const std::string data = read_text(d / line.substr(t1 + 1, t2 - t1 - 1));
            c.bufs[line.substr(0, t1)].assign(data.begin(), data.end());
        }
        out.push_back(std::move(c));
    }
    return out;
}

struct Result {
    std::string status = "error";   // pass, fail, unsupported, untested, nondeterministic, missing, error
    std::string detail;
};

class Verifier {
public:
    Gpu g;
    VkSampler sampler = VK_NULL_HANDLE;
    bool device_lost = false;

    Verifier() = default;
    Verifier(const Verifier&) = delete;
    Verifier& operator=(const Verifier&) = delete;
    ~Verifier() {
        if (sampler) vkDestroySampler(g.dev, sampler, nullptr);
    }

    std::string last_stats;          // --stats: the statistics of the pipeline made last ("regs N, binary B")
    // --cbuf-values of the shader being verified: meaning key ("cb3") -> (word, value), written over the seeded and captured contents
    std::map<std::string, std::vector<std::pair<uint32_t, uint32_t>>> cbuf_vals;
    size_t cbuf_written = 0;         // --cbuf-values words the last run() wrote into a bound uniform buffer (the rest matched nothing)
    std::string stats_a, stats_b;    // per shader: A's and B's (main resets them)

    // The executable of the shader under test (fragment, compute, or the vertex shader when it is alone): register count, binary size.
    void capture_stats(VkPipeline pipe, VkShaderStageFlags want) {
        last_stats.clear();
        if (!g.pexe || !pipe) return;
        VkPipelineInfoKHR pi = {VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR};
        pi.pipeline = pipe;
        uint32_t ne = 0;
        if (vkGetPipelineExecutablePropertiesKHR(g.dev, &pi, &ne, nullptr) != VK_SUCCESS || ne == 0) return;
        std::vector<VkPipelineExecutablePropertiesKHR> props(ne, {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR});
        if (vkGetPipelineExecutablePropertiesKHR(g.dev, &pi, &ne, props.data()) < VK_SUCCESS) return;
        for (uint32_t i = 0; i < ne; ++i) {
            if (!(props[i].stages & want)) continue;
            VkPipelineExecutableInfoKHR ei = {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR};
            ei.pipeline = pipe;
            ei.executableIndex = i;
            uint32_t ns = 0;
            if (vkGetPipelineExecutableStatisticsKHR(g.dev, &ei, &ns, nullptr) != VK_SUCCESS || ns == 0) continue;
            std::vector<VkPipelineExecutableStatisticKHR> st(ns, {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR});
            if (vkGetPipelineExecutableStatisticsKHR(g.dev, &ei, &ns, st.data()) < VK_SUCCESS) continue;
            std::string regs, bin, extra;
            for (const auto& x : st) {
                const std::string n = x.name;
                uint64_t v = 0;
                if (x.format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR) v = x.value.u64;
                else if (x.format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR) v = static_cast<uint64_t>(std::max<int64_t>(0, x.value.i64));
                else continue;
                if (regs.empty() && n.find("Register") != std::string::npos) regs = std::to_string(v);   // NVIDIA "Register Count"
                if (bin.empty() && n.find("Binary Size") != std::string::npos) bin = std::to_string(v);
                // spills and scratch (NVIDIA: "Stack Size", "Local Memory Size"; others name them "Spill..." / "Scratch...")
                if (n.find("Stack") != std::string::npos || n.find("Local") != std::string::npos || n.find("Spill") != std::string::npos ||
                    n.find("Scratch") != std::string::npos)
                    extra += ", " + n + " " + std::to_string(v);
            }
            last_stats = "regs " + (regs.empty() ? std::string("?") : regs) + ", binary " + (bin.empty() ? std::string("?") : bin) + extra;
            return;
        }
    }

    bool init(int gpu) {
        if (!g.init(gpu)) return false;
        VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = VK_FILTER_NEAREST;   // point sampling: filtering cannot hide a difference
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        si.maxLod = 0.0f;
        VKC(vkCreateSampler(g.dev, &si, nullptr, &sampler));
        return true;
    }

    // Whether this stage of the verifier can run `m`, before anything is allocated. Empty: yes; else the reason.
    std::string unsupported(const Module& m, bool by_slot) const {
        if (m.refl.stage != ShaderStage::Compute && m.refl.stage != ShaderStage::Fragment && m.refl.stage != ShaderStage::Vertex)
            return "not a compute, fragment or vertex shader (this stage of the verifier)";
        if (m.refl.stage == ShaderStage::Vertex) {
            if (!g.xfb) return "vertex shader: the GPU has no transform feedback";
            for (const ShaderIo& io : m.refl.inputs)
                if (io.array != 1 || io.type == ScalarType::Other || io.type == ScalarType::Bool || io.component != 0 || io.location >= 16)
                    return "vertex attribute at location " + std::to_string(io.location) + " is not a plain scalar or vector";
            std::vector<uint32_t> patched;
            verifyxfb::Layout lay;
            std::string why;
            if (!verifyxfb::add(m.words, patched, lay, why)) return "vertex shader: " + why;
            const uint32_t buffers = (lay.stride ? 1u : 0u) + (lay.position ? 1u : 0u), stream = lay.stride + (lay.position ? 16u : 0u);
            if (buffers > g.xfb_buffers || lay.stride > g.xfb_stride || stream > g.xfb_stream)
                return "vertex shader: outputs exceed the GPU's transform feedback limits (" + std::to_string(stream) + " bytes a vertex, " +
                       std::to_string(g.xfb_stream) + " allowed)";
        }
        if (m.refl.stage == ShaderStage::Fragment) {   // drawn with our own vertex shader: every input and output a plain scalar or vector
            for (const ShaderIo& io : m.refl.inputs)
                if (io.array != 1 || io.type == ScalarType::Other || io.type == ScalarType::Bool || io.components < 1 || io.components > 4)
                    return "fragment input at location " + std::to_string(io.location) + " is not a plain scalar or vector";
            std::map<uint32_t, int> locs;
            for (const ShaderIo& io : m.refl.outputs) {
                if (++locs[io.location] > 1) return "two fragment outputs at location " + std::to_string(io.location) + " (dual-source blending)";
                if (io.array != 1 || io.type == ScalarType::Other || io.type == ScalarType::Bool || io.component != 0 || io.location >= 8)
                    return "fragment output at location " + std::to_string(io.location) + " is not a plain colour target";
            }
            if (m.refl.outputs.empty()) return "fragment shader with no colour output (depth-only)";
        }
        std::map<std::string, int> keys;
        uint64_t images = 0, samplers = 0, resources = color_count(m);   // descriptors per stage (and colour targets), against the GPU's limits
        for (const DescriptorBinding& b : m.refl.bindings) {
            if (is_pool_array(b)) {
                const int to = pool_binding_of(b);
                if (to < 0) return "texture pool array with an image shape the pool set does not have";
                const uint32_t cap = to == int(kPoolSamplers) ? kPoolSamplerCount : kPoolTextureCount;
                if (b.count == 0 || b.count > cap) return "texture pool array of " + std::to_string(b.count) + " elements";
                if (!g.nonuniform_images) return "texture pool array (the GPU has no non-uniform sampled image indexing)";
            } else if (b.count != 1) {
                return "descriptor array";
            }
            // a combined image sampler counts against both limits; every descriptor against maxPerStageResources
            if (b.type == DescriptorType::Sampler || b.type == DescriptorType::CombinedImageSampler) samplers += b.count;
            if (b.type == DescriptorType::SampledImage || b.type == DescriptorType::CombinedImageSampler) images += b.count;
            resources += b.count;
            if (b.type == DescriptorType::Sampler) {
                // a separate sampler: our point sampler
            } else if (b.type == DescriptorType::CombinedImageSampler || b.type == DescriptorType::SampledImage || b.type == DescriptorType::StorageImage) {
                std::string why;
                if (format_for(b, &why) == VK_FORMAT_UNDEFINED) return why;
                if (b.image.dim == 3 && b.image.arrayed && !g.cube_array) return "cube array texture (the GPU has no imageCubeArray)";
            } else if (b.type != DescriptorType::UniformBuffer && b.type != DescriptorType::StorageBuffer) {
                return "descriptor type " + std::to_string(static_cast<uint32_t>(b.type));
            }
            if (++keys[meaning_key(b, by_slot)] > 1) return "two bindings with the same meaning (" + meaning_key(b, by_slot) + ")";
        }
        const VkPhysicalDeviceLimits& l = g.vk_limits;
        if (images > l.maxPerStageDescriptorSampledImages || images > l.maxDescriptorSetSampledImages ||
            samplers > l.maxPerStageDescriptorSamplers || samplers > l.maxDescriptorSetSamplers || resources > l.maxPerStageResources)
            return "texture pool arrays exceed the GPU's descriptor limits (" + std::to_string(images) + " textures, " + std::to_string(samplers) + " samplers)";
        return {};
    }

    // Outputs of `m` after one dispatch with the inputs of `seed`. False with `why` on a failure (unsupported() was checked first).
    size_t cap_missed = 0;   // captured buffers of the last run that no binding took (keys that did not match)
    bool run(const Module& m, bool by_slot, uint32_t seed, uint32_t groups, const Capture* cap, Outputs& out, std::string& why) {
        cbuf_written = 0;
        size_t cap_used = 0;
        std::vector<Resource> res;
        auto release = [&] { for (Resource& r : res) r.buf.free(g), r.image.free(g); };
        for (const DescriptorBinding& b : m.refl.bindings) {
            res.emplace_back();
            Resource& r = res.back();
            r.key = meaning_key(b, by_slot);
            r.type = b.type;
            std::mt19937 rng(seed * 2654435761u ^ fnv(r.key));   // same key, same contents in A and B
            if (b.type == DescriptorType::UniformBuffer || b.type == DescriptorType::StorageBuffer) {
                const VkDeviceSize bytes = b.type == DescriptorType::UniformBuffer ? kUniformBytes : kStorageBytes;
                r.init.resize(bytes / 4);
                if (r.key == "support") {   // the translator's own buffer: what the runtime writes (render scale 1, no BGRA)
                    const SupportBuffer sb = support_buffer_defaults();
                    std::memcpy(r.init.data(), &sb, sizeof sb);
                } else {
                    fill(r.init, rng);
                }
                r.output = b.type == DescriptorType::StorageBuffer;
                if (!r.buf.make(g, bytes, b.type == DescriptorType::UniformBuffer ? VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT : VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) {
                    why = "buffer allocation failed";
                    release();
                    return false;
                }
                if (cap) {   // the captured bytes over the seeded ones (a shorter capture leaves the rest seeded)
                    // the runtime names storage buffers by their c[0] offset (never by slot): look them up that way whatever by_slot is
                    const auto it = cap->bufs.find(meaning_key(b, false));
                    if (it != cap->bufs.end()) {
                        std::memcpy(r.init.data(), it->second.data(), std::min<size_t>(it->second.size() & ~size_t{3}, static_cast<size_t>(bytes)));
                        ++cap_used;
                    }
                }
                if (b.type == DescriptorType::UniformBuffer) {   // --cbuf-values: chosen constant-bank words, the same in A and B
                    const auto cv = cbuf_vals.find(r.key);
                    if (cv != cbuf_vals.end())
                        for (const auto& [w, val] : cv->second)
                            if (w < r.init.size()) { r.init[w] = val; ++cbuf_written; }
                }
                std::memcpy(r.buf.map, r.init.data(), bytes);
            } else if (b.type == DescriptorType::Sampler) {
                // nothing to make: the descriptor is the point sampler
            } else {
                std::string unused;
                const VkFormat f = format_for(b, &unused);
                if (!make_image(b, f, rng, r)) { why = "image creation failed"; release(); return false; }
                r.output = b.type == DescriptorType::StorageImage;
                r.nan_ok = f == VK_FORMAT_R32G32B32A32_SFLOAT || f == VK_FORMAT_R32_SFLOAT;
            }
        }
        for (size_t i = 0; i < m.refl.bindings.size(); ++i) {   // texture pool arrays: kPoolTextures distinct textures (res[i] is the first)
            const DescriptorBinding& b = m.refl.bindings[i];
            if (!is_pool_array(b) || b.type != DescriptorType::SampledImage) continue;
            const std::string base = res[i].key;
            std::string unused;
            const VkFormat f = format_for(b, &unused);
            for (uint32_t k = 1; k < kPoolTextures; ++k) {
                res.emplace_back();
                Resource& r = res.back();
                r.key = base + "#" + std::to_string(k);
                r.type = b.type;
                r.pool_binding = static_cast<int>(i);
                std::mt19937 rng(seed * 2654435761u ^ fnv(r.key));
                if (!make_image(b, f, rng, r)) { why = "image creation failed"; release(); return false; }
            }
        }
        if (m.refl.stage == ShaderStage::Fragment) {
            for (const ShaderIo& io : m.refl.outputs) {   // one colour target per output location, filled with a fixed pattern
                res.emplace_back();
                Resource& r = res.back();
                r.key = "rt" + std::to_string(io.location);
                r.type = DescriptorType::StorageImage;     // compared as an image; never written to a descriptor
                r.attachment = true;
                r.location = io.location;
                r.output = true;
                const VkFormat f = io.type == ScalarType::Sint ? VK_FORMAT_R32G32B32A32_SINT : io.type == ScalarType::Uint ? VK_FORMAT_R32G32B32A32_UINT
                                                                                             : VK_FORMAT_R32G32B32A32_SFLOAT;
                r.nan_ok = f == VK_FORMAT_R32G32B32A32_SFLOAT;
                if (!make_target(f, r)) { why = "colour target creation failed"; release(); return false; }
            }
            vs_words = stub_vs(m, seed);
            back_facing = seed % 2 == 0;   // even seeds draw the triangle back-facing, so gl_FrontFacing takes both values
        }
        if (m.refl.stage == ShaderStage::Vertex) {
            std::string pwhy;
            xfb_layout = {};
            if (!verifyxfb::add(m.words, vs_words, xfb_layout, pwhy)) { why = "transform feedback patch: " + pwhy; release(); return false; }
            for (const ShaderIo& io : m.refl.inputs) {   // one R32G32B32A32 element per vertex; values per component slot, as for fragment inputs
                res.emplace_back();
                Resource& r = res.back();
                r.key = "attr" + std::to_string(io.location);
                r.attribute = true;
                r.location = io.location;
                r.image.format = io.type == ScalarType::Sint ? VK_FORMAT_R32G32B32A32_SINT : io.type == ScalarType::Uint ? VK_FORMAT_R32G32B32A32_UINT
                                                                                           : VK_FORMAT_R32G32B32A32_SFLOAT;
                r.init.assign(4 * kVerts, 0);
                for (uint32_t c = 0; c < 4; ++c) {
                    std::mt19937 rng(seed * 2654435761u ^ fnv("attr" + std::to_string(io.location) + "." + std::to_string(c)));
                    std::uniform_real_distribution<float> unit(-1.0f, 1.0f), wide(-64.0f, 64.0f);
                    for (uint32_t v = 0; v < kVerts; ++v) {
                        uint32_t& x = r.init[4 * v + c];
                        if (io.type != ScalarType::Float) { x = rng() % 64; continue; }
                        const float f = rng() % 4 ? unit(rng) : wide(rng);   // positions, normals, uvs, weights; some larger
                        std::memcpy(&x, &f, 4);
                    }
                }
                if (!r.buf.make(g, 16ull * kVerts, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) { why = "vertex buffer allocation failed"; release(); return false; }
                std::memcpy(r.buf.map, r.init.data(), 16ull * kVerts);
            }
            for (int k = 0; k < 2; ++k) {   // 0: Location outputs, 1: gl_Position; pattern-filled, compared
                const VkDeviceSize bytes = static_cast<VkDeviceSize>(k == 0 ? xfb_layout.stride : (xfb_layout.position ? 16u : 0u)) * kVerts;
                if (!bytes) continue;
                res.emplace_back();
                Resource& r = res.back();
                r.key = k == 0 ? "xfb.outputs" : "xfb.position";
                r.xfb = k;
                r.output = true;
                r.nan_ok = k == 1;   // gl_Position: all float
                r.init.assign(static_cast<size_t>(bytes / 4), 0xa5a5a5a5u);
                if (k == 0) {   // Location outputs: float words only
                    r.nan_words.assign(r.init.size(), 0);
                    const uint32_t per_vertex = xfb_layout.stride / 4;
                    for (uint32_t v = 0; v < kVerts; ++v)
                        for (const verifyxfb::Slot& sl : xfb_layout.slots)
                            for (uint32_t w = 0; w < sl.words; ++w) r.nan_words[v * per_vertex + sl.offset / 4 + w] = sl.is_float;
                }
                if (!r.buf.make(g, bytes, VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT)) { why = "transform feedback buffer allocation failed"; release(); return false; }
                std::memcpy(r.buf.map, r.init.data(), static_cast<size_t>(bytes));
            }
        }
        if (!cap || !cap->bufs.count("cb0")) point_storage_descriptors(m, res);   // a captured c[0] is the runtime's (descriptor words 0)
        if (cap) cap_missed = cap->bufs.size() > cap_used ? cap->bufs.size() - cap_used : 0;
        uint32_t gx = groups, gy = groups, gz = 1;
        if (cap && cap->x && cap->y && cap->z) {   // the game's counts, capped at 4,096 groups so one dispatch stays short on small GPUs
            gx = std::min(cap->x, 65535u), gy = std::min(cap->y, 65535u), gz = std::min(cap->z, 65535u);
            while (static_cast<uint64_t>(gx) * gy * gz > 4096u) (gz > 1 ? gz : gy > 1 ? gy : gx) /= 2;
        }
        const bool ok = dispatch(m, res, gx, gy, gz, why);
        if (ok)
            for (const Resource& r : res)
                if (r.output) {
                    const auto* p = static_cast<const uint32_t*>(r.buf.map);
                    Output& o = out[r.key];
                    o.words.assign(p, p + r.buf.size / 4);
                    o.init = r.init;
                    o.nan_ok = r.nan_ok;
                    o.nan_words = r.nan_words;
                }
        release();
        return ok;
    }

private:
    // The translated code finds a storage buffer through its descriptor in c[bank] (the game's GPU address, then the size): it subtracts
    // the (aligned) base address from the address it accesses, and where it cannot tell the buffer statically it picks the one whose
    // [base, base + size) holds the address. Random words there put every access out of range (dropped by robust access, so nothing
    // was written: "untested"). Each descriptor gets an address made from the binding's meaning, so A and B see the same one, and the
    // size of the buffer bound. Shader-computed offsets from other random words can still fall outside; real inputs fix that (planned).
    void point_storage_descriptors(const Module& m, std::vector<Resource>& res) {
        for (const DescriptorBinding& b : m.refl.bindings) {
            if (b.type != DescriptorType::StorageBuffer || b.nvn.c0_offset < 0) continue;
            const std::string cb = "cb" + std::to_string(b.nvn.bank < 0 ? 0 : b.nvn.bank);
            const std::string sb = meaning_key(b, false);
            for (Resource& r : res) {
                if (r.key != cb || r.type != DescriptorType::UniformBuffer) continue;
                const size_t w = static_cast<size_t>(b.nvn.c0_offset) / 4;
                if (w + 4 > r.init.size()) break;
                const uint64_t addr = 0x100000000ull + (static_cast<uint64_t>(fnv(sb) & 0xfffu) << 24);   // 16 MB apart, 256-aligned
                const uint32_t d[4] = {static_cast<uint32_t>(addr), static_cast<uint32_t>(addr >> 32), static_cast<uint32_t>(kStorageBytes), 0};
                std::memcpy(&r.init[w], d, sizeof d);
                std::memcpy(static_cast<uint32_t*>(r.buf.map) + w, d, sizeof d);
                break;
            }
        }
    }

    std::vector<uint32_t> vs_words;   // fragment shaders: the vertex shader of this run (verify_stub_vs.h)
    bool back_facing = false;          // fragment shaders: this run's triangle faces away
    verifyxfb::Layout xfb_layout;      // vertex shaders: where vs_words (the patched module) captures its outputs

    // Our vertex shader for `m`: every fragment input gets per-vertex values from the seed (floats mostly 0..1, as texture coordinates,
    // some -4..4; integers 0..63), the same in A and B since they are keyed by location and component.
    static std::vector<uint32_t> stub_vs(const Module& m, uint32_t seed) {
        std::vector<verifyvs::Out> outs;
        for (const ShaderIo& io : m.refl.inputs) {
            verifyvs::Out o;
            o.location = io.location;
            o.component = io.component;
            o.components = io.components;
            o.kind = io.type == ScalarType::Sint ? verifyvs::Kind::Sint : io.type == ScalarType::Uint ? verifyvs::Kind::Uint : verifyvs::Kind::Float;
            // one generator per component slot (location, component), so a vec4 in A and two vec2 in B get the same values
            for (uint32_t c = 0; c < io.components; ++c) {
                std::mt19937 rng(seed * 2654435761u ^ fnv("in" + std::to_string(io.location) + "." + std::to_string(io.component + c)));
                std::uniform_real_distribution<float> uv(0.0f, 1.0f), wide(-4.0f, 4.0f);
                for (auto& vtx : o.value) {
                    if (o.kind != verifyvs::Kind::Float) { vtx[c] = rng() % 64; continue; }
                    const float v = rng() % 4 ? uv(rng) : wide(rng);
                    std::memcpy(&vtx[c], &v, 4);
                }
            }
            outs.push_back(o);
        }
        return verifyvs::build(outs);
    }

    bool make_target(VkFormat f, Resource& r) {
        Image& im = r.image;
        im.format = f;
        im.extent = {kTargetSize, kTargetSize, 1};
        im.layers = 1;
        VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = f;
        ii.extent = im.extent;
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (vkCreateImage(g.dev, &ii, nullptr, &im.img) != VK_SUCCESS) return false;
        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(g.dev, im.img, &mr);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = mr.size;
        ai.memoryTypeIndex = g.mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(g.dev, &ai, nullptr, &im.mem) != VK_SUCCESS) return false;
        if (vkBindImageMemory(g.dev, im.img, im.mem, 0) != VK_SUCCESS) return false;
        VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = im.img;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = f;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(g.dev, &vi, nullptr, &im.view) != VK_SUCCESS) return false;
        const VkDeviceSize bytes = 16ull * kTargetSize * kTargetSize;
        r.init.assign(static_cast<size_t>(bytes / 4), 0xa5a5a5a5u);   // a pixel the shader does not write (discard) keeps it in A and B
        if (!r.buf.make(g, bytes, 0)) return false;
        std::memcpy(r.buf.map, r.init.data(), bytes);
        return true;
    }

    bool make_image(const DescriptorBinding& b, VkFormat f, std::mt19937& rng, Resource& r) {
        const ImageShape& s = b.image;
        Image& im = r.image;
        im.format = f;
        const bool cube = s.dim == 3, three = s.dim == 2;
        im.extent = {kTexSize, kTexSize, three ? 4u : 1u};
        im.layers = cube ? (s.arrayed ? 12u : 6u) : (s.arrayed ? 2u : 1u);
        VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
        ii.imageType = three ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        ii.format = f;
        ii.extent = im.extent;
        ii.mipLevels = 1;
        ii.arrayLayers = im.layers;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                   (s.sampled == 2 ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT);
        if (vkCreateImage(g.dev, &ii, nullptr, &im.img) != VK_SUCCESS) return false;
        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(g.dev, im.img, &mr);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = mr.size;
        ai.memoryTypeIndex = g.mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(g.dev, &ai, nullptr, &im.mem) != VK_SUCCESS) return false;
        if (vkBindImageMemory(g.dev, im.img, im.mem, 0) != VK_SUCCESS) return false;
        VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = im.img;
        vi.viewType = cube ? (s.arrayed ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE)
                    : three ? VK_IMAGE_VIEW_TYPE_3D : (s.arrayed ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D);
        vi.format = f;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, im.layers};
        if (vkCreateImageView(g.dev, &vi, nullptr, &im.view) != VK_SUCCESS) return false;
        // the staging buffer holds the seeded texels on the way in and the result on the way out
        const VkDeviceSize bytes = static_cast<VkDeviceSize>(texel_bytes(f)) * im.extent.width * im.extent.height * im.extent.depth * im.layers;
        r.init.resize(bytes / 4);
        fill(r.init, rng);
        if (!r.buf.make(g, bytes, 0)) return false;
        std::memcpy(r.buf.map, r.init.data(), bytes);
        return true;
    }

    static uint32_t color_count(const Module& m) {
        uint32_t n = 0;
        for (const ShaderIo& io : m.refl.outputs) n = std::max(n, io.location + 1);
        return n;
    }

    // Our vertex shader (vs_words, made by run()) and the fragment shader, drawing into R32G32B32A32 targets, no depth, no blending.
    bool graphics_pipeline(const Module& m, const std::vector<Resource>& res, VkPipelineLayout layout, VkPipeline& pipe, std::string& why) {
        VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
        auto module = [&](const std::vector<uint32_t>& w, VkShaderModule& out) {
            VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            smi.codeSize = w.size() * 4;
            smi.pCode = w.data();
            return vkCreateShaderModule(g.dev, &smi, nullptr, &out) == VK_SUCCESS;
        };
        if (!module(vs_words, vs) || !module(m.words, fs)) {
            if (vs) vkDestroyShaderModule(g.dev, vs, nullptr);
            why = "shader module creation failed";
            return false;
        }
        VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
        st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        st[0].module = vs;
        st[0].pName = "main";
        st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        st[1].module = fs;
        st[1].pName = m.refl.entry.empty() ? "main" : m.refl.entry.c_str();
        VkPipelineShaderStageRequiredSubgroupSizeCreateInfo sgs{};   // the runtime's 32-lane rule applies to graphics stages too (nvn_pipeline.h)
        gpu::require_guest_subgroup(st[1], sgs, gpu::subgroup_shader(m.words), g.feat, g.limits);
        const uint32_t n = color_count(m);
        std::vector<VkFormat> formats(n, VK_FORMAT_UNDEFINED);
        for (const Resource& r : res) if (r.attachment) formats[r.location] = r.image.format;
        VkPipelineRenderingCreateInfo rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        rci.colorAttachmentCount = n;
        rci.pColorAttachmentFormats = formats.data();
        VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        // the triangle winds clockwise in framebuffer space: front-facing with CLOCKWISE
        rs.frontFace = back_facing ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        std::vector<VkPipelineColorBlendAttachmentState> blend(n);
        for (auto& b : blend) b = {VK_FALSE, {}, {}, {}, {}, {}, {}, 0};
        for (const ShaderIo& io : m.refl.outputs)   // only the channels the shader writes: the rest keep the pattern
            blend[io.location].colorWriteMask = (1u << std::min(4u, io.components)) - 1u;
        VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = n;
        cb.pAttachments = blend.data();
        const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        ds.dynamicStateCount = 2;
        ds.pDynamicStates = dyn;
        VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rci};
        gi.stageCount = 2;
        gi.pStages = st;
        if (g.pexe) gi.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
        gi.pVertexInputState = &vi;
        gi.pInputAssemblyState = &ia;
        gi.pViewportState = &vp;
        gi.pRasterizationState = &rs;
        gi.pMultisampleState = &ms;
        gi.pColorBlendState = &cb;
        gi.pDynamicState = &ds;
        gi.layout = layout;
        const VkResult pr = vkCreateGraphicsPipelines(g.dev, VK_NULL_HANDLE, 1, &gi, nullptr, &pipe);
        vkDestroyShaderModule(g.dev, vs, nullptr);
        vkDestroyShaderModule(g.dev, fs, nullptr);
        if (pr != VK_SUCCESS) { pipe = VK_NULL_HANDLE; why = "pipeline creation failed (" + std::to_string(pr) + ")"; return false; }
        capture_stats(pipe, VK_SHADER_STAGE_FRAGMENT_BIT);
        return true;
    }

    // The patched vertex shader (vs_words) alone, rasterizer discard, one R32G32B32A32 vertex buffer per attribute location.
    bool vertex_pipeline(const Module& m, const std::vector<Resource>& res, VkPipelineLayout layout, VkPipeline& pipe, std::string& why) {
        VkShaderModule vs = VK_NULL_HANDLE;
        VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smi.codeSize = vs_words.size() * 4;
        smi.pCode = vs_words.data();
        if (vkCreateShaderModule(g.dev, &smi, nullptr, &vs) != VK_SUCCESS) { why = "shader module creation failed"; return false; }
        VkPipelineShaderStageCreateInfo st = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        st.stage = VK_SHADER_STAGE_VERTEX_BIT;
        st.module = vs;
        st.pName = m.refl.entry.empty() ? "main" : m.refl.entry.c_str();
        VkPipelineShaderStageRequiredSubgroupSizeCreateInfo sgs{};
        gpu::require_guest_subgroup(st, sgs, gpu::subgroup_shader(m.words), g.feat, g.limits);
        std::vector<VkVertexInputBindingDescription> binds;
        std::vector<VkVertexInputAttributeDescription> attrs;
        for (const Resource& r : res) {
            if (!r.attribute) continue;
            binds.push_back({r.location, 16, VK_VERTEX_INPUT_RATE_VERTEX});
            attrs.push_back({r.location, r.location, r.image.format, 0});
        }
        VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        vi.vertexBindingDescriptionCount = static_cast<uint32_t>(binds.size());
        vi.pVertexBindingDescriptions = binds.data();
        vi.vertexAttributeDescriptionCount = static_cast<uint32_t>(attrs.size());
        vi.pVertexAttributeDescriptions = attrs.data();
        VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.rasterizerDiscardEnable = VK_TRUE;
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        ds.dynamicStateCount = 2;
        ds.pDynamicStates = dyn;
        VkPipelineRenderingCreateInfo rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rci};
        gi.stageCount = 1;
        gi.pStages = &st;
        if (g.pexe) gi.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
        gi.pVertexInputState = &vi;
        gi.pInputAssemblyState = &ia;
        gi.pViewportState = &vp;
        gi.pRasterizationState = &rs;
        gi.pMultisampleState = &ms;
        gi.pDynamicState = &ds;
        gi.layout = layout;
        const VkResult pr = vkCreateGraphicsPipelines(g.dev, VK_NULL_HANDLE, 1, &gi, nullptr, &pipe);
        vkDestroyShaderModule(g.dev, vs, nullptr);
        if (pr != VK_SUCCESS) { pipe = VK_NULL_HANDLE; why = "pipeline creation failed (" + std::to_string(pr) + ")"; return false; }
        capture_stats(pipe, VK_SHADER_STAGE_VERTEX_BIT);
        return true;
    }

    bool dispatch(const Module& m, std::vector<Resource>& res, uint32_t gx, uint32_t gy, uint32_t gz, std::string& why) {
        // every object of this dispatch, destroyed on every way out
        struct Objs {
            VkDevice d;
            std::vector<VkDescriptorSetLayout> dsl;
            VkPipelineLayout layout = VK_NULL_HANDLE;
            VkPipeline pipe = VK_NULL_HANDLE;
            VkDescriptorPool dp = VK_NULL_HANDLE;
            ~Objs() {
                if (pipe) vkDestroyPipeline(d, pipe, nullptr);
                if (dp) vkDestroyDescriptorPool(d, dp, nullptr);
                if (layout) vkDestroyPipelineLayout(d, layout, nullptr);
                for (VkDescriptorSetLayout l : dsl) if (l) vkDestroyDescriptorSetLayout(d, l, nullptr);
            }
        } o{g.dev};
        const bool frag = m.refl.stage == ShaderStage::Fragment, vert = m.refl.stage == ShaderStage::Vertex;
        const VkShaderStageFlags stage_bit = frag ? VK_SHADER_STAGE_FRAGMENT_BIT : vert ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_COMPUTE_BIT;
        // descriptor set layouts by set number, from the reflection
        uint32_t max_set = 0;
        for (const DescriptorBinding& b : m.refl.bindings) max_set = std::max(max_set, b.set);
        std::vector<std::vector<VkDescriptorSetLayoutBinding>> per_set(m.refl.bindings.empty() ? 0 : max_set + 1);
        for (const DescriptorBinding& b : m.refl.bindings)
            per_set[b.set].push_back({b.binding, static_cast<VkDescriptorType>(b.type), b.count, stage_bit, nullptr});
        std::vector<VkDescriptorSetLayout>& dsl = o.dsl;
        dsl.assign(per_set.size(), VK_NULL_HANDLE);
        for (size_t s = 0; s < per_set.size(); ++s) {
            VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            li.bindingCount = static_cast<uint32_t>(per_set[s].size());
            li.pBindings = per_set[s].data();
            VKCW(vkCreateDescriptorSetLayout(g.dev, &li, nullptr, &dsl[s]));
        }
        VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = static_cast<uint32_t>(dsl.size());
        pli.pSetLayouts = dsl.data();
        VkPipelineLayout& layout = o.layout;
        VKCW(vkCreatePipelineLayout(g.dev, &pli, nullptr, &layout));
        VkPipeline& pipe = o.pipe;
        if (frag) {
            if (!graphics_pipeline(m, res, layout, pipe, why)) return false;
        } else if (vert) {
            if (!vertex_pipeline(m, res, layout, pipe, why)) return false;
        } else {
            VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            smi.codeSize = m.words.size() * 4;
            smi.pCode = m.words.data();
            VkShaderModule sm;
            VKCW(vkCreateShaderModule(g.dev, &smi, nullptr, &sm));
            VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            ci.stage.module = sm;
            ci.stage.pName = m.refl.entry.empty() ? "main" : m.refl.entry.c_str();
            // the game's shaders assume 32-lane warps: the runtime's own rule (nvn_subgroup.h), for shaders that use subgroups
            VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rs{};
            gpu::require_guest_subgroup(ci.stage, rs, gpu::subgroup_shader(m.words), g.feat, g.limits);
            ci.layout = layout;
            if (g.pexe) ci.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
            const VkResult pr = vkCreateComputePipelines(g.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &pipe);
            vkDestroyShaderModule(g.dev, sm, nullptr);
            if (pr != VK_SUCCESS) { pipe = VK_NULL_HANDLE; why = "pipeline creation failed (" + std::to_string(pr) + ")"; return false; }
            capture_stats(pipe, VK_SHADER_STAGE_COMPUTE_BIT);
        }

        // descriptors
        std::vector<VkDescriptorPoolSize> sizes = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 64}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 64},
                                                   {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 64}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 64},
                                                   {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 64}, {VK_DESCRIPTOR_TYPE_SAMPLER, 64}};
        for (const DescriptorBinding& b : m.refl.bindings)   // the pool arrays' elements
            for (VkDescriptorPoolSize& ps : sizes)
                if (ps.type == static_cast<VkDescriptorType>(b.type)) ps.descriptorCount += b.count;
        VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpi.maxSets = static_cast<uint32_t>(std::max<size_t>(1, dsl.size()));
        dpi.poolSizeCount = static_cast<uint32_t>(sizes.size());
        dpi.pPoolSizes = sizes.data();
        VkDescriptorPool& dp = o.dp;
        VKCW(vkCreateDescriptorPool(g.dev, &dpi, nullptr, &dp));
        std::vector<VkDescriptorSet> sets(dsl.size());
        if (!dsl.empty()) {
            VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            dai.descriptorPool = dp;
            dai.descriptorSetCount = static_cast<uint32_t>(dsl.size());
            dai.pSetLayouts = dsl.data();
            VKCW(vkAllocateDescriptorSets(g.dev, &dai, sets.data()));
        }
        std::vector<VkDescriptorBufferInfo> bis(res.size());
        std::vector<VkDescriptorImageInfo> iis(res.size());
        std::vector<VkWriteDescriptorSet> writes;
        std::vector<std::vector<VkDescriptorImageInfo>> pool_infos;   // every element of each pool array
        for (size_t i = 0; i < m.refl.bindings.size(); ++i) {   // the colour targets after them are not descriptors
            const DescriptorBinding& b = m.refl.bindings[i];
            VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = sets[b.set];
            w.dstBinding = b.binding;
            w.descriptorCount = 1;
            w.descriptorType = static_cast<VkDescriptorType>(b.type);
            if (b.count > 1) {   // a pool array: element e is texture e % kPoolTextures (samplers: all the point sampler)
                std::vector<VkImageView> views = {res[i].image.view};
                for (const Resource& r : res) if (r.pool_binding == static_cast<int>(i)) views.push_back(r.image.view);
                pool_infos.emplace_back(b.count);
                for (uint32_t e = 0; e < b.count; ++e)
                    pool_infos.back()[e] = {sampler, views[e % views.size()], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                w.descriptorCount = b.count;
                w.pImageInfo = pool_infos.back().data();
            } else if (b.type == DescriptorType::UniformBuffer || b.type == DescriptorType::StorageBuffer) {
                bis[i] = {res[i].buf.buf, 0, VK_WHOLE_SIZE};
                w.pBufferInfo = &bis[i];
            } else {
                iis[i] = {sampler, res[i].image.view, b.type == DescriptorType::StorageImage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                w.pImageInfo = &iis[i];
            }
            writes.push_back(w);
        }
        if (!writes.empty()) vkUpdateDescriptorSets(g.dev, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);

        // record: upload images, dispatch, copy storage images back
        VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = g.pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        VkCommandBuffer cb;
        VKCW(vkAllocateCommandBuffers(g.dev, &cai, &cb));
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) { vkFreeCommandBuffers(g.dev, g.pool, 1, &cb); why = "vkBeginCommandBuffer failed"; return false; }
        auto barrier = [&](VkImage img, uint32_t layers, VkImageLayout from, VkImageLayout to) {
            VkImageMemoryBarrier2 ib = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            ib.srcStageMask = ib.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            ib.srcAccessMask = ib.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            ib.oldLayout = from;
            ib.newLayout = to;
            ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib.image = img;
            ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
            VkDependencyInfo d = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            d.imageMemoryBarrierCount = 1;
            d.pImageMemoryBarriers = &ib;
            vkCmdPipelineBarrier2(cb, &d);
        };
        for (size_t i = 0; i < res.size(); ++i) {
            Image& im = res[i].image;
            if (!im.img) continue;
            barrier(im.img, im.layers, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy c{};
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, im.layers};
            c.imageExtent = im.extent;
            vkCmdCopyBufferToImage(cb, res[i].buf.buf, im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            barrier(im.img, im.layers, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    res[i].attachment ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                    : res[i].type == DescriptorType::StorageImage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        const VkPipelineBindPoint bp = frag || vert ? VK_PIPELINE_BIND_POINT_GRAPHICS : VK_PIPELINE_BIND_POINT_COMPUTE;
        vkCmdBindPipeline(cb, bp, pipe);
        if (!sets.empty()) vkCmdBindDescriptorSets(cb, bp, layout, 0, static_cast<uint32_t>(sets.size()), sets.data(), 0, nullptr);
        if (frag) {   // one triangle over the targets, which keep their pattern where the shader writes nothing
            std::vector<VkRenderingAttachmentInfo> ca(color_count(m));
            for (VkRenderingAttachmentInfo& c : ca) c = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            for (const Resource& r : res) {
                if (!r.attachment) continue;
                VkRenderingAttachmentInfo& c = ca[r.location];
                c.imageView = r.image.view;
                c.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                c.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                c.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            }
            VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea = {{0, 0}, {kTargetSize, kTargetSize}};
            ri.layerCount = 1;
            ri.colorAttachmentCount = static_cast<uint32_t>(ca.size());
            ri.pColorAttachments = ca.data();
            vkCmdBeginRendering(cb, &ri);
            const VkViewport vp = {0, 0, static_cast<float>(kTargetSize), static_cast<float>(kTargetSize), 0, 1};
            const VkRect2D sc = {{0, 0}, {kTargetSize, kTargetSize}};
            vkCmdSetViewport(cb, 0, 1, &vp);
            vkCmdSetScissor(cb, 0, 1, &sc);
            vkCmdDraw(cb, 3, 1, 0, 0);
            vkCmdEndRendering(cb);
        } else if (vert) {   // kVerts vertices, rasterizer discard, outputs into the transform feedback buffers
            for (const Resource& r : res) {
                if (!r.attribute) continue;
                const VkDeviceSize zero = 0;
                vkCmdBindVertexBuffers(cb, r.location, 1, &r.buf.buf, &zero);
            }
            for (const Resource& r : res) {
                if (r.xfb < 0) continue;
                const VkDeviceSize zero = 0, size = r.buf.size;
                vkCmdBindTransformFeedbackBuffersEXT(cb, static_cast<uint32_t>(r.xfb), 1, &r.buf.buf, &zero, &size);
            }
            VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea = {{0, 0}, {1, 1}};
            ri.layerCount = 1;
            vkCmdBeginRendering(cb, &ri);
            const VkViewport vp = {0, 0, 1, 1, 0, 1};
            const VkRect2D sc = {{0, 0}, {1, 1}};
            vkCmdSetViewport(cb, 0, 1, &vp);
            vkCmdSetScissor(cb, 0, 1, &sc);
            vkCmdBeginTransformFeedbackEXT(cb, 0, 0, nullptr, nullptr);
            vkCmdDraw(cb, kVerts, 1, 0, 0);
            vkCmdEndTransformFeedbackEXT(cb, 0, 0, nullptr, nullptr);
            vkCmdEndRendering(cb);
        } else {
            vkCmdDispatch(cb, gx, gy, gz);
        }
        VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT;   // the copies below; the host read gets its own barrier at the end
        VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.memoryBarrierCount = 1;
        dep.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cb, &dep);
        for (size_t i = 0; i < res.size(); ++i) {
            Image& im = res[i].image;
            if (!im.img || res[i].type != DescriptorType::StorageImage) continue;
            barrier(im.img, im.layers, res[i].attachment ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkBufferImageCopy c{};
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, im.layers};
            c.imageExtent = im.extent;
            vkCmdCopyImageToBuffer(cb, im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, res[i].buf.buf, 1, &c);
        }
        mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;   // HOST_READ is valid only with the host stage
        mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        vkCmdPipelineBarrier2(cb, &dep);
        if (vkEndCommandBuffer(cb) != VK_SUCCESS) { vkFreeCommandBuffers(g.dev, g.pool, 1, &cb); why = "vkEndCommandBuffer failed"; return false; }
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        const VkResult sr = vkQueueSubmit(g.queue, 1, &si, VK_NULL_HANDLE);
        const VkResult wr = sr == VK_SUCCESS ? vkQueueWaitIdle(g.queue) : sr;
        vkFreeCommandBuffers(g.dev, g.pool, 1, &cb);
        if (wr != VK_SUCCESS) {
            device_lost = wr == VK_ERROR_DEVICE_LOST;
            why = "GPU error " + std::to_string(wr) + (wr == VK_ERROR_DEVICE_LOST ? " (device lost: the run stops)" : "");
            return false;
        }
        return true;
    }
};

// First difference between two output sets, or empty when equal; *differing counts the differing words (a size or key mismatch counts).
// With tol (A against B under --tol-ulp), a float word within the tolerance counts as equal and is tallied in tol.
std::string first_difference(const Outputs& a, const Outputs& b, size_t* differing, Tolerance* tol = nullptr) {
    std::string first;
    *differing = 0;
    auto note = [&](const std::string& t, size_t n) { if (first.empty()) first = t; *differing += n; };
    for (const auto& [key, oa] : a) {
        auto it = b.find(key);
        if (it == b.end()) { note(key + ": not written by B", 1); continue; }
        const auto& wa = oa.words;
        const auto& wb = it->second.words;
        if (wa.size() != wb.size())
            note(key + ": " + std::to_string(wa.size()) + " words in A, " + std::to_string(wb.size()) + " in B", 1);
        for (size_t i = 0; i < std::min(wa.size(), wb.size()); ++i) {
            const bool is_float = i < oa.nan_words.size() ? oa.nan_words[i] != 0 : oa.nan_ok;   // float words are the NaN-tolerant ones
            if (words_equal(wa[i], wb[i], is_float)) continue;
            if (tol && tol->ulp && is_float) {
                const uint64_t u = ulp_distance(wa[i], wb[i]);
                float fa, fb;
                std::memcpy(&fa, &wa[i], 4);
                std::memcpy(&fb, &wb[i], 4);
                const double ad = u == UINT64_MAX ? 0.0 : std::fabs(static_cast<double>(fa) - static_cast<double>(fb));
                // the abs rule only where a side is a normal float: integer data bitcast into float slots is denormal (or 0) as a
                // float, and an abs tolerance would accept any two small integers
                auto denormal_or_zero = [](uint32_t x) { return (x & 0x7f800000u) == 0; };
                const bool abs_ok = u != UINT64_MAX && ad <= tol->abs && !(denormal_or_zero(wa[i]) && denormal_or_zero(wb[i]));
                if (u <= tol->ulp || abs_ok) {
                    ++tol->close;
                    if (u <= tol->ulp) tol->max_ulp = std::max(tol->max_ulp, u);
                    else { ++tol->by_abs; tol->max_abs = std::max(tol->max_abs, ad); }
                    if (((wa[i] | wb[i]) & 0x7fffffffu) == 0) ++tol->zero_sign;
                    continue;
                }
            }
            {
                if (!first.empty()) { ++*differing; continue; }   // only the first difference is spelt out
                char t[160];
                std::snprintf(t, sizeof t, "%s word %zu: A 0x%08x B 0x%08x", key.c_str(), i, wa[i], wb[i]);
                note(t, 1);
            }
        }
    }
    for (const auto& kv : b)
        if (!a.count(kv.first)) note(kv.first + ": not written by A", 1);
    return first;
}

// Output words the dispatch changed (0: the shader wrote nothing these inputs could show, so a pass would prove nothing).
size_t changed_words(const Outputs& o) {
    size_t n = 0;
    for (const auto& kv : o)
        for (size_t i = 0; i < std::min(kv.second.words.size(), kv.second.init.size()); ++i) n += kv.second.words[i] != kv.second.init[i];
    return n;
}

// --cbuf-values: the shader hash a values file is named for (<hash>.baked.tsv, cbuf_census_<hash>.tsv, <hash>.tsv), or empty when the name
// is not a hex hash. The files hold no hash column: the name is how a single file given with several shaders is matched to one.
std::string cbuf_file_hash(const fs::path& p) {
    std::string n = p.filename().string();
    if (n.compare(0, 12, "cbuf_census_") == 0) n = n.substr(12);
    for (const char* suf : {".tsv", ".baked"})
        if (n.size() > std::strlen(suf) && n.compare(n.size() - std::strlen(suf), std::string::npos, suf) == 0) n.resize(n.size() - std::strlen(suf));
    if (n.size() < 6) return std::string();
    for (char& c : n) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (!std::isxdigit(static_cast<unsigned char>(c))) return std::string();
    }
    return n;
}

// --cbuf-values: the file for `hash` (a file as given; in a folder <hash>.baked.tsv, else cbuf_census_<hash>.tsv), read by its header:
// bank, word, first (hex) and, when there, constant (only "yes" rows: a census lists changing words too). Empty when there is none, and
// when a single file is named for another shader (its rows belong to that shader only; main refuses a file whose name holds no hash when
// several shaders are verified).
std::map<std::string, std::vector<std::pair<uint32_t, uint32_t>>> load_cbuf_values(const std::string& where, const std::string& hash, std::string& file,
                                                                                     std::string& err) {
    std::map<std::string, std::vector<std::pair<uint32_t, uint32_t>>> out;
    std::error_code ec;
    fs::path p = where;
    if (fs::is_directory(p, ec)) {
        p = fs::path(where) / (hash + ".tsv");
        if (!fs::exists(p, ec)) p = fs::path(where) / (hash + ".baked.tsv");
        if (!fs::exists(p, ec)) p = fs::path(where) / ("cbuf_census_" + hash + ".tsv");
    } else if (const std::string fh = cbuf_file_hash(p); !fh.empty() && hash.compare(0, fh.size(), fh) != 0) {
        return out;   // named for another shader
    }
    if (!fs::exists(p, ec)) return out;
    file = p.filename().string();
    std::istringstream in(read_text(p));
    std::string line;
    if (!std::getline(in, line)) { err = file + " is empty"; return out; }
    if (line.compare(0, 3, "\xEF\xBB\xBF") == 0) line.erase(0, 3);   // a UTF-8 byte-order mark (PowerShell 5's -Encoding UTF8)
    auto split = [](const std::string& l) {
        std::vector<std::string> f;
        size_t k = 0;
        for (size_t j; (j = l.find('\t', k)) != std::string::npos; k = j + 1) f.push_back(l.substr(k, j - k));
        f.push_back(l.substr(k));
        for (std::string& x : f) while (!x.empty() && (x.back() == '\r' || x.back() == '\n')) x.pop_back();
        return f;
    };
    const std::vector<std::string> head = split(line);
    auto col = [&](const char* name) { for (size_t i = 0; i < head.size(); ++i) if (head[i] == name) return static_cast<int>(i); return -1; };
    const int cb = col("bank"), cw = col("word"), cf = col("first"), cc = col("constant");
    if (cb < 0 || cw < 0 || cf < 0) { err = file + " has no bank, word and first columns (tab-separated header; UTF-16 files are not read)"; return out; }
    while (std::getline(in, line)) {
        const std::vector<std::string> f = split(line);
        if (static_cast<int>(f.size()) <= std::max({cb, cw, cf, cc})) continue;
        if (cc >= 0 && f[cc] != "yes") continue;
        std::string bank = f[cb];   // 3, c3 or cb3
        if (bank.compare(0, 2, "cb") == 0) bank.erase(0, 2);
        else if (!bank.empty() && bank[0] == 'c') bank.erase(0, 1);
        out["cb" + bank].emplace_back(static_cast<uint32_t>(std::strtoul(f[cw].c_str(), nullptr, 10)),
                                       static_cast<uint32_t>(std::strtoul(f[cf].c_str(), nullptr, 16)));
    }
    return out;
}

Result verify(Verifier& v, const Folder& fa, const Folder* fb, const std::string& hash, const Args& args) {
    Result r;
    std::string cbuf_file;
    std::string cbuf_err;
    v.cbuf_vals = args.cbuf_values.empty() ? decltype(v.cbuf_vals){} : load_cbuf_values(args.cbuf_values, hash, cbuf_file, cbuf_err);
    if (!cbuf_err.empty()) { r.status = "error"; r.detail = "--cbuf-values: " + cbuf_err; return r; }   // never a silently unsteered run
    size_t cbuf_words = 0;
    for (const auto& kv : v.cbuf_vals) cbuf_words += kv.second.size();
    std::string cbuf_note;   // filled after the first run: how many of the listed words were written into a bound uniform buffer
    Module a = load_module(fa, hash);
    if (!a.error.empty()) { r.detail = "A: " + a.error; return r; }
    Module b;
    if (fb) {
        if (!fs::exists(fb->dir / (hash + ".spv"))) { r.status = "missing"; r.detail = "not in B"; return r; }
        b = load_module(*fb, hash);
        if (!b.error.empty()) { r.detail = "B: " + b.error; return r; }
    }
    // seeded words a loop takes as its count would run it for hundreds of millions of passes (a GPU reset): cap every loop, both sides
    verifyloopcap::Result la, lb;
    if (args.loop_cap)
        for (Module* m : {&a, fb ? &b : nullptr}) {
            if (!m) continue;
            std::vector<uint32_t> capped;
            std::string lwhy;
            if (!verifyloopcap::add(m->words, capped, args.loop_cap, m == &a ? la : lb, lwhy)) { r.detail = std::string(m == &a ? "A" : "B") + ": loop cap: " + lwhy; return r; }
            m->words.swap(capped);
        }
    // two loop shapes stop at different points when the budget runs out: a difference then would say nothing about the translations
    if (fb && args.loop_cap && (la.capped != lb.capped || la.skipped != lb.skipped)) {
        r.status = "unsupported";
        r.detail = "loop shapes differ (A " + std::to_string(la.capped) + " capped, " + std::to_string(la.skipped) + " not; B " +
                   std::to_string(lb.capped) + ", " + std::to_string(lb.skipped) + ")";
        return r;
    }
    const std::string loop_note = la.capped || la.skipped ? "; loops: " + std::to_string(la.capped) + " capped" + (la.skipped ? ", " + std::to_string(la.skipped) + " NOT capped" : "") : "";
    // one side without a results.tsv row: storage buffers are matched by the translator's slot on both sides
    const bool by_slot = fb && a.has_record != b.has_record;
    std::string why = v.unsupported(a, by_slot);
    if (why.empty() && fb) why = v.unsupported(b, by_slot);
    if (!why.empty()) { r.status = "unsupported"; r.detail = why; return r; }
    if (fb) {   // the inputs must be the same resources on both sides, or B would get other contents and "fail" for no reason
        auto inputs = [&](const Module& m) {
            std::vector<std::string> k;
            for (const DescriptorBinding& d : m.refl.bindings)
                if (d.type != DescriptorType::StorageBuffer && d.type != DescriptorType::StorageImage) k.push_back(meaning_key(d, by_slot));
            if (m.refl.stage == ShaderStage::Vertex)   // vertex attributes are seeded by location and type
                for (const ShaderIo& io : m.refl.inputs) k.push_back("attr" + std::to_string(io.location) + ":" + std::to_string(static_cast<int>(io.type)));
            std::sort(k.begin(), k.end());
            return k;
        };
        const auto ka = inputs(a), kb = inputs(b);
        if (ka != kb) {
            std::string only;
            for (const auto& k : ka) if (!std::binary_search(kb.begin(), kb.end(), k)) { only = "A has " + k; break; }
            for (const auto& k : kb) if (only.empty() && !std::binary_search(ka.begin(), ka.end(), k)) { only = "B has " + k; break; }
            r.status = "unsupported";
            r.detail = "input bindings do not match (" + only + ")";
            return r;
        }
    }
    // subgroup shaders the GPU cannot run 32 wide run at its own width: a pass then does not cover the game's 32-lane path
    auto native_width = [&](const Module& m) {
        const gpu::SubgroupShader sg = gpu::subgroup_shader(m.words);
        VkPipelineShaderStageCreateInfo st = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        st.stage = m.refl.stage == ShaderStage::Fragment ? VK_SHADER_STAGE_FRAGMENT_BIT
                 : m.refl.stage == ShaderStage::Vertex   ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_COMPUTE_BIT;
        VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rs{};
        return sg.used && !gpu::require_guest_subgroup(st, rs, sg, v.g.feat, v.g.limits);
    };
    const bool native = native_width(a) || (fb && native_width(b));
    size_t changed = 0;
    // --capture: every captured dispatch of this shader, each with every seed (the seeds then fill only what was not captured:
    // textures, images, buffers the capture lacks)
    const std::vector<Capture> caps = args.capture.empty() ? std::vector<Capture>{} : load_captures(args.capture, hash);
    size_t missed = 0;
    Tolerance tol;
    tol.ulp = args.tol_ulp;
    tol.abs = args.tol_abs;
    const int runs = caps.empty() ? args.seeds : args.seeds * static_cast<int>(caps.size());
    for (int s = 0; s < runs; ++s) {
        const Capture* cap = caps.empty() ? nullptr : &caps[static_cast<size_t>(s) / static_cast<size_t>(args.seeds)];
        const uint32_t seed = static_cast<uint32_t>(s % args.seeds + 1);
        const std::string where = cap ? "capture " + cap->name + " seed " + std::to_string(seed) : "seed " + std::to_string(seed);
        // each module twice: output that differs between two runs of one module is not deterministic and cannot be compared
        Outputs oa, oa2, ob, ob2;
        size_t n = 0;
        if (!v.run(a, by_slot, seed, args.groups, cap, oa, why) || !v.run(a, by_slot, seed, args.groups, cap, oa2, why)) { r.detail = "A: " + why; return r; }
        if (v.stats_a.empty()) v.stats_a = v.last_stats;
        if (cbuf_words && cbuf_note.empty())
            cbuf_note = "; " + std::to_string(v.cbuf_written) + " of " + std::to_string(cbuf_words) + " constant-bank words from " + cbuf_file +
                        " written (the rest matched no bound bank or lay past its size)";
        std::string d = first_difference(oa, oa2, &n);
        if (!d.empty()) { r.status = "nondeterministic"; r.detail = "A: " + where + ": " + d + cbuf_note; return r; }
        changed += changed_words(oa);
        if (cap) missed = std::max(missed, v.cap_missed);
        if (!fb) continue;
        if (!v.run(b, by_slot, seed, args.groups, cap, ob, why) || !v.run(b, by_slot, seed, args.groups, cap, ob2, why)) { r.detail = "B: " + why; return r; }
        if (v.stats_b.empty()) v.stats_b = v.last_stats;
        d = first_difference(ob, ob2, &n);
        if (!d.empty()) { r.status = "nondeterministic"; r.detail = "B: " + where + ": " + d + cbuf_note; return r; }
        d = first_difference(oa, ob, &n, &tol);
        if (!d.empty()) {
            r.status = "fail";
            r.detail = where + ": " + std::to_string(n) + " words differ" + (tol.ulp ? " beyond the tolerance" : "") + "; first " + d + loop_note + cbuf_note;
            return r;
        }
    }
    if (changed == 0) {
        r.status = "untested";
        r.detail = "no output word changed in " + std::to_string(args.seeds) + " seeds" + (caps.empty() ? "" : " x " + std::to_string(caps.size()) + " captures") +
                   (missed ? "; " + std::to_string(missed) + " captured buffers matched no binding" : "") + loop_note + cbuf_note;
        return r;
    }
    // within tolerance but not bit-equal: "close", never "pass", so an exact check still reads as exact
    r.status = tol.close ? "close" : "pass";
    char tnote[224] = "";
    if (tol.close)
        std::snprintf(tnote, sizeof tnote, "; %zu float words not bit-equal, within tolerance (max %llu ulp; %zu by abs only, max %.3g; %zu +0/-0)",
                      tol.close, static_cast<unsigned long long>(tol.max_ulp), tol.by_abs, tol.max_abs, tol.zero_sign);
    r.detail = std::to_string(args.seeds) + " seeds" + (caps.empty() ? std::string() : " x " + std::to_string(caps.size()) + " captures") + ", " + std::to_string(changed) + " output words written" + (by_slot ? ", buffers matched by slot" : "") +
               (native ? ", native subgroup size (not 32)" : "") + loop_note +
               (missed ? "; " + std::to_string(missed) + " captured buffers matched no binding" : "") + cbuf_note + tnote;
    return r;
}

bool parse(int argc, char** argv, Args& a) {
    for (int i = 1; i < argc; ++i) {
        const std::string s = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (s == "--a") a.a = next();
        else if (s == "--b") a.b = next();
        else if (s == "--out") a.out = next();
        else if (s == "--capture") a.capture = next();
        else if (s == "--cbuf-values") a.cbuf_values = next();
        else if (s == "--all") a.all = true;
        else if (s == "--seeds") a.seeds = std::max(1, std::atoi(next().c_str()));
        else if (s == "--gpu") a.gpu = std::atoi(next().c_str());
        else if (s == "--finite") a.finite = true;
        else if (s == "--stats") a.stats = true;
        else if (s == "--tol-ulp") a.tol_ulp = static_cast<uint32_t>(std::max(0, std::atoi(next().c_str())));
        else if (s == "--tol-abs") a.tol_abs = static_cast<float>(std::max(0.0, std::atof(next().c_str())));
        else if (s == "--loop-cap") a.loop_cap = static_cast<uint32_t>(std::max(0, std::atoi(next().c_str())));
        else if (s == "--groups") a.groups = static_cast<uint32_t>(std::max(1, std::atoi(next().c_str())));
        else if (s == "--not-used") {   // one hash prefix per line; text after it (or a line starting with #) is a comment
            std::istringstream f(read_text(next()));
            std::string line;
            while (std::getline(f, line)) {
                const size_t e = line.find_first_of(" \t\r#");
                const std::string h = line.substr(0, e);
                if (!h.empty()) a.not_used.push_back(h);
            }
        } else if (s == "--hashes" || s == "--skip" || s == "--may-vary") {
            std::vector<std::string>& to = s == "--hashes" ? a.hashes : s == "--skip" ? a.skip : a.may_vary;
            std::string cur;
            for (const char c : next() + ",") {
                if (c == ',' || c == ' ') { if (!cur.empty()) to.push_back(cur); cur.clear(); }
                else cur.push_back(c);
            }
        } else {
            std::fprintf(stderr, "unknown argument %s\n", s.c_str());
            return false;
        }
    }
    return !a.a.empty() && (a.all || !a.hashes.empty() || !a.capture.empty());   // --capture alone: the captured shaders
}

}  // namespace

int main(int argc, char** argv) {
    Args args;
    if (!parse(argc, argv, args)) {
        std::fprintf(stderr, "usage: nxrt_shader_verify --a <spirv dir> [--b <spirv dir>] (--hashes h1,h2 | --all | --capture dir) [--skip h1,h2] [--not-used list.txt] [--may-vary h1,h2] [--seeds 8] [--groups 2] [--loop-cap 262144 (0: off)] [--finite] [--stats] [--tol-ulp N [--tol-abs X]] [--cbuf-values file.tsv|dir] [--gpu N] [--out report.tsv]\n");
        return 2;
    }
    if (args.tol_abs > 0.0f && !args.tol_ulp) { std::fprintf(stderr, "--tol-abs needs --tol-ulp (give --tol-ulp 0 is exact; use 1 or more)\n"); return 2; }
    if (args.tol_ulp && args.b.empty()) std::fprintf(stderr, "--tol-ulp has no effect without --b: A against itself is always compared exactly\n");
    if (args.tol_ulp)
        std::fprintf(stderr, "tolerance: float words of images, colour targets and vertex outputs within %u ulp or %g; buffers stay exact\n",
                     args.tol_ulp, static_cast<double>(args.tol_abs));
    g_finite = args.finite;
    g_stats = args.stats;
    Folder fa, fb;
    if (!fa.open(args.a)) { std::fprintf(stderr, "%s is not a folder\n", args.a.c_str()); return 2; }
    if (!args.b.empty() && !fb.open(args.b)) { std::fprintf(stderr, "%s is not a folder\n", args.b.c_str()); return 2; }
    // the hashes: the listed prefixes, or every module in A
    std::vector<std::string> hashes;
    for (const auto& e : fs::directory_iterator(fa.dir)) {
        if (e.path().extension() != ".spv") continue;
        const std::string h = e.path().stem().string();
        std::error_code cec;
        bool want = args.all || (args.hashes.empty() && !args.capture.empty() && fs::is_directory(fs::path(args.capture) / h, cec));
        for (const std::string& p : args.hashes) want = want || h.compare(0, p.size(), p) == 0;
        for (const std::string& p : args.skip) want = want && h.compare(0, p.size(), p) != 0;   // a shader that lost the device before
        if (want) hashes.push_back(h);
    }
    std::sort(hashes.begin(), hashes.end());
    if (!args.cbuf_values.empty()) {   // a single values file applies to the shader it is named for; one with no hash in its name to one shader only
        std::error_code cec;
        const fs::path cp = args.cbuf_values;
        if (!fs::is_directory(cp, cec)) {
            if (!fs::exists(cp, cec)) { std::fprintf(stderr, "--cbuf-values: %s does not exist\n", args.cbuf_values.c_str()); return 2; }
            if (hashes.size() > 1 && cbuf_file_hash(cp).empty()) {
                std::fprintf(stderr, "--cbuf-values: %s is one file and %zu shaders are verified, but its name holds no shader hash "
                             "(<hash>.baked.tsv or cbuf_census_<hash>.tsv): give one shader, or a folder of per-shader files\n",
                             args.cbuf_values.c_str(), hashes.size());
                return 2;
            }
            const std::string fh = cbuf_file_hash(cp);
            if (!fh.empty() && std::none_of(hashes.begin(), hashes.end(), [&](const std::string& h) { return h.compare(0, fh.size(), fh) == 0; }))
                std::fprintf(stderr, "--cbuf-values: %s is named for shader %s, which is not among those verified: its values are not used\n",
                             args.cbuf_values.c_str(), fh.c_str());
        }
    }
    Verifier v;
    if (!v.init(args.gpu)) return 1;
    std::fprintf(stderr, "GPU: %s; %zu shaders; %s\n", v.g.name.c_str(), hashes.size(), args.b.empty() ? "A against itself (determinism)" : "A against B");
    FILE* out = args.out.empty() ? stdout : std::fopen(args.out.c_str(), "w");
    if (!out) { std::fprintf(stderr, "cannot write %s\n", args.out.c_str()); return 2; }
    std::fprintf(out, "hash\tstatus\tdetail\n");
    std::map<std::string, int> totals;
    for (const std::string& h : hashes) {
        if (v.device_lost) {   // the device is gone: the rest are listed as not run, so a report never reads shorter than the list
            ++totals["not-run"];
            std::fprintf(out, "%s\tnot-run\tthe device was lost earlier in this run\n", h.c_str());
            continue;
        }
        auto listed = [&](const std::vector<std::string>& l) {
            for (const std::string& p : l) if (h.compare(0, p.size(), p) == 0) return true;
            return false;
        };
        if (listed(args.not_used)) {
            ++totals["not-used"];
            std::fprintf(out, "%s\tnot-used\tlisted in --not-used (the port never runs it)\n", h.c_str());
            continue;
        }
        v.stats_a.clear();
        v.stats_b.clear();
        Result r = verify(v, fa, args.b.empty() ? nullptr : &fb, h, args);
        if (args.stats && !v.stats_a.empty()) r.detail += "; A " + v.stats_a + (v.stats_b.empty() ? std::string() : "; B " + v.stats_b);
        if (r.status == "nondeterministic" && listed(args.may_vary)) r.status = "varies";   // known order-dependent results (--may-vary)
        ++totals[r.status];
        std::fprintf(out, "%s\t%s\t%s\n", h.c_str(), r.status.c_str(), r.detail.c_str());
        std::fflush(out);
        if (v.device_lost) std::fprintf(stderr, "device lost at %s: the remaining shaders are not run\n", h.c_str());
    }
    for (const auto& [k, n] : totals) std::fprintf(stderr, "%s %d\n", k.c_str(), n);
    if (out != stdout) std::fclose(out);
    return totals.count("fail") || totals.count("error") || totals.count("not-run") ? 1 : 0;
}
