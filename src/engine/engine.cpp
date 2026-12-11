// In-process inference on llama.cpp (Metal on Apple Silicon).
//
// Generations run side by side: each is its own llama.cpp sequence, and every step decodes one token for all
// running sequences in a single batch, which costs a decode-bound GPU little more than one. A new request is
// prefilled between steps and joins the batch at once, so it never waits for another answer. When all `SEQS`
// slots are busy, waiting requests start in tier order. A paused generation (a slice used up, or a caller
// gone) keeps its KV cache, so it resumes without re-reading its prompt; the least recently used paused one is
// dropped first, and a dropped one is rebuilt from its prefix.
//
// Before a chat model loads, the engine plans for this machine: its GGUF metadata gives the weights and the
// context's memory, and the budget is the memory available now (halved under memory pressure; capped by
// `AXIOM_ENGINE_MEMORY` MB) and the GPU's working set. Too little memory puts fewer layers on the GPU; the rest
// run on the CPU from the memory-mapped file, which the OS reads and drops as needed. The context shrinks only
// when its KV cache alone would crowd memory.
//
// Models load when a request first needs one (an embedding never loads the chat model). Idle for
// `AXIOM_ENGINE_IDLE` seconds (default 120), the contexts are freed but the models stay mapped; idle for
// `AXIOM_ENGINE_UNLOAD` seconds (default 900), or as soon as macOS reports memory pressure, the models go too.
// Their files stay in the OS file cache, so the next load reads memory, not disk.
//
// Config: `AXIOM_ENGINE_MODEL` (chat model) and `AXIOM_ENGINE_EMBED` (embedding model), each a GGUF path or
// `ollama:NAME[:TAG]`, which reuses a model Ollama has already downloaded.
#include "engine.hpp"

#include <ggml-backend.h>
#include <llama.h>

#include <array>
#include <cmath>

