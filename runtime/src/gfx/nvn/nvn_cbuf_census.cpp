// SPDX-License-Identifier: GPL-3.0-or-later
// [nvn] cbuf_census = "6385c299,ee541a5d": which constant-buffer words chosen shaders read and whether they change during play
// (declarations and the scheme in nvn_cbuf_census.h). Measurement only, off by default.
//
// The words a shader reads come from its SPIR-V: the translator declares every constant bank as a std140 block { vec4 data[4096]; }
// and reads it through OpAccessChain(block, 0, vec4 index, component) (tools/shaders/backend/Memory.cs), so a chain with constant
// indices names word 4 * index + component. A chain with a computed index (an indexed read, LDC with a register) makes the bank
// "dynamic": then every word from 0 up to [nvn] cbuf_census_max_words is tracked as well, as far as the bound buffer reaches.
//
// For every tracked word: the draws (or dispatches) that saw it, its first value, up to 16 distinct values, and whether it changed between
// two draws of one frame ("per-draw") or only between frames ("per-frame"). Values are read as the replay sees them: uniform blocks from
// guest memory when the draw is recorded (verify_capture reads them the same way), push constants from the replay's copy, c[1] from the
// block's constant data, compute c[0] as the runtime fills it. Not tracked (no rows): graphics c[0] (the runtime's fixed buffer), the
// translator's support buffer, banks of unknown source, uniform blocks a compute shader reads through a storage buffer.
//
// What the guest copy does not show: a GPU-ordered write (nvnCommandBufferUpdateUniformBuffer -> vkCmdUpdateBuffer, ~60 a frame; also
// fills, copies, storage and transform-feedback writes, everything the replay passes to gpu_wrote) changes the GPU's copy between draws
// while the census, reading guest memory at record time, may see one value. So every GPU write the replay records while the census is
// on (from start, not only in a window) is kept as an address range (cbuf_census_gpu_write), and a tracked uniform-block word whose bound
// address range overlaps one is marked updated (TSV: updated = yes, reason update-buffer / gpu-write) and never counted constant. This is
// conservative (a write of the same value, or one into a block before it was rebound elsewhere, also marks it); applying the update data
// to a CPU shadow would be exact but has to follow CPU writes and pool reuse as well, which the census cannot see. Draws with the bank
// not bound or not resolvable (unbound_draws) and draws whose bound size ends before a word (short_draws) also make words not constant.
//
// The TSV, cbuf_census_<hash>.tsv beside the log, one row per tracked word, is rewritten every kInterimFrames presented frames from the
// shader's first draw (a session that quits early, which never reaches replay_shutdown, still leaves one) and finally after
// cbuf_census_frames frames (or at shutdown), with one log line per bank then. Written to <file>.tmp and renamed. The TSV holds values
// the game wrote: it stays on the tester's disk.
#include "nvn_cbuf_census.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/log.h"

