// P3 AI core: inference backend, NRM scheduler, planner, summarizer, egress firewall.
#pragma once
#include <array>
#include <future>
#include <thread>

#include "../data/store.hpp"

namespace ax {

inline constexpr uint8_t REALTIME = 0;
inline constexpr uint8_t INTERACTIVE = 1;
inline constexpr uint8_t BACKGROUND = 2;

/// Receives each piece of an answer; returns false to stop at once (the caller went away).
using Piece = std::function<bool(const std::string&)>;

/// The `chat` default: a backend that takes one prompt cannot call tools.
inline constexpr const char* NO_TOOLS =
    "tools need AXIOM_LLM_URL backend (an OpenAI-compatible server such as Ollama), not the built-in engine";

/// Inference backend. A vendor NPU backend (RKNN, QNN, MPS) implements this same interface (see
/// specs/build/hardware-support.md); `LocalBackend` is the offline default. Implementations are thread-safe.
struct NpuBackend {
    virtual ~NpuBackend() = default;
    virtual size_t dim() const = 0;
    virtual Vecs embed(const std::vector<std::string>& texts) = 0;
    virtual bool has_llm() const = 0;
    virtual std::string generate(const std::string& prompt) = 0;
    /// The NRM calls these with the job's tier. A device backend ignores it; the axion client forwards it, so
    /// the daemon schedules this process's jobs against every other process's.
    virtual Vecs embed_at(uint8_t, const std::vector<std::string>& texts) { return embed(texts); }
    virtual std::string generate_at(uint8_t, const std::string& prompt) { return generate(prompt); }
    /// True for a backend that runs many generations side by side and orders them itself (the built-in
    /// engine). The NRM then hands generations straight to it instead of slicing them through its queue.
    virtual bool batches() const { return false; }
    /// One line on what the backend has loaded and why, for `axiom daemon status`.
    virtual std::string describe() const { return ""; }
    /// Streams up to `max_tokens` more of the answer to `prompt`, continuing after `prefix` (the part already
    /// generated; empty at first). Each piece goes to `piece`, which returns false to stop at once. True when
    /// the answer is complete; false when it stopped or reached `max_tokens`, which is how the NRM slices a
    /// generation. The default cannot stream: it generates the whole answer as one piece.
    virtual bool generate_stream(uint8_t tier, const std::string& prompt, const std::string& prefix, size_t max_tokens,
                                 const Piece& piece) {
        (void)max_tokens;
        if (!prefix.empty()) fail("this backend cannot continue a partial answer");
        piece(generate_at(tier, prompt));
        return true;
    }
    /// One OpenAI chat request (`messages`, `tools`, ...) passed through whole, for tool calling. Returns its
    /// first choice: `{"message": {role, content, tool_calls?}, "finish_reason"}`.
    virtual json chat(uint8_t, const json&) { throw Error(NO_TOOLS); }
};

/// Offline feature-hashing embedder (lexical, not semantic) plus optional OpenAI-compatible HTTP endpoints
/// (llama-server, Ollama, ...) for real embeddings and summaries.
///
/// Env: AXIOM_LLM_MODEL (enables summaries), AXIOM_EMBED_MODEL (enables semantic vectors),
/// AXIOM_LLM_URL / AXIOM_EMBED_URL (default http://localhost:11434).
class LocalBackend : public NpuBackend {
    std::optional<std::pair<std::string, std::string>> llm_, embed_;
    size_t dim_;

public:
    static constexpr size_t HASH_DIM = 256;
    static std::shared_ptr<LocalBackend> from_env();
    static std::shared_ptr<LocalBackend> offline();
    static Vec hash_embed(std::string_view text);
    size_t dim() const override { return dim_; }
    Vecs embed(const std::vector<std::string>& texts) override;
    bool has_llm() const override { return llm_.has_value(); }
    std::string generate(const std::string& prompt) override;
    bool generate_stream(uint8_t tier, const std::string& prompt, const std::string& prefix, size_t max_tokens,
                         const Piece& piece) override;
    json chat(uint8_t tier, const json& body) override;
};

// --- NRM ------------------------------------------------------------------------------------------

namespace nrm {
inline constexpr size_t EMBED_CHUNK = 16;
/// Tokens a generation runs before it checks for higher-tier work: about 0.4 s for a 3B model on an M1.
/// Measured on Ollama, 16-token slices of an uninterrupted answer cost nothing (its prompt cache continues
/// them) and give the same text.
inline constexpr size_t SLICE_TOKENS = 8;
/// Seconds a BACKGROUND prefill step aims to take: what a higher tier may wait for it.
inline constexpr double PREFILL_S = 2.0;
/// Characters of the first prefill step, and the least of any.
inline constexpr size_t PREFILL_FIRST = 512, PREFILL_MIN = 128;

/// How far a BACKGROUND job has read its prompt, and its next step in chars.
struct Prefill {
    size_t read = 0, step = PREFILL_FIRST;
    /// The next cut of a `len`-char prompt, or nullopt when the generation should read the rest itself. Only
    /// BACKGROUND jobs split their prompt; the others would pay its round trips for nothing.
    std::optional<size_t> next_cut(uint8_t tier, size_t len) const {
        if (tier == BACKGROUND && read + step < len) return read + step;
        return std::nullopt;
    }
    /// Records a step that read up to `cut` in `took` s, and sizes the next to take `PREFILL_S` at that speed.
    /// It at most doubles, since a step the server had cached is fast without saying anything.
    void done(size_t cut, double took) {
        read = cut;
        double next = static_cast<double>(step) * PREFILL_S / std::max(took, 1e-3);
        step = static_cast<size_t>(std::clamp(next, static_cast<double>(PREFILL_MIN), static_cast<double>(step * 2)));
    }
};
}  // namespace nrm

struct JobLog {
    uint8_t tier;
    double waited, ran;
};

/// Neural Resource Manager: one worker, strict priority tiers with aging. See nrm.cpp.
class Nrm {
public:
    struct Job {
        uint8_t tier;
        /// When this job entered the queue; priority ages from here.
        double enqueued;
        std::function<void()> run;
    };
    struct Queue {
        std::mutex m;
        std::condition_variable cv;
        std::vector<Job> jobs;
    };
    struct Log {
        std::mutex m;
        std::deque<JobLog> done;
    };