namespace ax::engine {

/// Generations running or paused at once.
constexpr size_t SEQS = 4;
/// KV cells shared by all sequences unless `AXIOM_ENGINE_CTX` says otherwise (about 300 MB for a 3B model at
/// f16). Any one answer may use all of them, up to the model's trained length.
constexpr uint32_t CTX_TOKENS = 8192;
/// Tokens per prefill batch, and the longest text an embedding sees.
constexpr size_t BATCH = 2048;
/// Texts embedded together in one batch.
constexpr size_t EMBED_SEQS = 16;
/// Compute buffers and the rest of a loaded model besides weights and KV cache.
constexpr uint64_t OVERHEAD = 512ull << 20;
/// The context never shrinks below this.
constexpr uint32_t MIN_CTX = 2048;

using Model = std::unique_ptr<llama_model, decltype(&llama_model_free)>;
using Ctx = std::unique_ptr<llama_context, decltype(&llama_free)>;
using Sampler = std::unique_ptr<llama_sampler, decltype(&llama_sampler_free)>;

static std::optional<std::string> env(const char* k) {
    const char* v = std::getenv(k);
    return v && *v ? std::optional<std::string>(v) : std::nullopt;
}

Path resolve(const std::string& spec) {
    const char* h = std::getenv("HOME");
    if (!h) fail("HOME not set");
    return resolve_in(Path(h) / ".ollama/models", spec);
}

Path resolve_in(const Path& root, const std::string& spec) {
    if (!spec.starts_with("ollama:")) return spec;
    std::string name = spec.substr(7), tag = "latest";
    if (auto c = name.find(':'); c != std::string::npos) tag = name.substr(c + 1), name = name.substr(0, c);
    std::string repo = name.find('/') != std::string::npos ? name : "library/" + name;
    Path manifest = root / "manifests/registry.ollama.ai" / repo / tag;
    json m;
    try {
        m = parse_json(str(platform::read_file(manifest)));
    } catch (const std::exception& e) {
        fail("{}: no Ollama manifest ({})", spec, e.what());
    }
    if (auto& layers = jget(m, "layers"); layers.is_array())
        for (auto& l : layers)
            if (jget(l, "mediaType") == "application/vnd.ollama.image.model")
                if (auto d = jstr(jget(l, "digest"))) return root / "blobs" / replace_all(*d, ":", "-");
    fail("{}: the manifest names no model layer", spec);
}

LoadPlan plan(const Need& need, const Budget& b, uint32_t want_ctx) {
    uint64_t avail = b.pressure >= 2 ? b.available / 2 : b.available;
    uint64_t room = avail > OVERHEAD ? avail - OVERHEAD : 0;
    auto kv = [&](uint32_t c) { return need.kv_per_token * c; };
    // The weights are mapped from their file, which the OS can page, so a model too big for memory gets fewer
    // GPU layers rather than a shorter context. Only a context whose KV cache would take more than a quarter of
    // the room shrinks: it is a real allocation, and shrinking it breaks long prompts.
    uint32_t ctx = std::max(want_ctx, MIN_CTX);
    while (ctx > MIN_CTX && kv(ctx) > room / 4) ctx /= 2;
    std::string ctx_note = ctx < want_ctx ? std::format("{}-token context (shrunk from {} to fit)", ctx, want_ctx)
                                          : std::format("{}-token context", ctx);
    uint64_t gpu = std::min(room, b.gpu_free);
    if (need.bytes + kv(ctx) <= gpu)
        return {need.layers, ctx, std::format("all {} layers on the GPU, {}", need.layers, ctx_note)};
    uint64_t per_layer = std::max<uint64_t>(need.bytes / std::max<uint32_t>(need.layers, 1), 1);
    uint64_t left = gpu > kv(ctx) ? gpu - kv(ctx) : 0;
    auto layers = static_cast<uint32_t>(std::min<uint64_t>(left / per_layer, need.layers));
    std::string note =
        layers == 0 ? std::format("no room on the GPU: all {} layers run on the CPU, read from disk as needed (slow; a smaller "
                                  "model or AXIOM_OFFLOAD helps), {}",
                                  need.layers, ctx_note)
                    : std::format("{} of {} layers on the GPU, the rest on the CPU read from disk as needed, {}", layers,
                                  need.layers, ctx_note);
    return {layers, ctx, note};
}

// --- llama.cpp helpers ---------------------------------------------------------------------------

static void backend_init() {
    static std::once_flag once;
    std::call_once(once, [] {
        // llama.cpp and ggml (Metal setup included) log to stderr unless redirected
        llama_log_set([](ggml_log_level, const char*, void*) {}, nullptr);
        llama_backend_init();
    });
}

static std::optional<std::string> meta(const llama_model* m, const std::string& key) {
    std::string buf(256, '\0');
    int n = llama_model_meta_val_str(m, key.c_str(), buf.data(), buf.size());
    if (n < 0) return std::nullopt;
    if (static_cast<size_t>(n) >= buf.size()) {
        buf.resize(n + 1);
        n = llama_model_meta_val_str(m, key.c_str(), buf.data(), buf.size());
    }
    buf.resize(n);
    return buf;
}

static std::optional<uint64_t> meta_u64(const llama_model* m, const std::string& key) {
    auto v = meta(m, key);
    if (!v || v->empty() || v->find_first_not_of("0123456789") != std::string::npos) return std::nullopt;
    return std::stoull(*v);
}

static Model vocab_only(const Path& path) {
    backend_init();
    auto p = llama_model_default_params();
    p.vocab_only = true;
    Model m(llama_model_load_from_file(path.c_str(), p), llama_model_free);
    if (!m) fail("{}: cannot read the model file", path.string());
    return m;
}

static std::string arch(const llama_model* m) {
    auto a = meta(m, "general.architecture");
    if (!a) fail("the model names no architecture");
    return *a;
}

/// A chat model's needs, read from its header without loading weights.
static Need need(const Path& path) {
    auto m = vocab_only(path);
    auto a = arch(m.get());
    auto get = [&](const char* k) { return meta_u64(m.get(), a + "." + k); };
    auto layers = get("block_count");
    if (!layers) fail("{}: no layer count", path.string());
    uint64_t heads = std::max<uint64_t>(get("attention.head_count").value_or(1), 1);
    uint64_t head_dim = get("attention.key_length").value_or(get("embedding_length") ? *get("embedding_length") / heads : 128);
    uint64_t kv_heads = get("attention.head_count_kv").value_or(heads);
    return {platform::file_len(path).value_or(0), static_cast<uint32_t>(*layers), 2 * *layers * kv_heads * head_dim * 2};  // K and V, f16
}

static Budget budget() {
    platform::Memory mem;
    try {
        mem = platform::memory();
    } catch (const std::exception&) {
    }
    uint64_t gpu_free = 0;
    for (size_t i = 0; i < ggml_backend_dev_count(); i++) {
        auto d = ggml_backend_dev_get(i);
        auto t = ggml_backend_dev_type(d);
        if (t != GGML_BACKEND_DEVICE_TYPE_GPU && t != GGML_BACKEND_DEVICE_TYPE_IGPU) continue;
        size_t free = 0, total = 0;
        ggml_backend_dev_memory(d, &free, &total);
        gpu_free = std::max<uint64_t>(gpu_free, free);
    }
    // AXIOM_ENGINE_MEMORY (MB) caps what the engine may take, below what the machine has
    uint64_t cap = UINT64_MAX;
    if (auto v = env("AXIOM_ENGINE_MEMORY")) try {
            cap = std::stoull(*v) << 20;
        } catch (const std::exception&) {
        }
    return {std::min(gpu_free, cap), std::min(mem.available, cap), mem.pressure};
}

/// Every engine, so process exit can free their GPU memory before ggml tears Metal down (ggml asserts that
/// nothing is still resident). Never destroyed: exit handlers may still use it.
static auto& engines() {
    static auto* e = new std::pair<std::mutex, std::vector<Sender<Req>>>();
    return *e;
}

static void release_gpu() {
    std::vector<Sender<Req>> all;
    {
        std::lock_guard l(engines().first);
        all.swap(engines().second);
    }
    for (auto& tx : all) {
        auto [ack, done] = channel<int>();
        if (tx.send(Req{Req::Stop{std::move(ack)}})) done.recv_for(std::chrono::seconds(5));
    }
}

static Model load(const Path& path, uint32_t gpu_layers) {
    auto p = llama_model_default_params();
    p.n_gpu_layers = static_cast<int32_t>(gpu_layers);
    Model m(llama_model_load_from_file(path.c_str(), p), llama_model_free);
    if (!m) fail("{}: cannot load the model", path.string());
    // registered after ggml set Metal up, so it runs before ggml's own teardown
    static std::once_flag hook;
    std::call_once(hook, [] { platform::at_exit(release_gpu); });
    return m;
}

static std::vector<llama_token> tokenize(const llama_vocab* v, const std::string& text, bool add_special, bool parse_special) {
    std::vector<llama_token> t(text.size() + 16);
    int n = llama_tokenize(v, text.data(), static_cast<int32_t>(text.size()), t.data(), static_cast<int32_t>(t.size()), add_special, parse_special);
    if (n < 0) {
        t.resize(-n);
        n = llama_tokenize(v, text.data(), static_cast<int32_t>(text.size()), t.data(), static_cast<int32_t>(t.size()), add_special, parse_special);
    }
    if (n < 0) fail("cannot tokenize the prompt");
    t.resize(n);
    return t;
}

static std::string piece_of(const llama_vocab* v, llama_token t) {
    std::string buf(64, '\0');
    int n = llama_token_to_piece(v, t, buf.data(), static_cast<int32_t>(buf.size()), 0, false);
    if (n < 0) {
        buf.resize(-n);
        n = llama_token_to_piece(v, t, buf.data(), static_cast<int32_t>(buf.size()), 0, false);
    }
    buf.resize(std::max(n, 0));
    return buf;
}

/// A batch freed on scope exit.
struct Batch {
    llama_batch b;
    explicit Batch(size_t n) : b(llama_batch_init(static_cast<int32_t>(n), 0, 1)) {}
    ~Batch() { llama_batch_free(b); }
    void add(llama_token t, int32_t pos, int32_t seq, bool logits) {
        int i = b.n_tokens++;
        b.token[i] = t;
        b.pos[i] = pos;
        b.n_seq_id[i] = 1;
        b.seq_id[i][0] = seq;
        b.logits[i] = logits;
    }
};

static void decode(llama_context* ctx, Batch& batch) {
    if (int rc = llama_decode(ctx, batch.b); rc != 0) fail("decode failed ({})", rc);
}

// --- chat ------------------------------------------------------------------------------------------

/// A generation in progress, paused or running.
struct Seq {
    std::string prompt;
    /// Everything emitted so far.
    std::string text;
    /// Bytes of a character split across tokens, not yet emitted.
    std::string partial;
    /// Next KV position.
    int32_t pos;
    /// Sampled and emitted but not yet decoded: decoding it gives the logits for the next token.
    std::optional<llama_token> pending;
    Sampler sampler;
    uint64_t used;
};

/// A generation being streamed to a caller: it advances one token per batch step.
struct Stream {
    size_t seq;
    /// Tokens left in this request.
    size_t left;
    Sender<GenMsg> out;
};

/// A request waiting for a sequence slot.
struct Wait {
    uint8_t tier;
    uint64_t arrived;
    std::string prompt, prefix;
    size_t max_tokens;
    Sender<GenMsg> out;
};

/// The chat model's context, its sequences, the streams running on them and the requests waiting for one.
struct Chat {
    llama_model* m;
    Ctx ctx;
    /// KV cells in the context.
    int32_t cells;
    /// Longest prompt plus answer: the context or the model's trained length, whichever is smaller.
    int32_t limit;
    std::array<std::optional<Seq>, SEQS> seqs;
    std::vector<Stream> streams;
    std::vector<Wait> waiting;

