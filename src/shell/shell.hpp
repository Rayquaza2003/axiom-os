// P5 minimal shell: ties store, NRM, planner and egress together. Used by the CLI, the TUI and the gate tests.
//
// Session state (workspaces, the active workspace, the clipboard) lives in the graph, so it roams to paired
// devices with every mesh sync.
#pragma once
#include "../ai/ai.hpp"

namespace ax {

inline constexpr double AGING_S = 30.0;

/// This device's inference: `AXIOM_OFFLOAD=host:port` (or `relay://...`, comma list fails over) runs it on a
/// paired device; else `AXIOM_ENGINE_MODEL` / `AXIOM_ENGINE_EMBED` run llama.cpp in this process; else
/// `LocalBackend` (a model server, or offline).
std::shared_ptr<NpuBackend> default_backend(const Path& home);

/// JSON text with invalid UTF-8 replaced rather than thrown on.
inline std::string dump(const json& v) {
    return v.dump(-1, ' ', false, json::error_handler_t::replace);
}

class Axiom {
    Axiom(Path h, Store s, std::shared_ptr<NpuBackend> b, Egress e) : home(std::move(h)), store(std::move(s)), nrm(std::move(b), AGING_S), egress(std::move(e)) {}

public:
    Path home;
    Store store;
    Nrm nrm;
    Egress egress;

    static Axiom open(const Path& home, std::shared_ptr<NpuBackend> backend, Approve approve = {}, Transport transport = {});
    /// Inference goes to axion when it runs (one scheduler and one loaded model for the machine), otherwise to
    /// `default_backend` in this process.
    static Axiom open_default(Approve approve = {});

