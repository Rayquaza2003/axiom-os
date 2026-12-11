// AI activity monitor: which processes on this machine run AI, and what they use (GPU, CPU, memory, Neural
// Engine). Observe only; needs no special permission.
//
// A process counts as AI when it holds model weights (a model file named on its command line, or open or
// memory-mapped: GGUF, safetensors, Core ML, ONNX, ...) or Neural Engine memory. Counters are cumulative, so a
// report is the difference between two samples. Cloud AI apps run elsewhere and do not show here.
#include <set>

#include "shell.hpp"

namespace ax::monitor {

/// Smaller files with model magic bytes are fixtures or headers, not weights.
constexpr uint64_t MIN_MODEL_BYTES = 1 << 20;
/// A process this busy gets its open files searched for models even without GPU or Neural Engine use.
constexpr double BUSY_CPU_PCT = 20.0;

Sample sample() {
    auto gpu = platform::gpu_ns();
    auto procs = platform::proc_stats();
    return {platform::now(), std::move(procs), std::move(gpu)};
}

std::string size(uint64_t b) {
    if (b >= 1ull << 30) return std::format("{:.1f} GB", static_cast<double>(b) / static_cast<double>(1ull << 30));
    if (b >= 1ull << 20) return std::format("{} MB", b >> 20);
    return std::format("{} KB", b >> 10);
}

static std::optional<uint64_t> le_int(std::string_view h, size_t& at, size_t n) {
    if (at + n > h.size()) return std::nullopt;
    uint64_t v = 0;
    for (size_t i = n; i-- > 0;) v = v << 8 | static_cast<uint8_t>(h[at + i]);
    at += n;
    return v;
}

static std::optional<std::string_view> take(std::string_view h, size_t& at, uint64_t n) {
    if (n > h.size() || at + n > h.size()) return std::nullopt;
    auto s = h.substr(at, n);
    at += n;
    return s;
}

/// Steps over one GGUF metadata value of type `ty`.
static bool skip(std::string_view h, size_t& at, uint64_t ty) {
    auto fixed = [](uint64_t t) -> std::optional<uint64_t> {
        if (t == 0 || t == 1 || t == 7) return 1;
        if (t == 2 || t == 3) return 2;
        if (t >= 4 && t <= 6) return 4;
        if (t >= 10 && t <= 12) return 8;
        return std::nullopt;
    };
    uint64_t n;
    if (ty == 8) {
        auto len = le_int(h, at, 8);
        if (!len) return false;
        n = *len;
    } else if (ty == 9) {
        auto et = le_int(h, at, 4), count = le_int(h, at, 8);
        if (!et || !count) return false;
        if (auto sz = fixed(*et)) {
            if (*sz && *count > UINT64_MAX / *sz) return false;
            n = *count * *sz;
        } else {
            for (uint64_t i = 0; i < *count; i++)
                if (!skip(h, at, *et)) return false;
            return true;
        }
    } else {
        auto sz = fixed(ty);
        if (!sz) return false;
        n = *sz;
    }
    return take(h, at, n).has_value();
}

std::optional<std::string> gguf_name(std::string_view h) {
    size_t at = 8;  // magic, version
    auto tensors = le_int(h, at, 8), kvs = le_int(h, at, 8);
    if (!tensors || !kvs) return std::nullopt;
    for (uint64_t i = 0; i < std::min<uint64_t>(*kvs, 64); i++) {
        auto n = le_int(h, at, 8);
        if (!n) return std::nullopt;
        auto key = take(h, at, *n);
        auto ty = le_int(h, at, 4);
        if (!key || !ty) return std::nullopt;
        if (*key == "general.name" && *ty == 8) {
            auto len = le_int(h, at, 8);
            if (!len) return std::nullopt;
            auto v = take(h, at, *len);
            if (!v) return std::nullopt;
            return lossy(*v);
        }
        if (!skip(h, at, *ty)) return std::nullopt;
    }
    return std::nullopt;
}

/// safetensors: a little-endian u64 header length, then the JSON header.
static bool is_safetensors(std::string_view h) {
    if (h.size() < 9 || h[8] != '{') return false;
    size_t at = 0;
    auto n = le_int(h, at, 8).value_or(0);
    return n >= 2 && n < (100ull << 20);
}

/// "org/name" of a Hugging Face cache path (`.../models--org--name/blobs/<hash>`).
static std::optional<std::string> hf_repo(std::string_view path) {
    for (auto c : split(path, "/"))
        if (c.starts_with("models--")) return replace_all(std::string(c.substr(8)), "--", "/");
    return std::nullopt;
}

std::optional<std::pair<uint64_t, std::string>> model_file(const Path& path) {
    auto bytes = platform::file_len(path);
    if (!bytes) return std::nullopt;
    auto s = path.string();
    // compiled Core ML models are directories; the process maps the weight files inside
    for (auto c : split(s, "/"))
        if (c.ends_with(".mlmodelc") || c.ends_with(".mlpackage")) return std::pair(*bytes, std::string(c.substr(0, c.rfind('.'))) + " (Core ML)");
    auto ext = lower(path.extension().string());
    if (!ext.empty()) ext = ext.substr(1);
    std::string format;
    if (ext == "gguf" || ext == "ggml") format = "GGUF";
    else if (ext == "safetensors") format = "safetensors";
    else if (ext == "onnx") format = "ONNX";
    else if (ext == "tflite") format = "TFLite";
    else if (ext == "mlmodel") format = "Core ML";
    else if (ext == "pt" || ext == "pth" || ext == "ckpt") format = "PyTorch";
    else if (*bytes < MIN_MODEL_BYTES) return std::nullopt;
    else {
        auto h = platform::read_head(path, 9);
        if (!h) return std::nullopt;
        auto hs = str(*h);
        if (hs.starts_with("GGUF")) format = "GGUF";
        else if (is_safetensors(hs)) format = "safetensors";
        else return std::nullopt;
    }
    std::optional<std::string> name;
    if (format == "GGUF")
        if (auto h = platform::read_head(path, 1 << 16)) name = gguf_name(str(*h));
    if (!name) name = hf_repo(s);
    if (!name) name = path.has_filename() ? path.filename().string() : s;
    return std::pair(*bytes, std::format("{} ({} {})", *name, format, size(*bytes)));
}

/// Label of the largest model each process holds. Command lines are checked for every process, open files only
/// for `busy` ones (lsof is the slow part).
static std::map<int, std::string> models(const std::vector<int>& busy) {
    auto files = platform::open_files(busy);
    // ponytail: whitespace-split command lines, so a model path with spaces is found only when open or mapped
    for (auto& [pid, cmd] : platform::command_lines()) {
        auto toks = split_ws(cmd);
        for (size_t i = 1; i < toks.size(); i++) {
            std::string t = toks[i];
            if (auto eq = t.rfind('='); eq != std::string::npos) t = t.substr(eq + 1);
            if (t.starts_with('/')) files.emplace_back(pid, Path(t));
        }
    }
    std::set<std::pair<int, std::string>> seen;
    std::map<int, std::pair<uint64_t, std::string>> best;
    for (auto& [pid, f] : files) {
        if (!seen.insert({pid, f.string()}).second) continue;
        if (auto m = model_file(f)) {
            auto& e = best[pid];
            if (m->first >= e.first) e = *m;
        }
    }
    std::map<int, std::string> out;
    for (auto& [pid, m] : best) out[pid] = m.second;
    return out;
}

Report report(const Sample& a, const Sample& b, bool all) {
    double w = std::max(b.at - a.at, 1e-3);
    auto pct = [&](uint64_t d) { return static_cast<double>(d) / (w * 1e9) * 100.0; };
    auto sub = [](uint64_t x, uint64_t y) { return x > y ? x - y : 0; };
    auto gpu = [&](int pid) {
        auto bi = b.gpu.find(pid), ai = a.gpu.find(pid);
        return pct(sub(bi == b.gpu.end() ? 0 : bi->second.first, ai == a.gpu.end() ? 0 : ai->second.first));
    };
    auto delta = [&](int pid, uint64_t platform::ProcStat::*f) {
        auto bi = b.procs.find(pid), ai = a.procs.find(pid);
        return sub(bi == b.procs.end() ? 0 : bi->second.*f, ai == a.procs.end() ? 0 : ai->second.*f);
    };
    auto cpu = [&](int pid) { return pct(delta(pid, &platform::ProcStat::cpu_ns)); };
    std::vector<int> busy;
    for (auto& [pid, p] : b.procs)
        if (b.gpu.contains(pid) || p.neural > 0 || cpu(pid) >= BUSY_CPU_PCT) busy.push_back(pid);
    auto ms = models(busy);
    std::set<int> pids;
    for (auto& [pid, _] : b.procs) pids.insert(pid);
    for (auto& [pid, _] : b.gpu) pids.insert(pid);
    Report r{w, {}, 0};
    for (int pid : pids) {
        auto pi = b.procs.find(pid);
        const platform::ProcStat* p = pi == b.procs.end() ? nullptr : &pi->second;
        std::optional<std::string> model;
        if (auto mi = ms.find(pid); mi != ms.end()) model = mi->second;
        bool ai = model || (p && p->neural > 0);
        if (!ai && !(all && gpu(pid) > 0.0)) continue;
        std::string name = p ? p->name : "";
        if (!p)
            if (auto gi = b.gpu.find(pid); gi != b.gpu.end()) name = gi->second.second;
        r.rows.push_back({pid, name, gpu(pid), cpu(pid), static_cast<double>(delta(pid, &platform::ProcStat::cpu_energy_nj)) / (w * 1e9),
                          p ? p->footprint : 0, p ? p->neural : 0, model});
    }
    std::stable_sort(r.rows.begin(), r.rows.end(), [](const Row& x, const Row& y) { return x.gpu != y.gpu ? x.gpu > y.gpu : x.memory > y.memory; });
    for (auto& [pid, _] : b.gpu) r.gpu_all += gpu(pid);
    return r;
}

std::string render(const Report& r) {
    if (r.rows.empty()) return std::format("no AI processes (window {:.1f}s, GPU busy {:.1f}%)", r.window_s, r.gpu_all);
    std::string out = std::format("{:>6}  {:<18} {:>6} {:>6} {:>6} {:>8} {:>7}  MODEL\n", "PID", "PROCESS", "GPU", "CPU", "CPU W", "MEMORY", "NEURAL");
    double g = 0, c = 0, wt = 0;
    uint64_t mem = 0;
    for (auto& x : r.rows) {
        out += std::format("{:>6}  {:<18} {:>5.1f}% {:>5.1f}% {:>6.2f} {:>8} {:>7}  {}\n", x.pid, take_chars(x.name, 18), x.gpu, x.cpu, x.cpu_watts,
                           size(x.memory), x.neural > 0 ? size(x.neural) : "-", x.model.value_or("-"));
        if (x.model || x.neural > 0) g += x.gpu, c += x.cpu, wt += x.cpu_watts, mem += x.memory;
    }
    return out + std::format("AI: GPU {:.1f}%, CPU {:.1f}%, {:.2f} W CPU, memory {}. GPU busy, all processes: {:.1f}%. Window {:.1f}s.", g, c, wt,
                             size(mem), r.gpu_all, r.window_s);
}

}  // namespace ax::monitor