    const llama_vocab* vocab() const { return llama_model_get_vocab(m); }
    bool busy(size_t i) const {
        return std::any_of(streams.begin(), streams.end(), [&](const Stream& s) { return s.seq == i; });
    }

    /// Starts waiting requests while a slot is free, higher tiers (then earlier ones) first.
    void admit(uint64_t tick) {
        std::stable_sort(waiting.begin(), waiting.end(),
                         [](const Wait& a, const Wait& b) { return std::tie(a.tier, a.arrived) < std::tie(b.tier, b.arrived); });
        while (!waiting.empty()) {
            auto& w = waiting.front();
            std::optional<size_t> paused, id;
            for (size_t i = 0; i < SEQS && !paused; i++)
                if (!busy(i) && seqs[i] && seqs[i]->prompt == w.prompt && seqs[i]->text == w.prefix && seqs[i]->pending) paused = i;
            // else a free slot, else the least recently used paused one
            id = paused;
            if (!id) {
                uint64_t best = UINT64_MAX;
                for (size_t i = 0; i < SEQS; i++) {
                    if (busy(i)) continue;
                    uint64_t u = seqs[i] ? seqs[i]->used : 0;
                    if (u < best) best = u, id = i;
                }
            }
            if (!id) break;
            Wait wt = std::move(waiting.front());
            waiting.erase(waiting.begin());
            Stream st{*id, wt.max_tokens, std::move(wt.out)};
            if (paused) {
                seqs[*id]->used = tick;
                streams.push_back(std::move(st));
                continue;
            }
            try {
                auto t = prefill(*id, wt.prompt, wt.prefix, tick);
                // a failure here closes the stream; its caller sees the answer stop early
                try {
                    if (auto s = deliver(std::move(st), t)) streams.push_back(std::move(*s));
                } catch (const std::exception&) {
                }
            } catch (const std::exception& e) {
                st.out.send({GenMsg::Err, e.what()});
            }
        }
    }