    /// Speaks locally, or on a paired device when `AXIOM_AUDIO_SINK=host:port` is set (audio routing).
    void speak(const std::string& text);
    Embed embedder();
    size_t import(const Path& dir, const std::optional<std::string>& project);
    /// Answer `q`. `cloud_url` sends the context through the egress firewall as model-context. `save` writes
    /// the answer back as an object derived_from its sources.
    std::pair<QueryResult, std::string> ask(const std::string& q, double now, const std::optional<std::string>& cloud_url, bool save);
    void save_workspace(const std::string& name, const std::string& query);
    /// (name, query), newest query per workspace.
    std::vector<std::pair<std::string, std::string>> workspaces();
    std::optional<std::string> active_workspace();
    /// Opens `name` (default: the active workspace, possibly set on another device) and makes it active.
    std::pair<std::string, std::string> open_workspace(const std::optional<std::string>& name, double now);
    /// Universal clipboard: stores `text` as an object and points `clipboard:current` at it.
    std::string clip_push(const std::string& text, double now);
    std::optional<std::string> clip_current();
    std::string brief(double now);
};

// --- axion ----------------------------------------------------------------------------------------------

namespace daemon {
inline constexpr const char* SOCK = "axion.sock";
/// launchd label of the login service.
inline constexpr const char* LABEL = "dev.axiom.axion";

/// Address of the OpenAI-compatible API: `AXIOM_HTTP`, default 127.0.0.1:7779.
std::string http_addr();
/// Nearest-rank percentile (`p` in 0..=1); 0 for no samples.
double percentile(std::vector<double> v, double p);
/// "420 ms" below a second, "2.31 s" from there.
std::string fmt_secs(double s);

/// Serves `home` on its unix socket, and on `http` the OpenAI-compatible API. Listeners run on their own
/// threads. Returns the bound HTTP address. Fails if a daemon already serves `home`.
std::optional<std::string> start(const Path& home, std::shared_ptr<NpuBackend> backend, const std::optional<std::string>& http);
/// A new API key for `client`, replacing its old one; its requests run at NRM `tier`. Only the hash is kept,
/// so the key is shown once.
std::string issue_key(const Path& home, const std::string& client, uint8_t tier);
/// False if `client` had no key.
bool revoke_key(const Path& home, const std::string& client);

/// This process's handle on axion: embed and generate run there, at the caller's NRM tier.
class DaemonBackend : public NpuBackend {
    Path sock;
    size_t dim_;
    bool llm_;
    json call(const json& req) const;

public:
    DaemonBackend(Path sock, size_t dim, bool llm) : sock(std::move(sock)), dim_(dim), llm_(llm) {}
    size_t dim() const override { return dim_; }
    Vecs embed(const std::vector<std::string>& texts) override { return embed_at(INTERACTIVE, texts); }
    bool has_llm() const override { return llm_; }
    std::string generate(const std::string& prompt) override { return generate_at(INTERACTIVE, prompt); }
    Vecs embed_at(uint8_t tier, const std::vector<std::string>& texts) override;
    std::string generate_at(uint8_t tier, const std::string& prompt) override;
};

/// The daemon serving `home`, or null when none is running.
std::shared_ptr<DaemonBackend> connect(const Path& home);
/// nullopt when no daemon serves `home`.
std::optional<json> status(const Path& home);
}  // namespace daemon

// --- apps -----------------------------------------------------------------------------------------------

namespace apps {
struct Manifest {
    std::string name;
    /// Native command (empty for a wasm app).
    std::vector<std::string> cmd;
    /// Wasm module file in the app directory (binary or text format).
    std::optional<std::string> wasm;
    std::vector<std::string> requires_;
};

struct Installed {
    std::string name;
    std::vector<std::string> granted, required;
    /// Hex ed25519 key of the signer; nullopt = unsigned.
    std::optional<std::string> publisher;
};

struct RunResult {
    std::optional<int> exit;
    std::vector<std::string> log;
    /// (call, allowed)
    std::vector<std::pair<std::string, bool>> calls;
};

using Ask = std::function<bool(const std::string& app, const std::string& cap)>;

Manifest read_manifest(const Path& dir);
/// Writes `signature.json` into `dir`. Returns the publisher key (hex).
std::string sign(const Path& home, const Path& dir);
void trust(const Path& home, const std::string& publisher);
/// Copy the app in and ask `approve(app, cap)` for each required capability. Re-installing resets grants.
std::pair<std::string, std::vector<std::string>> install(Axiom& ax, const Path& src, const Ask& approve);
std::vector<std::string> granted(const Path& home, const std::string& app);
size_t revoke(const Path& home, const std::string& app, const std::optional<std::string>& cap);
std::vector<Installed> list(const Path& home);
/// Run an installed app until it exits, closes stdout, or exceeds `timeout`.
RunResult run(Axiom& ax, const std::string& name, const std::vector<std::string>& args, double now, std::chrono::milliseconds timeout);
}  // namespace apps

// --- AI activity monitor ---------------------------------------------------------------------------------

namespace monitor {
struct Sample {
    double at;
    std::map<int, platform::ProcStat> procs;
    std::map<int, std::pair<uint64_t, std::string>> gpu;
};
Sample sample();

struct Row {
    int pid;
    std::string name;
    /// Share of the window the GPU spent on this process, percent.
    double gpu;
    /// Percent of one core.
    double cpu;
    double cpu_watts;
    uint64_t memory, neural;
    std::optional<std::string> model;
};

struct Report {
    double window_s;
    std::vector<Row> rows;
    /// GPU busy share summed over all processes, AI or not.
    double gpu_all;
};

/// Processes running AI between `a` and `b`, busiest GPU first; `all` adds every other process that used the GPU.
Report report(const Sample& a, const Sample& b, bool all);
std::string render(const Report& r);
std::string size(uint64_t b);
/// (bytes, label) when `path` holds model weights: a model format by name, or GGUF / safetensors by content.
std::optional<std::pair<uint64_t, std::string>> model_file(const Path& path);
/// `general.name` from a GGUF header (v2+).
std::optional<std::string> gguf_name(std::string_view h);
}  // namespace monitor

// --- bench --------------------------------------------------------------------------------------------------

namespace bench {
struct Workload {
    const char* name;
    /// Background clients, each sending requests back to back.
    size_t clients;
    /// One background request; `n` varies its content so no cache answers it. Returns the units done.
    std::function<size_t(NpuBackend&, size_t)> load;
    /// The interactive request whose latency is measured.
    std::function<void(NpuBackend&)> probe;
    std::chrono::milliseconds probe_every;
    const char* unit;
};

/// An indexer embedding 128 passages per request, against a search box embedding one query.
extern const Workload EMBED;
/// Three apps writing in the background, against a one-word chat reply.
extern const Workload GENERATE;

struct Phase {
    const char* label;
    bool loaded;
    /// Seconds each interactive request took.
    std::vector<double> probes;
    /// Background units finished within the phase.
    size_t units;
    double secs;
    /// GPU busy share of the whole machine, percent.
    double gpu;
    /// Memory of every process holding a model.
    uint64_t ai_memory;
};

/// Runs each workload with no load, with load straight on `backend`, and with load through a private axion
/// (serving from `home/bench`) on the same backend. `secs` is the length of each loaded phase.
std::vector<std::vector<Phase>> run(const Path& home, std::shared_ptr<NpuBackend> backend, const std::vector<const Workload*>& workloads,
                                    double secs, const std::function<void(const std::string&)>& progress);
std::string render(const Workload& w, const std::vector<Phase>& phases);
}  // namespace bench

namespace tui {
/// Minimal terminal UI: one prompt, one answer pane. Esc quits, Ctrl-S speaks the answer.
void run(Axiom& ax);
}

}  // namespace ax