namespace nxrt::nvn::be::gpu {
namespace {

constexpr uint32_t kMaxDistinct = 16;
constexpr uint64_t kInterimFrames = 600;     // the TSV is rewritten this often (presented frames from the shader's first draw)
constexpr size_t kMaxRanges = 1u << 16;      // GPU-written ranges kept per kind; more: every uniform-block word counts as written

// Why a word is not a constant besides changing (Word::flags)
constexpr uint8_t kFlagUpdate = 1;      // a vkCmdUpdateBuffer (UpdateUniformBuffer, counters, events) wrote into its bound range
constexpr uint8_t kFlagGpuWrite = 2;    // another GPU write (storage, fill, copy, transform feedback, image copy) did

struct Word {
    uint32_t index = 0;          // 32-bit word of the bank
    bool fixed = false;          // read with constant indices (the baker can replace it); false: only through a dynamic index
    uint8_t flags = 0;           // kFlagUpdate | kFlagGpuWrite
    uint32_t draws = 0;
    uint32_t short_draws = 0;    // draws whose bound size ended before this word
    uint32_t first = 0, last = 0;
    uint8_t distinct = 0;        // up to kMaxDistinct (then "16+")
    bool more = false;           // more than kMaxDistinct distinct values
    bool changed = false, per_draw = false;
    uint32_t values[kMaxDistinct] = {};
};

struct Bank {
    uint32_t set = 0, binding = 0;
    int bank = -1;
    bool dynamic = false;
    bool uniform_block = false;  // read from guest memory at a bound address (GPU writes can change it unseen)
    std::vector<Word> words;     // sorted by index
    uint64_t draws = 0;
    uint64_t unbound_draws = 0;  // draws with the bank not bound or not resolvable (no data)
    uint64_t last_frame = UINT64_MAX;   // the frame of the last draw that recorded this bank
};

struct Entry {
    std::string hash;
    bool listed = false;
    bool done = false;           // the window is over and the final TSV written
    uint64_t first_frame = UINT64_MAX;
    std::vector<Bank> banks;     // made at the first record, from the SPIR-V
    bool analysed = false;
};

struct Cfg {
    std::vector<std::string> list;
    uint64_t frames = 3600;
    uint32_t max_words = 4096;
};

const Cfg& cfg() {
    static const Cfg c = [] {
        Cfg r;
        const std::string s = nxrt::config_get_str("nvn", "cbuf_census", "");
        for (size_t k = 0; k < s.size();) {
            size_t j = s.find(',', k);
            if (j == std::string::npos) j = s.size();
            std::string h = s.substr(k, j - k);
            h.erase(std::remove_if(h.begin(), h.end(), [](unsigned char ch) { return std::isspace(ch); }), h.end());
            for (char& ch : h) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));   // the hashes are lower case
            if (!h.empty()) r.list.push_back(h);
            k = j + 1;
        }
        r.frames = static_cast<uint64_t>(std::clamp<int64_t>(nxrt::config_get_int("nvn", "cbuf_census_frames", 3600), 1, 1000000000));
        r.max_words = static_cast<uint32_t>(std::clamp<int64_t>(nxrt::config_get_int("nvn", "cbuf_census_max_words", 4096), 4, 16384));
        if (!r.list.empty())
            NXLOG_I("nvn", "cbuf_census on: %zu hash prefixes, %llu frames from each shader's first draw (TSV rewritten every %llu), dynamic banks up to %u words; TSVs beside the log",
                    r.list.size(), static_cast<unsigned long long>(r.frames), static_cast<unsigned long long>(kInterimFrames), r.max_words);
        return r;
    }();
    return c;
}

// Render thread only. Keyed by the shader cache's ShaderInfo, which lives for the session (ShaderCache::by_hash_).
std::unordered_map<const ShaderInfo*, std::unique_ptr<Entry>> g_entries;
uint64_t g_frame = 0;
std::vector<bool> g_prefix_drawn;   // per listed prefix: some shader with it was recorded
bool g_undrawn_logged = false;

// GPU-written address ranges since the census started, merged: [0] vkCmdUpdateBuffer, [1] every other kind. lo -> hi.
std::map<uint64_t, uint64_t> g_written[2];
bool g_written_overflow[2] = {false, false};

void add_range(int kind, uint64_t lo, uint64_t hi) {
    if (g_written_overflow[kind] || hi <= lo) return;
    std::map<uint64_t, uint64_t>& m = g_written[kind];
    auto it = m.upper_bound(lo);
    if (it != m.begin()) {
        auto p = std::prev(it);
        if (p->second >= lo) {   // overlaps or touches the one before: grow that one
            if (p->second >= hi) return;
            lo = p->first;
            it = p;
        }
    }
    while (it != m.end() && it->first <= hi) {   // swallow the ones it overlaps or touches
        hi = std::max(hi, it->second);
        it = m.erase(it);
    }
    m[lo] = hi;
    if (m.size() > kMaxRanges) {
        g_written_overflow[kind] = true;
        m.clear();
        NXLOG_W("nvn", "cbuf_census: more than %zu GPU-written ranges (%s): from now every uniform-block word counts as written", kMaxRanges,
                kind == 0 ? "update-buffer" : "other GPU writes");
    }
}