    void free(size_t id) {
        llama_memory_seq_rm(llama_get_memory(ctx.get()), static_cast<int32_t>(id), -1, -1);
        seqs[id].reset();
    }

    /// Makes room for `n` more KV cells by dropping paused sequences, least recently used first. False when the
    /// running ones alone leave no room.
    bool room(int32_t n) {
        while (true) {
            int32_t used = 0;
            for (auto& s : seqs)
                if (s) used += s->pos;
            if (used + n <= cells) return true;
            std::optional<size_t> id;
            uint64_t best = UINT64_MAX;
            for (size_t i = 0; i < SEQS; i++)
                if (!busy(i) && seqs[i] && seqs[i]->used < best) best = seqs[i]->used, id = i;
            if (!id) return false;
            free(*id);
        }
    }

    /// Reads prompt and prefix into sequence `id` and samples its first token.
    llama_token prefill(size_t id, const std::string& prompt, const std::string& prefix, uint64_t tick) {
        free(id);
        const char* tmpl = llama_model_chat_template(m, nullptr);
        if (!tmpl) fail("model has no chat template");
        llama_chat_message msg{"user", prompt.c_str()};
        std::string buf(prompt.size() * 2 + 256, '\0');
        int n = llama_chat_apply_template(tmpl, &msg, 1, true, buf.data(), static_cast<int32_t>(buf.size()));
        if (n > static_cast<int>(buf.size())) {
            buf.resize(n);
            n = llama_chat_apply_template(tmpl, &msg, 1, true, buf.data(), static_cast<int32_t>(buf.size()));
        }
        if (n < 0) fail("the model's chat template is not supported");
        buf.resize(n);
        auto tokens = tokenize(vocab(), buf + prefix, true, true);
        if (static_cast<int32_t>(tokens.size()) >= limit)
            fail("the prompt is {} tokens; this model and context hold {}", tokens.size(), limit);
        if (!room(static_cast<int32_t>(tokens.size()))) fail("the context is full with running answers; try again shortly");
        int32_t pos = 0;
        for (size_t at = 0; at < tokens.size(); at += BATCH) {
            size_t len = std::min(BATCH, tokens.size() - at);
            Batch batch(len);
            for (size_t i = 0; i < len; i++, pos++) batch.add(tokens[at + i], pos, static_cast<int32_t>(id), at + i + 1 == tokens.size());
            decode(ctx.get(), batch);
        }
        Sampler s(llama_sampler_chain_init(llama_sampler_chain_default_params()), llama_sampler_free);
        llama_sampler_chain_add(s.get(), llama_sampler_init_top_k(40));
        llama_sampler_chain_add(s.get(), llama_sampler_init_top_p(0.95f, 1));
        llama_sampler_chain_add(s.get(), llama_sampler_init_temp(0.8f));
        llama_sampler_chain_add(s.get(), llama_sampler_init_dist(static_cast<uint32_t>(tick)));
        llama_token first = llama_sampler_sample(s.get(), ctx.get(), -1);
        seqs[id] = Seq{prompt, prefix, "", pos, std::nullopt, std::move(s), tick};
        return first;
    }

