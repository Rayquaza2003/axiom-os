#include "ai.hpp"

#include <zlib.h>

#include <cmath>

namespace ax {

/// Fails when the server kept fewer prompt tokens than `chars` of text can hold. Ollama cuts a prompt longer
/// than its context (`OLLAMA_CONTEXT_LENGTH`) without saying so, and reports the tokens it kept.
/// ponytail: 6 chars a token is a floor no real tokenizer reaches, so only a cut of about a third or more
/// shows; ask the server its context length when a mild cut matters.
static void whole(size_t chars, const json& usage) {
    if (auto kept = ju64(jget(usage, "prompt_tokens")); kept && chars > 6 * *kept)
        fail("the prompt ({} chars) did not fit the server's context: it kept {} tokens. Raise it (Ollama: OLLAMA_CONTEXT_LENGTH=32768)",
             chars, *kept);
}

static std::optional<std::string> env(const char* k) {
    const char* v = std::getenv(k);
    return v && *v ? std::optional<std::string>(v) : std::nullopt;
}

std::shared_ptr<LocalBackend> LocalBackend::from_env() {
    auto url = [](const char* k) { return env(k).value_or("http://localhost:11434"); };
    auto b = offline();
    if (auto m = env("AXIOM_LLM_MODEL")) b->llm_ = std::pair(url("AXIOM_LLM_URL"), *m);
    if (auto m = env("AXIOM_EMBED_MODEL")) {
        b->embed_ = std::pair(url("AXIOM_EMBED_URL"), *m);
        b->dim_ = b->embed({"probe"})[0].size();
    }
    return b;
}

std::shared_ptr<LocalBackend> LocalBackend::offline() {
    auto b = std::make_shared<LocalBackend>();
    b->dim_ = HASH_DIM;
    return b;
}

Vec LocalBackend::hash_embed(std::string_view text) {
    Vec v(HASH_DIM, 0.0f);
    auto lowered = lower(text);
    std::string_view s = lowered;
    size_t i = 0;
    while (i < s.size()) {
        auto alnum = [&](size_t k) { return k < s.size() && std::isalnum(static_cast<unsigned char>(s[k])) && !(s[k] & 0x80); };
        while (i < s.size() && !alnum(i)) i++;
        size_t j = i;
        while (alnum(j)) j++;
        if (j > i) {
            auto w = s.substr(i, j - i);
            if (w.size() > 3 && w.back() == 's') w.remove_suffix(1);
            auto h = static_cast<uint32_t>(crc32(0, reinterpret_cast<const Bytef*>(w.data()), static_cast<uInt>(w.size())));
            v[h % HASH_DIM] += (h >> 16) & 1 ? 1.0f : -1.0f;
        }
        i = j;
    }
    float n = 0;
    for (float x : v) n += x * x;
    n = std::sqrt(n);
    if (n > 0)
        for (float& x : v) x /= n;
    return v;
}

Vecs LocalBackend::embed(const std::vector<std::string>& texts) {
    Vecs out;
    if (!embed_) {
        for (auto& t : texts) out.push_back(hash_embed(t));
        return out;
    }
    auto& [url, model] = *embed_;
    json body = {{"model", model}, {"input", texts}};
    auto r = platform::http_json(url + "/v1/embeddings", &body, 120);
    auto& data = jget(r, "data");
    if (!data.is_array()) fail("bad embeddings reply");
    for (auto& d : data) {
        auto& e = jget(d, "embedding");
        if (!e.is_array()) fail("bad embedding");
        Vec v;
        for (auto& x : e) v.push_back(static_cast<float>(jf64(x).value_or(0.0)));
        out.push_back(std::move(v));
    }
    return out;
}

std::string LocalBackend::generate(const std::string& prompt) {
    if (!llm_) fail("no LLM configured");
    auto& [url, model] = *llm_;
    json body = {{"model", model}, {"messages", {{{"role", "user"}, {"content", prompt}}}}, {"stream", false}};
    auto r = platform::http_json(url + "/v1/chat/completions", &body, 300);
    whole(prompt.size(), jget(r, "usage"));
    return jstr_or(J(r, "choices", 0, "message", "content"), "");
}

/// Server-sent events from `/v1/chat/completions`. A partial answer is resumed by sending it as a trailing
/// assistant message, which the server continues (Ollama and llama-server do; their prompt cache makes an
/// uninterrupted continuation nearly free).
bool LocalBackend::generate_stream(uint8_t, const std::string& prompt, const std::string& prefix, size_t max_tokens,
                                   const Piece& piece) {
    if (!llm_) fail("no LLM configured");
    auto& [url, model] = *llm_;
    json messages = json::array({{{"role", "user"}, {"content", prompt}}});
    if (!prefix.empty()) messages.push_back({{"role", "assistant"}, {"content", prefix}});
    std::optional<std::string> reason;
    bool stopped = false;
    json usage;
    json body = {{"model", model}, {"messages", messages}, {"stream", true}, {"max_tokens", max_tokens},
                 {"stream_options", {{"include_usage", true}}}};
    platform::http_lines(url + "/v1/chat/completions", body, 300, [&](std::string_view line) {
        if (!line.starts_with("data: ")) return true;
        auto data = line.substr(6);
        auto v = try_parse_json(data);
        if (!v) return data != "[DONE]";
        if (jget(*v, "usage").is_object()) usage = (*v)["usage"];
        if (auto r = jstr(J(*v, "choices", 0, "finish_reason"))) reason = r;
        auto s = jstr(J(*v, "choices", 0, "delta", "content"));
        if (s && !s->empty() && !piece(*s)) {
            stopped = true;
            return false;
        }
        return true;
    });
    if (!reason && !stopped) fail("{}: the answer stream ended early", url);
    whole(prompt.size() + prefix.size(), usage);
    return reason && *reason != "length";
}

json LocalBackend::chat(uint8_t, const json& in) {
    if (!llm_) fail("no LLM configured");
    auto& [url, model] = *llm_;
    json body = in;
    body["model"] = model;
    body["stream"] = false;
    body.erase("stream_options");
    auto r = platform::http_json(url + "/v1/chat/completions", &body, 300);
    size_t chars = 0;
    if (auto& m = jget(body, "messages"); m.is_array())
        for (auto& msg : m) {
            auto& c = jget(msg, "content");
            chars += c.is_string() ? c.get_ref<const std::string&>().size() : c.dump().size();
        }
    whole(chars, jget(r, "usage"));
    json choice = J(r, "choices", 0);
    if (!jget(choice, "message").is_object()) fail("{}: no message in the reply", url);
    return choice;
}

QueryResult execute(Store& store, Nrm& nrm, std::string_view q, double now, size_t k, const std::optional<std::string>& scope) {
    std::vector<std::string> sc;
    if (scope) sc.push_back(*scope);
    auto known = store.known_tags();
    auto p = plan(q, known, now);
    if (nrm.backend->has_llm()) {
        // An LLM failure is not fatal: the rule plan stands.
        try {
            p = refine(p, nrm.generate(INTERACTIVE, llm_prompt(q, known)), known);
        } catch (const std::exception&) {
        }
    }
    if (p.confidence < 0.7) {
        Filter f;
        f.tags = sc;
        auto hits = store.keyword(join(p.terms, " "), f, k);
        return {p, Mode::Keyword, hits};
    }
    // With search terms a tag only boosts ranking (a folder name like "data" must not hide other docs).
    // With no terms the tag is the only signal left, so it filters.
    Filter f;
    if (p.terms.empty()) f.tags = p.tags;
    else f.boost = p.tags;
    f.tags.insert(f.tags.end(), sc.begin(), sc.end());
    if (p.t0 && p.t1) f.span = std::pair(*p.t0, *p.t1);
    std::optional<Vec> qvec;
    if (!p.terms.empty()) qvec = nrm.embed(INTERACTIVE, {join(p.terms, " ")}).at(0);
    auto hits = store.search(qvec ? &*qvec : nullptr, f, k);
    return {p, Mode::Hybrid, hits};
}

std::string summarize(Store& store, Nrm& nrm, const std::vector<Hit>& hits) {
    if (hits.empty()) return "No matching documents.";
    if (!nrm.backend->has_llm()) {
        std::vector<std::string> lines;
        for (auto& h : hits) {
            std::string_view body = h.text;
            for (auto l : split(h.text, "\n")) {
                if (l.ends_with('\r')) l.remove_suffix(1);
                if (!trim(l).empty() && !l.starts_with('#')) {
                    body = l;
                    break;
                }
            }
            lines.push_back(std::format("- {}: {}", store.title(h.obj), take_chars(trim(body), 200)));
        }
        return "(extractive; set AXIOM_LLM_MODEL for a real summary)\n" + join(lines, "\n");
    }
    std::string ctx;
    for (auto& h : hits) ctx += std::format("[{}]\n{}\n\n", store.title(h.obj), store.text(h.obj, 1500));
    return nrm.generate(INTERACTIVE, "Summarize these documents concisely, citing titles in brackets.\n\n" + ctx);
}

}  // namespace ax