// Marks the words of `bk` (bound at [addr, addr + bytes)) that a recorded GPU write overlaps.
void mark_written(Bank& bk, uint64_t addr, uint64_t bytes) {
    for (int kind = 0; kind < 2; ++kind) {
        const uint8_t flag = kind == 0 ? kFlagUpdate : kFlagGpuWrite;
        if (g_written_overflow[kind]) {
            for (Word& w : bk.words) w.flags |= flag;
            continue;
        }
        const std::map<uint64_t, uint64_t>& m = g_written[kind];
        if (m.empty()) continue;
        const uint64_t end = addr + bytes;
        auto it = m.upper_bound(addr);
        if (it != m.begin()) --it;
        for (; it != m.end() && it->first < end; ++it) {
            if (it->second <= addr) continue;
            const uint64_t lo = std::max(it->first, addr) - addr, hi = std::min(it->second, end) - addr;
            const uint32_t wlo = static_cast<uint32_t>(lo / 4), whi = static_cast<uint32_t>((hi + 3) / 4);
            auto w = std::lower_bound(bk.words.begin(), bk.words.end(), wlo, [](const Word& x, uint32_t v) { return x.index < v; });
            for (; w != bk.words.end() && w->index < whi; ++w) w->flags |= flag;
        }
    }
}

Entry& entry_of(const ShaderInfo* s) {
    std::unique_ptr<Entry>& e = g_entries[s];
    if (!e) {
        e = std::make_unique<Entry>();
        e->hash = s->hash;
        for (const std::string& pre : cfg().list) e->listed |= s->hash.compare(0, pre.size(), pre) == 0;
    }
    return *e;
}

// The words each uniform block of `spv` reads with constant indices, and the blocks read through a computed index.
struct Reads {
    std::unordered_map<uint64_t, std::vector<uint32_t>> words;   // (set << 32 | binding) -> word indices (unsorted, repeats)
    std::unordered_map<uint64_t, bool> dynamic;
};

Reads analyse(const std::vector<uint32_t>& spv) {
    Reads r;
    if (spv.size() < 5) return r;
    std::unordered_map<uint32_t, uint32_t> set_of, binding_of, constant;
    std::unordered_map<uint32_t, uint64_t> chain_var;   // access chains into a block: their block's key (a chain on a chain is dynamic)
    // decorations first (they come before the code), constants, then the chains
    for (size_t i = 5; i < spv.size();) {
        const uint32_t w0 = spv[i], op = w0 & 0xffff, n = w0 >> 16;
        if (n == 0 || i + n > spv.size()) break;
        const uint32_t* a = &spv[i + 1];
        if (op == 71 && n >= 4) {   // OpDecorate target decoration value
            if (a[1] == 34) set_of[a[0]] = a[2];        // DescriptorSet
            else if (a[1] == 33) binding_of[a[0]] = a[2];   // Binding
        } else if (op == 43 && n == 4) {   // OpConstant type id value (32-bit)
            constant[a[1]] = a[2];
        }
        i += n;
    }
    auto key_of = [&](uint32_t var, uint64_t& key) {
        auto s = set_of.find(var), b = binding_of.find(var);
        if (s == set_of.end() || b == binding_of.end()) return false;
        key = (static_cast<uint64_t>(s->second) << 32) | b->second;
        return true;
    };
    for (size_t i = 5; i < spv.size();) {
        const uint32_t w0 = spv[i], op = w0 & 0xffff, n = w0 >> 16;
        if (n == 0 || i + n > spv.size()) break;
        const uint32_t* a = &spv[i + 1];
        if ((op == 65 || op == 66) && n >= 4) {   // OpAccessChain / OpInBoundsAccessChain: type id base indexes...
            const uint32_t base = a[2];
            const uint32_t nidx = n - 4;
            uint64_t key = 0;
            if (auto c = chain_var.find(base); c != chain_var.end()) {
                r.dynamic[c->second] = true;   // a chain on a chain: not the translator's shape, count it as dynamic
            } else if (key_of(base, key)) {
                chain_var[a[1]] = key;
                const uint32_t* idx = a + 3;
                auto cval = [&](uint32_t k, uint32_t& v) { auto it = constant.find(idx[k]); if (it == constant.end()) return false; v = it->second; return true; };
                uint32_t m = 0, el = 0, comp = 0;
                if (nidx >= 2 && cval(0, m) && m == 0 && cval(1, el)) {
                    if (nidx == 2) for (uint32_t c = 0; c < 4; ++c) r.words[key].push_back(4 * el + c);   // a whole vec4
                    else if (nidx == 3 && cval(2, comp) && comp < 4) r.words[key].push_back(4 * el + comp);
                    else r.dynamic[key] = true;
                } else {
                    r.dynamic[key] = true;
                }
            }
        }
        i += n;
    }
    return r;
}