    /// One token for every running stream, in a single batch.
    void step() {
        // with no paused answer left to drop, the longest running one ends to make room
        while (!room(static_cast<int32_t>(streams.size()))) {
            size_t k = 0;
            for (size_t i = 0; i < streams.size(); i++)
                if (seqs[streams[i].seq]->pos >= seqs[streams[k].seq]->pos) k = i;
            Stream st = std::move(streams[k]);
            streams.erase(streams.begin() + static_cast<ptrdiff_t>(k));
            free(st.seq);
            st.out.send({GenMsg::Err, "the context is full; the answer was cut off"});
        }
        if (streams.empty()) return;
        Batch batch(streams.size());
        for (auto& st : streams) {
            auto& s = *seqs[st.seq];
            batch.add(*s.pending, s.pos, static_cast<int32_t>(st.seq), true);
            s.pending.reset();
            s.pos++;
        }
        decode(ctx.get(), batch);
        auto running = std::move(streams);
        streams.clear();
        for (size_t i = 0; i < running.size(); i++) {
            llama_token t = llama_sampler_sample(seqs[running[i].seq]->sampler.get(), ctx.get(), static_cast<int32_t>(i));
            if (auto st = deliver(std::move(running[i]), t)) streams.push_back(std::move(*st));
        }
    }

    /// Hands sampled token `t` to its stream's caller; returns the stream while it keeps running. A finished
    /// answer frees its sequence; a used-up request or a gone caller leaves it paused.
    std::optional<Stream> deliver(Stream st, llama_token t) {
        auto& s = *seqs[st.seq];
        if (llama_vocab_is_eog(vocab(), t) || s.pos >= limit) {
            free(st.seq);
            st.out.send({GenMsg::Done, ""});
            return std::nullopt;
        }
        s.pending = t;
        s.partial += piece_of(vocab(), t);
        // emit whole characters only; a split one waits for its next token
        size_t valid = utf8_valid_up_to(s.partial);
        std::string piece = s.partial.substr(0, valid);
        s.partial.erase(0, valid);
        if (!piece.empty()) {
            s.text += piece;
            if (!st.out.send({GenMsg::Piece, piece})) return std::nullopt;
        }
        st.left = st.left > 0 ? st.left - 1 : 0;
        if (st.left > 0) return st;
        return std::nullopt;
    }

