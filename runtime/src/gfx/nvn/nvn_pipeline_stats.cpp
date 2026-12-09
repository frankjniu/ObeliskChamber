// SPDX-License-Identifier: GPL-3.0-or-later
// [nvn] pipeline_stats: the driver's statistics of chosen pipelines next to the console's register counts (nvn_pipeline_stats.h).
#include "nvn_pipeline_stats.h"

#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/gfx.h"
#include "nxrt/log.h"
#include "nvn_gpu_internal.h"

namespace nxrt::nvn::be::gpu {
namespace {

constexpr const char* kTag = "nvn.pipe";

const std::vector<std::string>& listed_prefixes() {
    static const std::vector<std::string> v = [] {
        std::vector<std::string> out;
        std::string cur;
        for (const char c : config_get_str("nvn", "pipeline_stats", "") + " ") {
            if (c == ',' || c == ' ' || c == ';') {
                if (!cur.empty()) out.push_back(cur);
                cur.clear();
            } else {
                cur.push_back(c);
            }
        }
        return out;
    }();
    return v;
}

bool listed(const ShaderInfo* s) {
    if (!s) return false;
    for (const std::string& p : listed_prefixes())
        if (p == "all" || s->hash.compare(0, p.size(), p) == 0) return true;
    return false;
}

const char* stage_word(VkShaderStageFlags f) {
    if (f & VK_SHADER_STAGE_VERTEX_BIT) return "vs";
    if (f & VK_SHADER_STAGE_FRAGMENT_BIT) return "fs";
    if (f & VK_SHADER_STAGE_GEOMETRY_BIT) return "gs";
    if (f & VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT) return "tcs";
    if (f & VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT) return "tes";
    if (f & VK_SHADER_STAGE_COMPUTE_BIT) return "cs";
    return "?";
}

// Statistic names are the driver's own and may hold spaces or '='; the report tool splits on " | ".
std::string clean(const char* s) {
    std::string out;
    for (const char* p = s; *p && out.size() < 64; ++p) out.push_back(*p == '|' || *p == '\n' || *p == '=' ? ' ' : *p);
    return out;
}

std::string value_text(const VkPipelineExecutableStatisticKHR& st) {
    char b[48];
    switch (st.format) {
        case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR: return st.value.b32 ? "true" : "false";
        case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR: std::snprintf(b, sizeof b, "%" PRId64, st.value.i64); return b;
        case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR: std::snprintf(b, sizeof b, "%" PRIu64, st.value.u64); return b;
        case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR: std::snprintf(b, sizeof b, "%.3f", st.value.f64); return b;
        default: return "?";
    }
}

std::mutex g_mu;
std::unordered_map<std::string, uint32_t> g_seen;   // kind + shader combination -> pipelines made with it (g_mu)
constexpr size_t kMaxCombos = 20000;                // a bound on the log for `all`

}  // namespace

bool pipeline_stats_wanted(const StatsStage* stages, int n) {
    if (listed_prefixes().empty() || !device().features().pipeline_executable_info) return false;
    for (int i = 0; i < n; ++i)
        if (listed(stages[i].shader)) return true;
    return false;
}

void pipeline_stats_report(VkPipeline pipe, const char* kind, const StatsStage* stages, int n) {
    if (!pipe) return;
    if (!vkGetPipelineExecutablePropertiesKHR || !vkGetPipelineExecutableStatisticsKHR) {
        static std::atomic<bool> told{false};
        if (!told.exchange(true)) NXLOG_W(kTag, "pipeline stats: the driver's statistics functions were not loaded; nothing is reported");
        return;
    }
    std::string combo;
    for (int i = 0; i < n; ++i) {
        if (!stages[i].shader) continue;
        if (!combo.empty()) combo += ' ';
        combo += std::string(stage_word(stages[i].bit)) + "=" + stages[i].shader->hash;
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        const std::string seen = std::string(kind) + " " + combo;
        auto it = g_seen.find(seen);
        if (it != g_seen.end()) { ++it->second; return; }
        if (g_seen.size() >= kMaxCombos) {
            static bool told = false;
            if (!told) NXLOG_W(kTag, "pipeline stats: %zu shader combinations logged, the rest are left out ([nvn] pipeline_stats)", kMaxCombos);
            told = true;
            return;
        }
        g_seen.emplace(seen, 1u);
    }
    const VkDevice d = vkdev();
    VkPipelineInfoKHR pi = {VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR};
    pi.pipeline = pipe;
    uint32_t ne = 0;
    if (vkGetPipelineExecutablePropertiesKHR(d, &pi, &ne, nullptr) != VK_SUCCESS || ne == 0) {
        NXLOG_I(kTag, "pipeline stats: %s %s | the driver reports no executables", kind, combo.c_str());
        return;
    }
    std::vector<VkPipelineExecutablePropertiesKHR> props(ne, {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR});
    if (vkGetPipelineExecutablePropertiesKHR(d, &pi, &ne, props.data()) < VK_SUCCESS) return;
    props.resize(ne);
    for (uint32_t e = 0; e < ne; ++e) {
        // the translated shader of this executable: the one whose stage it covers (a driver may merge stages into one executable)
        const ShaderInfo* sh = nullptr;
        for (int i = 0; i < n && !sh; ++i)
            if ((props[e].stages & stages[i].bit) && stages[i].shader) sh = stages[i].shader;
        VkPipelineExecutableInfoKHR ei = {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR};
        ei.pipeline = pipe;
        ei.executableIndex = e;
        uint32_t ns = 0;
        std::string line;
        if (vkGetPipelineExecutableStatisticsKHR(d, &ei, &ns, nullptr) == VK_SUCCESS && ns > 0) {
            std::vector<VkPipelineExecutableStatisticKHR> st(ns, {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR});
            if (vkGetPipelineExecutableStatisticsKHR(d, &ei, &ns, st.data()) >= VK_SUCCESS) {
                st.resize(ns);
                for (const auto& s : st) line += " | " + clean(s.name) + "=" + value_text(s);
            }
        }
        if (line.empty()) line = " | no statistics";
        // a shader made from the key file before the game loaded it has no control section: the loaded one (same hash) may have it
        uint32_t console_regs = sh ? sh->control.console_regs : 0u;
        if (sh && !console_regs)
            if (const ShaderInfo* full = shader_cache().find_by_hash(sh->hash)) console_regs = full->control.console_regs;
        // edited: the module came from [nvn] edited_shaders (lighting_edit.py), not from the translator
        NXLOG_I(kTag, "pipeline stats: %s %s | exe=%s | stage=%s | shader=%s | edited=%d | console_regs=%u | subgroup=%u%s", kind, combo.c_str(),
                clean(props[e].name).c_str(), stage_word(props[e].stages), sh ? sh->hash.c_str() : "-", sh && shader_cache().edited_used(sh->hash) ? 1 : 0,
                console_regs, props[e].subgroupSize, line.c_str());
    }
}

}  // namespace nxrt::nvn::be::gpu
