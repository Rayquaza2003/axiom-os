// In-process inference on llama.cpp (Metal on Apple Silicon): axion owns the model instead of fronting a model
// server. One thread owns llama.cpp; callers talk to it over channels, so the engine is safe to call from any
// thread. See engine.cpp and CLAUDE.md here.
#pragma once
#include <variant>

#include "../ai/ai.hpp"

namespace ax::engine {

/// How long an idle engine keeps things: contexts (KV caches, compute buffers) and models.
struct Idle {
    double context_s, model_s;
};

/// What a chat model needs, from its GGUF metadata.
struct Need {
    uint64_t bytes;
    uint32_t layers;
    uint64_t kv_per_token;
};

/// What this machine can give now.
struct Budget {
    /// The GPU's free working set (0 without a GPU).
    uint64_t gpu_free;
    /// Memory available without pushing other programs to swap.
    uint64_t available;
    /// 1 normal, 2 warning, 4 critical.
    uint8_t pressure;
};

struct LoadPlan {
    uint32_t gpu_layers, ctx;
    std::string note;
};

/// How to load a model that needs `need` on a machine that has `b`, wanting `want_ctx` tokens of context.
LoadPlan plan(const Need& need, const Budget& b, uint32_t want_ctx);
/// Path of the GGUF file a config value names: a path, or `ollama:NAME[:TAG]` from Ollama's manifests.
Path resolve(const std::string& spec);
Path resolve_in(const Path& root, const std::string& spec);

struct GenMsg {
    enum Kind { Piece, Done, Err } kind;
    std::string s;
};
struct EmbedReply {
    Vecs v;
    std::optional<std::string> err;
};
struct Req {
    struct Generate {
        uint8_t tier;
        std::string prompt, prefix;
        size_t max_tokens;
        Sender<GenMsg> out;
    };
    struct Embed {
        std::vector<std::string> texts;
        Sender<EmbedReply> out;
    };
    /// Free the models; the reply comes once they are gone.
    struct Stop {
        Sender<int> ack;
    };
    std::variant<Generate, Embed, Stop> v;
};

class Engine : public NpuBackend {
    Sender<Req> tx;
    size_t dim_;
    bool llm_;
    /// What is loaded and why; written by the engine thread.
    std::shared_ptr<std::pair<std::mutex, std::string>> state;
    void send(Req r);

public:
    Engine(Sender<Req> tx, size_t dim, bool llm, std::shared_ptr<std::pair<std::mutex, std::string>> state)
        : tx(std::move(tx)), dim_(dim), llm_(llm), state(std::move(state)) {}
    /// Loads the models named by `AXIOM_ENGINE_MODEL` / `AXIOM_ENGINE_EMBED`; null when neither is set.
    static std::shared_ptr<Engine> from_env();
    /// Without an embedding model, embeddings are the offline lexical ones.
    static std::shared_ptr<Engine> load(std::optional<Path> chat, std::optional<Path> embed, Idle idle);
    /// Frees the models now rather than at the idle timeout.
    ~Engine() override;

    size_t dim() const override { return dim_; }
    Vecs embed(const std::vector<std::string>& texts) override;
    bool has_llm() const override { return llm_; }
    std::string generate(const std::string& prompt) override;
    bool batches() const override { return llm_; }
    std::string describe() const override;
    bool generate_stream(uint8_t tier, const std::string& prompt, const std::string& prefix, size_t max_tokens,
                         const Piece& piece) override;
};

}  // namespace ax::engine