    /// After a failed step: tell every running caller and drop their sequences.
    void fail_all(const std::string& e) {
        for (auto& st : std::exchange(streams, {})) {
            free(st.seq);
            st.out.send({GenMsg::Err, e});
        }
    }
};

/// Embeddings of `texts` (each cut to `BATCH` tokens), L2-normalised, with the model's own pooling. Texts share a
/// decode: up to `EMBED_SEQS` of them per batch, one sequence each.
static Vecs embed_all(llama_context* ctx, const llama_model* m, const std::vector<std::string>& texts) {
    std::vector<std::vector<llama_token>> tokens;
    for (auto& t : texts) {
        auto v = tokenize(llama_model_get_vocab(m), t, true, false);
        if (v.size() > BATCH) v.resize(BATCH);
        tokens.push_back(std::move(v));
    }
    auto n_embd = static_cast<size_t>(llama_model_n_embd(m));
    Vecs out;
    for (size_t i = 0; i < tokens.size();) {
        // as many texts as fit in one batch
        size_t n = 0, size = 0;
        while (i + n < tokens.size() && n < EMBED_SEQS && size + tokens[i + n].size() <= BATCH) size += tokens[i + n++].size();
        llama_memory_clear(llama_get_memory(ctx), true);
        Batch batch(std::max<size_t>(size, 1));
        for (size_t seq = 0; seq < n; seq++)
            for (size_t pos = 0; pos < tokens[i + seq].size(); pos++)
                batch.add(tokens[i + seq][pos], static_cast<int32_t>(pos), static_cast<int32_t>(seq), true);
        decode(ctx, batch);
        for (size_t seq = 0; seq < n; seq++) {
            const float* v = llama_get_embeddings_seq(ctx, static_cast<int32_t>(seq));
            if (!v) fail("no pooled embedding");
            float norm = 0;
            for (size_t k = 0; k < n_embd; k++) norm += v[k] * v[k];
            norm = std::max(std::sqrt(norm), 1e-12f);
            Vec e(n_embd);
            for (size_t k = 0; k < n_embd; k++) e[k] = v[k] / norm;
            out.push_back(std::move(e));
        }
        if (n == 0) fail("a text did not fit one batch");
        i += n;
    }
    return out;
}

enum class Exit { Idle, Stop, Closed };

using State = std::pair<std::mutex, std::string>;

/// Serves requests, starting with `first`. Models and contexts load when a request first needs them. Idle
/// past `idle.context_s` the contexts go; past `idle.model_s`, or under memory pressure, this returns and the
/// models go too. On `Stop`, `ack` holds the caller to answer once the models are freed.
static Exit run(const std::optional<Path>& chat, const std::optional<Path>& embed, Req first, Receiver<Req>& rx, Idle idle,
                State& state, std::optional<Sender<int>>& ack) {
    using clock = std::chrono::steady_clock;
    // declared first, so they are freed after the contexts that use them
    Model chat_model(nullptr, llama_model_free), embed_model(nullptr, llama_model_free);
    std::optional<Chat> live;
    Ctx emb_ctx(nullptr, llama_free);
    uint64_t tick = 0;
    std::optional<Req> next = std::move(first);
    auto last = clock::now();
    std::optional<LoadPlan> chat_plan;
    auto set = [&](std::string s) {
        std::lock_guard l(state.first);
        state.second = std::move(s);
    };
    while (true) {
        // requests come in between steps; wait for one only when nothing is generating
        bool busy = live && (!live->streams.empty() || !live->waiting.empty());
        std::optional<Req> req;
        bool closed = false;
        if (next) {
            req = std::move(next);
            next.reset();
        } else if (busy) {
            req = rx.try_recv(&closed);
            if (!req && closed) return Exit::Closed;
        } else {
            // idle: wake every 10 s to free what has waited long enough, or everything under pressure
            req = rx.recv_for(std::chrono::duration<double>(std::min(10.0, idle.context_s)), &closed);
            if (!req) {
                if (closed) return Exit::Closed;
                double waited = std::chrono::duration<double>(clock::now() - last).count();
                if (waited >= idle.model_s || platform::memory_pressure() >= 2) return Exit::Idle;
                if (waited >= idle.context_s && (live || emb_ctx)) {
                    live.reset();
                    emb_ctx.reset();
                    set(std::format("idle: contexts freed, models kept mapped ({})", chat_plan ? chat_plan->note : "embeddings only"));
                }
                continue;
            }
        }
        last = clock::now();
        if (!req) {
            last = clock::now();  // idle time counts from the last token, not the last request
            live->admit(tick);
            if (!live->streams.empty()) try {
                    live->step();
                } catch (const std::exception& e) {
                    live->fail_all(e.what());
                }
            continue;
        }
        tick++;
        if (auto* s = std::get_if<Req::Stop>(&req->v)) {
            ack = std::move(s->ack);
            return Exit::Stop;
        }
        if (auto* e = std::get_if<Req::Embed>(&req->v)) {
            EmbedReply r;
            try {
                if (!embed) {
                    for (auto& t : e->texts) r.v.push_back(LocalBackend::hash_embed(t));
                } else {
                    if (!emb_ctx) {
                        if (!embed_model) embed_model = load(*embed, 999);
                        auto p = llama_context_default_params();
                        p.embeddings = true;
                        p.n_ctx = p.n_batch = p.n_ubatch = BATCH;
                        p.n_seq_max = EMBED_SEQS;
                        p.kv_unified = true;  // any one text may use the whole context
                        emb_ctx.reset(llama_init_from_model(embed_model.get(), p));
                        if (!emb_ctx) fail("embedding context: cannot create it");
                    }
                    r.v = embed_all(emb_ctx.get(), embed_model.get(), e->texts);
                }
            } catch (const std::exception& x) {
                r.err = x.what();
            }
            e->out.send(std::move(r));
            continue;
        }
        auto& g = std::get<Req::Generate>(req->v);
        try {
            if (!chat) fail("no chat model (set AXIOM_ENGINE_MODEL)");
            if (!live) {
                if (!chat_model) {
                    uint32_t want = CTX_TOKENS;
                    if (auto v = env("AXIOM_ENGINE_CTX")) try {
                            want = static_cast<uint32_t>(std::stoul(*v));
                        } catch (const std::exception&) {
                        }
                    auto pl = plan(need(*chat), budget(), want);
                    auto t = clock::now();
                    chat_model = load(*chat, pl.gpu_layers);
                    set(std::format("chat model loaded in {:.1f} s: {}", std::chrono::duration<double>(clock::now() - t).count(), pl.note));
                    chat_plan = pl;
                }
                auto p = llama_context_default_params();
                p.n_ctx = chat_plan ? chat_plan->ctx : CTX_TOKENS;
                p.n_seq_max = SEQS;
                p.kv_unified = true;
                p.n_batch = BATCH;
                Ctx ctx(llama_init_from_model(chat_model.get(), p), llama_free);
                if (!ctx) fail("chat context: cannot create it");
                auto cells = static_cast<int32_t>(llama_n_ctx(ctx.get()));
                auto limit = std::min(cells, llama_model_n_ctx_train(chat_model.get()));
                set("in use: " + (chat_plan ? chat_plan->note : ""));
                live.emplace(Chat{chat_model.get(), std::move(ctx), cells, limit, {}, {}, {}});
            }
            live->waiting.push_back({g.tier, tick, std::move(g.prompt), std::move(g.prefix), g.max_tokens, std::move(g.out)});
        } catch (const std::exception& x) {
            g.out.send({GenMsg::Err, x.what()});
        }
    }
}

// --- Engine ------------------------------------------------------------------------------------------

std::shared_ptr<Engine> Engine::from_env() {
    auto chat = env("AXIOM_ENGINE_MODEL"), emb = env("AXIOM_ENGINE_EMBED");
    if (!chat && !emb) return nullptr;
    auto secs = [](const char* k, double d) {
        if (auto v = env(k)) try {
                return std::stod(*v);
            } catch (const std::exception&) {
            }
        return d;
    };
    Idle idle{secs("AXIOM_ENGINE_IDLE", 120.0), secs("AXIOM_ENGINE_UNLOAD", 900.0)};
    std::optional<Path> c, e;
    if (chat) c = resolve(*chat);
    if (emb) e = resolve(*emb);
    return load(c, e, idle);
}

std::shared_ptr<Engine> Engine::load(std::optional<Path> chat, std::optional<Path> embed, Idle idle) {
    auto [tx, rx] = channel<Req>();
    auto [ready_tx, ready_rx] = channel<std::pair<size_t, std::string>>();
    bool llm = chat.has_value();
    auto state = std::make_shared<State>();
    state->second = "nothing loaded yet";
    platform::spawn_thread(8 << 20, [chat, embed, idle, rx = std::make_shared<Receiver<Req>>(std::move(rx)), ready_tx, state]() mutable {
        size_t dim;
        try {
            // the embedding size comes from the GGUF metadata alone, so no weights load at start
            if (embed) {
                auto m = vocab_only(*embed);
                auto n = meta_u64(m.get(), arch(m.get()) + ".embedding_length");
                if (!n) fail("{}: no embedding length", embed->string());
                dim = *n;
            } else {
                dim = LocalBackend::HASH_DIM;
            }
        } catch (const std::exception& e) {
            ready_tx.send({0, e.what()});
            return;
        }
        ready_tx.send({dim, ""});
        ready_tx.close();
        while (auto first = rx->recv()) {
            std::optional<Sender<int>> ack;
            switch (run(chat, embed, std::move(*first), *rx, idle, *state, ack)) {
                case Exit::Idle: {
                    std::lock_guard l(state->first);
                    state->second = "models unloaded; their files stay in the OS cache for a quick reload";
                    break;
                }
                case Exit::Stop:
                    ack->send(0);  // the models were freed when `run` returned
                    return;
                case Exit::Closed: return;
            }
        }
    });
    auto ready = ready_rx.recv();
    if (!ready) fail("engine thread died while loading");
    if (!ready->second.empty()) throw Error(ready->second);
    {
        std::lock_guard l(engines().first);
        engines().second.push_back(tx);
    }
    return std::make_shared<Engine>(std::move(tx), ready->first, llm, state);
}

Engine::~Engine() {
    auto [ack, done] = channel<int>();
    if (tx.send(Req{Req::Stop{std::move(ack)}})) done.recv_for(std::chrono::seconds(5));
}

void Engine::send(Req r) {
    if (!tx.send(std::move(r))) fail("engine thread is gone");
}

Vecs Engine::embed(const std::vector<std::string>& texts) {
    auto [out, rx] = channel<EmbedReply>();
    send(Req{Req::Embed{texts, std::move(out)}});
    auto r = rx.recv();
    if (!r) fail("engine thread is gone");
    if (r->err) throw Error(*r->err);
    return std::move(r->v);
}

std::string Engine::generate(const std::string& prompt) {
    std::string text;
    if (!generate_stream(INTERACTIVE, prompt, "", SIZE_MAX, [&](const std::string& p) {
            text += p;
            return true;
        }))
        fail("the answer stopped early");
    return text;
}

std::string Engine::describe() const {
    std::lock_guard l(state->first);
    return "engine: " + state->second;
}

bool Engine::generate_stream(uint8_t tier, const std::string& prompt, const std::string& prefix, size_t max_tokens, const Piece& piece) {
    if (!llm_) fail("no chat model loaded (set AXIOM_ENGINE_MODEL)");
    auto [out, rx] = channel<GenMsg>();
    send(Req{Req::Generate{tier, prompt, prefix, max_tokens, std::move(out)}});
    while (auto m = rx.recv()) {
        switch (m->kind) {
            case GenMsg::Piece:
                if (!piece(m->s)) return false;  // closing `rx` pauses the sequence at its next token
                break;
            case GenMsg::Done: return true;
            case GenMsg::Err: throw Error(m->s);
        }
    }
    return false;  // the slice ended
}

}  // namespace ax::engine