// The banks the census tracks: constant data c[1], push constants, uniform blocks, and c[0] of a compute shader (the runtime fills it
// per dispatch). Not graphics c[0], the support buffer or banks of unknown source (cbuf_census_note never reads them).
bool tracked(const ShaderInfo& s, const DescriptorBinding& d) {
    switch (d.nvn.source) {
    case NvnSource::ConstantData: case NvnSource::PushConstants: case NvnSource::UniformBlock: return true;
    case NvnSource::DriverConstants: return s.stage == ShaderStage::Compute;
    default: return false;
    }
}

const char* bank_name(char* buf, size_t n, int bank) {
    if (bank >= 0) std::snprintf(buf, n, "c%d", bank);
    else std::snprintf(buf, n, "c?");
    return buf;
}

// The word can be baked: seen, one value, never written by the GPU, bound and long enough in every draw of its bank.
bool is_constant(const Bank& b, const Word& w) {
    return w.draws && !w.changed && !w.flags && !w.short_draws && !b.unbound_draws;
}

// Writes the TSV of `e` (to <file>.tmp, then renamed over the last one). `final`: the window is over; logs one line per bank and frees
// the banks. Otherwise logs one line.
void write(Entry& e, const char* why, bool final) {
    if (e.done) return;
    namespace fs = std::filesystem;
    const char* lp = nxrt::log_path();
    const fs::path dir = (lp && *lp) ? fs::path(lp).parent_path() : fs::path();
    const fs::path file = dir / ("cbuf_census_" + e.hash + ".tsv");
    fs::path tmp = file;
    tmp += ".tmp";
    bool ok = false;
    {
        std::ofstream f(tmp, std::ios::trunc);
        if (f) {
            f << "bank\tset\tbinding\tword\toffset\tstatic\tdraws\tdistinct\tconstant\tper_frame_only\tfirst\tvalues\tupdated\tunbound_draws\tshort_draws\treason\n";
            for (const Bank& b : e.banks) {
                for (const Word& w : b.words) {
                    char line[640];
                    std::string vals;
                    for (uint32_t k = 0; k < w.distinct && k < 4; ++k) {
                        char t[16];
                        std::snprintf(t, sizeof t, "%s%08x", k ? "," : "", w.values[k]);
                        vals += t;
                    }
                    if (w.distinct > 4 || w.more) vals += ",...";
                    std::string reason;
                    auto add = [&](const char* r) { if (!reason.empty()) reason += ','; reason += r; };
                    if (!w.draws) add("not-seen");
                    if (w.changed) add(w.per_draw ? "per-draw" : "per-frame");
                    if (w.flags & kFlagUpdate) add("update-buffer");
                    if (w.flags & kFlagGpuWrite) add("gpu-write");
                    if (b.unbound_draws) add("unbound");
                    if (w.short_draws) add("beyond-size");
                    const bool constant = is_constant(b, w);
                    std::snprintf(line, sizeof line, "%d\t%u\t%u\t%u\t0x%x\t%s\t%u\t%s%u\t%s\t%s\t0x%08x\t%s\t%s\t%llu\t%u\t%s\n", b.bank, b.set, b.binding,
                                  w.index, w.index * 4, w.fixed ? "yes" : "no", w.draws, w.more ? ">" : "", static_cast<unsigned>(w.distinct),
                                  w.draws == 0 ? "-" : (constant ? "yes" : "no"), w.draws == 0 || !w.changed ? "-" : (w.per_draw ? "no" : "yes"),
                                  w.first, vals.empty() ? "-" : vals.c_str(), w.flags ? "yes" : "no", static_cast<unsigned long long>(b.unbound_draws),
                                  w.short_draws, reason.empty() ? "-" : reason.c_str());
                    f << line;
                }
            }
            f.close();
            ok = !f.fail();
        }
    }
    std::error_code ec;
    if (ok) fs::rename(tmp, file, ec);
    if (!ok || ec) NXLOG_W("nvn", "cbuf_census: cannot write %s", file.string().c_str());
    const uint64_t frames = e.first_frame == UINT64_MAX ? 0 : g_frame - e.first_frame;
    uint32_t all_words = 0, all_constant = 0;
    for (const Bank& b : e.banks) {
        uint32_t constant = 0, per_frame = 0, per_draw = 0, unseen = 0, fixed = 0, written = 0, short_w = 0;
        for (const Word& w : b.words) {
            fixed += w.fixed;
            written += w.flags != 0;
            short_w += w.short_draws != 0;
            if (!w.draws) ++unseen;
            else if (is_constant(b, w)) ++constant;
            else if (w.changed && w.per_draw) ++per_draw;
            else if (w.changed) ++per_frame;
        }
        all_words += static_cast<uint32_t>(b.words.size());
        all_constant += constant;
        if (!final) continue;
        char bn[16];
        NXLOG_I("nvn", "cbuf_census: %s %s words %zu: %u constant, %u per-frame, %u per-draw, %u not seen; %u GPU-written, %u beyond the bound size; "
                "%llu of %llu draws unbound (%u read with constant indices%s; %llu frames, %s)",
                e.hash.c_str(), bank_name(bn, sizeof bn, b.bank), b.words.size(), constant, per_frame, per_draw, unseen, written, short_w,
                static_cast<unsigned long long>(b.unbound_draws), static_cast<unsigned long long>(b.draws + b.unbound_draws), fixed,
                b.dynamic ? ", also dynamically indexed" : "", static_cast<unsigned long long>(frames), why);
    }
    if (!final) {
        NXLOG_I("nvn", "cbuf_census: %s TSV rewritten after %llu of %llu frames: %u of %u words constant so far (%s)", e.hash.c_str(),
                static_cast<unsigned long long>(frames), static_cast<unsigned long long>(cfg().frames), all_constant, all_words, file.string().c_str());
        return;
    }
    if (e.banks.empty()) NXLOG_I("nvn", "cbuf_census: %s no tracked constant bank (%s)", e.hash.c_str(), why);
    NXLOG_I("nvn", "cbuf_census: %s written to %s", e.hash.c_str(), file.string().c_str());
    e.done = true;
    e.banks.clear();   // the memory back; done stays
    e.banks.shrink_to_fit();
}