    std::shared_ptr<NpuBackend> backend;

    /// A queued job gains one tier of priority per `aging_s` waited, so BACKGROUND cannot starve.
    Nrm(std::shared_ptr<NpuBackend> backend, double aging_s);

    template <class F>
    auto submit(uint8_t tier, F f) -> std::future<decltype(f())> {
        using T = decltype(f());
        auto p = std::make_shared<std::promise<T>>();
        auto fut = p->get_future();
        push(tier, [p, f = std::move(f)]() mutable {
            try {
                if constexpr (std::is_void_v<T>) {
                    f();
                    p->set_value();
                } else {
                    p->set_value(f());
                }
            } catch (...) {
                p->set_exception(std::current_exception());  // a failing job must not kill the worker
            }
        });
        return fut;
    }

    Vecs embed(uint8_t tier, std::vector<std::string> texts);
    std::string generate(uint8_t tier, const std::string& prompt);
    /// `generate` that hands each piece of the answer to `on_piece` as it arrives; `on_piece` returns false
    /// to cancel. Preemption is invisible here: the pieces just pause.
    std::string generate_with(uint8_t tier, const std::string& prompt, const Piece& on_piece);
    /// A tool-calling chat (`NpuBackend::chat`), sliced like `generate`.
    json chat(uint8_t tier, const json& body);
    /// The last 1024 finished jobs. A preempted generation counts once per run.
    std::vector<JobLog> recent();
    /// Jobs waiting per tier: [REALTIME, INTERACTIVE, BACKGROUND].
    std::array<size_t, 3> queued();

private:
    std::shared_ptr<Queue> q_;
    std::shared_ptr<Log> log_;
    void push(uint8_t tier, std::function<void()> run);
};

// --- planner ----------------------------------------------------------------------------------------

struct Plan {
    bool summarize = false;
    std::vector<std::string> terms, tags;
    std::optional<double> t0, t1;
    double confidence = 0;
};

Plan plan(std::string_view q, const std::vector<std::string>& known_tags, double now);
/// Prompt asking the LLM to parse `q` into terms and tags (dates are left to the rules).
std::string llm_prompt(std::string_view q, const std::vector<std::string>& known_tags);
/// Merge an LLM reply into the rule plan. Unknown tags are dropped; an unparseable reply keeps `base`.
Plan refine(const Plan& base, std::string_view reply, const std::vector<std::string>& known_tags);
/// Unix time of local midnight on the day `t` falls on, shifted by `days`.
double local_midnight(double t, int days = 0);

enum class Mode { Hybrid, Keyword };
inline const char* mode_name(Mode m) {
    return m == Mode::Hybrid ? "hybrid" : "keyword";
}

struct QueryResult {
    Plan plan;
    Mode mode;
    std::vector<Hit> hits;
};

/// <0.7 keyword fallback; >=0.7 hybrid. Read-only: writes (saving a summary) need an explicit flag upstream.
QueryResult execute(Store& store, Nrm& nrm, std::string_view q, double now, size_t k,
                    const std::optional<std::string>& scope = std::nullopt);
std::string summarize(Store& store, Nrm& nrm, const std::vector<Hit>& hits);

// --- egress firewall --------------------------------------------------------------------------------

struct Denied : Error {
    using Error::Error;
};

/// approve(dest, kind, nbytes, preview) -> "y" | "n" | "always"
using Approve = std::function<std::string(const std::string&, const std::string&, size_t, const std::string&)>;
using Transport = std::function<json(const std::string&, const json&)>;

struct AuditRow {
    double ts;
    std::string dest, kind;
    int64_t bytes;
    std::string decision, reason;
};

std::string host_key(std::string_view dest);

/// Egress firewall (userspace for the prototype). Every outbound byte goes through `Egress::send`.
///
/// Deny by default. Per-destination allowlist for ordinary traffic. Model-context traffic is never
/// allowlisted: it needs a daily byte budget (default 0 = blocked) AND a per-request approval.
/// The audit log lives in its own DB so a data rollback cannot erase it.
class Egress {
    Db db;
    Transport transport;
    int64_t used_today(const std::string& kind);
    [[noreturn]] void deny(const std::string& dest, const std::string& kind, size_t n, const std::string& reason);

public:
    Approve approve;
    Egress(const Path& path, Approve approve = {}, Transport transport = {});
    std::string setting(const std::string& k, const std::string& def);
    void set_setting(const std::string& k, const std::string& v);
    void allow(const std::string& dest);
    std::vector<AuditRow> log();
    /// Append an audit row. Public so other planes (mesh) can log their own traffic.
    void record(const std::string& dest, const std::string& kind, size_t n, const std::string& decision, const std::string& reason);
    json send(const std::string& dest, const json& payload, const std::string& kind);
};

}  // namespace ax