// Logs each listed prefix no recorded shader has matched yet.
void log_undrawn(const char* what) {
    for (size_t k = 0; k < cfg().list.size(); ++k)
        if (k >= g_prefix_drawn.size() || !g_prefix_drawn[k])
            NXLOG_I("nvn", "cbuf_census: %s %s (no draw or dispatch with a constant bank by a shader with this hash prefix in %llu frames)",
                    cfg().list[k].c_str(), what, static_cast<unsigned long long>(g_frame));
}

}  // namespace

bool cbuf_census_on() {
    static const bool on = !cfg().list.empty();
    return on;
}

bool cbuf_census_listed(const ShaderInfo* s) {
    if (!s || !cbuf_census_on()) return false;
    static const ShaderInfo* last = nullptr;   // most draws repeat the last shader
    static Entry* last_e = nullptr;
    Entry* e = s == last ? last_e : &entry_of(s);
    last = s;
    last_e = e;
    return e->listed && !e->done;
}

void cbuf_census_gpu_write(uint64_t addr, uint64_t size, bool update) {
    if (!cbuf_census_on() || !size) return;
    add_range(update ? 0 : 1, addr, addr + size);
}

void cbuf_census_record(const ShaderInfo& s, const DescriptorBinding& b, const uint8_t* data, uint64_t bytes, uint64_t gpu_addr) {
    if (!cbuf_census_listed(&s)) return;
    Entry& e = entry_of(&s);
    if (!e.analysed) {
        e.analysed = true;
        e.first_frame = g_frame;
        if (g_prefix_drawn.size() != cfg().list.size()) g_prefix_drawn.assign(cfg().list.size(), false);
        for (size_t k = 0; k < cfg().list.size(); ++k)
            if (s.hash.compare(0, cfg().list[k].size(), cfg().list[k]) == 0) g_prefix_drawn[k] = true;
        const Reads r = analyse(s.spirv);
        for (const DescriptorBinding& d : s.refl.bindings) {
            if (d.type != DescriptorType::UniformBuffer || !d.used || !tracked(s, d)) continue;
            const uint64_t key = (static_cast<uint64_t>(d.set) << 32) | d.binding;
            Bank bk;
            bk.set = d.declared_set;
            bk.binding = d.declared_binding;
            bk.bank = d.nvn.bank;
            bk.uniform_block = d.nvn.source == NvnSource::UniformBlock;
            auto dy = r.dynamic.find(key);
            bk.dynamic = dy != r.dynamic.end() && dy->second;
            std::vector<uint32_t> idx;
            if (auto it = r.words.find(key); it != r.words.end()) idx = it->second;
            std::sort(idx.begin(), idx.end());
            idx.erase(std::unique(idx.begin(), idx.end()), idx.end());
            std::vector<uint32_t> all = idx;
            if (bk.dynamic) {
                for (uint32_t k = 0; k < cfg().max_words; ++k) all.push_back(k);
                std::sort(all.begin(), all.end());
                all.erase(std::unique(all.begin(), all.end()), all.end());
            }
            bk.words.resize(all.size());
            for (size_t k = 0; k < all.size(); ++k) {
                bk.words[k].index = all[k];
                bk.words[k].fixed = std::binary_search(idx.begin(), idx.end(), all[k]);
            }
            e.banks.push_back(std::move(bk));
        }
        NXLOG_I("nvn", "cbuf_census: %s first draw, %zu constant banks tracked", e.hash.c_str(), e.banks.size());
    }
    Bank* bk = nullptr;
    for (Bank& x : e.banks)
        if (x.set == b.declared_set && x.binding == b.declared_binding) { bk = &x; break; }
    if (!bk) return;   // not a tracked bank
    if (!data || !bytes) {
        ++bk->unbound_draws;   // not bound or not resolvable: the draw read something else (all its words count as not constant)
        return;
    }
    const bool same_frame = bk->last_frame == g_frame;
    bk->last_frame = g_frame;
    ++bk->draws;
    if (bk->uniform_block && gpu_addr) mark_written(*bk, gpu_addr, bytes);
    const uint64_t nwords = bytes / 4;
    for (Word& w : bk->words) {
        if (w.index >= nwords) {   // beyond what is bound in this draw
            ++w.short_draws;
            continue;
        }
        uint32_t v;
        std::memcpy(&v, data + 4ull * w.index, 4);
        if (w.draws++ == 0) {
            w.first = w.last = v;
            w.values[0] = v;
            w.distinct = 1;
            continue;
        }
        if (v == w.last) continue;
        w.changed = true;
        if (same_frame) w.per_draw = true;
        w.last = v;
        if (!w.more) {
            bool known = false;
            for (uint32_t k = 0; k < w.distinct; ++k) known |= w.values[k] == v;
            if (!known) {
                if (w.distinct < kMaxDistinct) w.values[w.distinct++] = v;
                else w.more = true;
            }
        }
    }
}

void cbuf_census_frame() {
    if (!cbuf_census_on()) return;
    ++g_frame;
    for (auto& [s, e] : g_entries) {
        if (!e->listed || e->done || !e->analysed) continue;
        const uint64_t f = g_frame - e->first_frame;
        if (f >= cfg().frames) write(*e, "window complete", true);
        else if (f % kInterimFrames == 0) write(*e, "", false);
    }
    if (g_frame == kInterimFrames && cfg().frames > kInterimFrames) log_undrawn("not drawn yet");
    if (g_frame == cfg().frames) {
        log_undrawn("never drawn");
        g_undrawn_logged = true;
    }
}

void cbuf_census_flush() {
    if (!cbuf_census_on()) return;
    for (auto& [s, e] : g_entries)
        if (e->listed && !e->done && e->analysed) write(*e, "at shutdown, window not complete", true);
    if (!g_undrawn_logged) log_undrawn("never drawn");
    g_undrawn_logged = true;
}

}  // namespace nxrt::nvn::be::gpu
