// axion: AI as a system resource. One daemon per user owns the model and the NRM. Axiom processes reach it over
// a unix socket (mode 0600: this user only); other programs over an OpenAI-compatible HTTP API, each with its
// own API key.
//
// One scheduler for the machine: a background import in one process and a question asked in another share one
// priority queue, and the model is loaded once. `Axiom::open_default` uses the daemon when it runs and falls
// back to in-process inference when it does not. The store stays in each process (SQLite coordinates them);
// only inference goes through here.
//
// Socket protocol: one length-prefixed JSON request per connection, `{"op": "info" | "status" | "embed" |
// "generate", "tier": 0..=2, ...}`, answered with `{"ok": ...}` or `{"error": "..."}`.
// API keys: only a hash is stored (`daemon.db`); a key reaches inference, never the user's data.
#include <iostream>
#include <thread>

#include "shell.hpp"

namespace ax::daemon {

constexpr size_t MAX_MSG = 64 << 20;
constexpr size_t MAX_BODY = 32 << 20;
/// The one model the HTTP API lists. Requests may name any model; axion serves the one it was started with.
constexpr const char* MODEL = "axiom";

std::string http_addr() {
    const char* v = std::getenv("AXIOM_HTTP");
    return v ? v : "127.0.0.1:7779";
}

double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    auto i = static_cast<size_t>(std::ceil(p * static_cast<double>(v.size())));
    return v[std::clamp<size_t>(i, 1, v.size()) - 1];
}

std::string fmt_secs(double s) {
    return s < 1.0 ? std::format("{:.0f} ms", s * 1e3) : std::format("{:.2f} s", s);
}

// --- API keys ----------------------------------------------------------------------------------------

static Db keydb(const Path& home) {
    Db c(home / "daemon.db");
    c.exec("create table if not exists keys(client text primary key, hash text not null, ts real)");
    // tables from before per-key tiers gain the column; this fails harmlessly once it exists
    try {
        c.exec("alter table keys add column tier integer not null default 1");
    } catch (const Error&) {
    }
    return c;
}

std::string issue_key(const Path& home, const std::string& client, uint8_t tier) {
    bool ok = client != "local" && !client.empty() &&
              std::all_of(client.begin(), client.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || std::string_view("-_.").find(c) != std::string_view::npos; });
    if (!ok) fail("client name must be letters, digits, '-', '_' or '.' (and not \"local\")");
    auto key = "ax-" + hex(platform::random_bytes(32));
    keydb(home).run("insert or replace into keys(client, hash, ts, tier) values(?,?,?,?)", client, blake3_hex(key), platform::now(),
                    static_cast<int64_t>(std::min(tier, BACKGROUND)));
    return key;
}

bool revoke_key(const Path& home, const std::string& client) {
    return keydb(home).run("delete from keys where client=?", client) > 0;
}

/// Read per request, so `key` and `revoke` act without a restart.
static std::optional<std::pair<std::string, uint8_t>> key_owner(const Path& home, const std::string& key) {
    try {
        auto db = keydb(home);
        auto st = db.prep("select client, tier from keys where hash=?");
        if (!st.args(blake3_hex(key)).step()) return std::nullopt;
        return std::pair(st.text(0), static_cast<uint8_t>(st.i64(1)));
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

// --- server --------------------------------------------------------------------------------------------

namespace {
/// (status, content type, body)
struct Reply {
    int status;
    const char* ctype;
    std::string body;
};

Reply ok(const json& v) {
    return {200, "application/json", dump(v)};
}

Reply error(int status, const std::string& msg) {
    return {status, "application/json", dump({{"error", {{"message", msg}, {"type", "axiom"}}}})};
}

/// One prompt from a chat without tools. A lone message passes through as is.
/// ponytail: roles become text, so the server's chat template sees a single user turn (this path slices and
/// preempts; `NpuBackend::chat` keeps the turns but runs whole).
std::optional<std::string> prompt_of(const json& messages) {
    if (!messages.is_array() || messages.empty()) return std::nullopt;
    auto text = [](const json& c) -> std::optional<std::string> {
        if (c.is_string()) return c.get<std::string>();
        if (c.is_array()) {
            std::vector<std::string> parts;
            for (auto& p : c)
                if (auto t = jstr(jget(p, "text"))) parts.push_back(*t);
            return join(parts, "\n");
        }
        return std::nullopt;
    };
    if (messages.size() == 1) return text(jget(messages[0], "content"));
    std::vector<std::string> turns;
    for (auto& m : messages) {
        auto role = jstr(jget(m, "role"));
        auto t = text(jget(m, "content"));
        if (!role || !t) return std::nullopt;
        turns.push_back(*role + ": " + *t);
    }
    return join(turns, "\n\n") + "\n\nassistant:";
}

struct Daemon {
    Path home;
    Nrm nrm;
    double started;
    std::optional<std::string> http;
    /// Per client ("local" = Axiom processes; others = API key names): requests, and seconds spent on them.
    std::mutex m;
    std::map<std::string, std::pair<uint64_t, double>> clients;

    template <class F>
    auto timed(const std::string& client, F f) -> decltype(f()) {
        double t = platform::now();
        Defer d{[&] {
            std::lock_guard l(m);
            auto& c = clients[client];
            c = {c.first + 1, c.second + platform::now() - t};
        }};
        return f();
    }

    Vecs embed(const std::string& client, uint8_t tier, std::vector<std::string> texts) {
        return timed(client, [&] { return nrm.embed(tier, std::move(texts)); });
    }

    std::string generate(const std::string& client, uint8_t tier, const std::string& prompt) {
        return timed(client, [&] { return nrm.generate(tier, prompt); });
    }

    json status() {
        auto [rt, ia, bg] = nrm.queued();
        auto recent = nrm.recent();
        auto tier = [&](uint8_t t) {
            std::vector<double> waits;
            double run = 0;
            for (auto& j : recent)
                if (j.tier == t) waits.push_back(j.waited), run += j.ran;
            return json{{"jobs", waits.size()}, {"wait_p50", percentile(waits, 0.5)}, {"wait_p95", percentile(waits, 0.95)}, {"run_s", run}};
        };
        json cl = json::object();
        {
            std::lock_guard l(m);
            for (auto& [k, v] : clients) cl[k] = {{"requests", v.first}, {"seconds", v.second}};
        }
        return {
            {"uptime_s", platform::now() - started},
            {"dim", nrm.backend->dim()},
            {"llm", nrm.backend->has_llm()},
            {"backend", nrm.backend->describe()},
            {"http", http ? json(*http) : json()},
            {"queued", {{"realtime", rt}, {"interactive", ia}, {"background", bg}}},
            {"recent", {{"realtime", tier(REALTIME)}, {"interactive", tier(INTERACTIVE)}, {"background", tier(BACKGROUND)}}},
            {"clients", cl},
        };
    }

    json op(const json& req) {
        uint8_t tier = INTERACTIVE;
        if (auto t = ju64(jget(req, "tier"))) tier = static_cast<uint8_t>(std::min<uint64_t>(*t, BACKGROUND));
        auto o = jstr_or(jget(req, "op"), "");
        if (o == "info") return {{"dim", nrm.backend->dim()}, {"llm", nrm.backend->has_llm()}};
        if (o == "status") return status();
        if (o == "embed") return embed("local", tier, jget(req, "texts").get<std::vector<std::string>>());
        if (o == "generate") {
            auto p = jstr(jget(req, "prompt"));
            if (!p) fail("prompt required");
            return generate("local", tier, *p);
        }
        fail("unknown op {}", q(o));
    }

    void serve_local(platform::Conn c) {
        json reply;
        try {
            auto req = try_parse_json(c.recv(MAX_MSG));
            if (!req) fail("request is not JSON");
            reply = {{"ok", op(*req)}};
        } catch (const std::exception& e) {
            reply = {{"error", e.what()}};
        }
        try {
            c.send(dump(reply));
        } catch (const std::exception&) {
        }
    }

    void serve_http(platform::Conn c) {
        std::optional<Reply> reply;
        try {
            auto req = c.http_request(MAX_BODY);
            reply = route(req, c);
        } catch (const std::exception& e) {
            reply = error(400, e.what());
        }
        // nullopt: the handler streamed its own response
        if (!reply) return;
        if (reply->status >= 500) std::cerr << std::format("axion: HTTP {}: {}\n", reply->status, reply->body);
        try {
            c.http_respond(reply->status, reply->ctype, reply->body);
        } catch (const std::exception&) {
        }
    }

    std::optional<Reply> route(const platform::HttpRequest& req, platform::Conn& c) {
        std::optional<std::pair<std::string, uint8_t>> owner;
        if (auto a = req.header("authorization"); a && a->starts_with("Bearer ")) owner = key_owner(home, std::string(trim(a->substr(7))));
        if (!owner) return error(401, "missing or unknown API key (create one with `axiom daemon key NAME`)");
        auto& [client, tier] = *owner;
        json body;
        if (!req.body.empty()) {
            try {
                body = parse_json(req.body);
            } catch (const std::exception& e) {
                return error(400, std::string("body is not JSON: ") + e.what());
            }
        }
        auto path = req.path.substr(0, req.path.find('?'));
        if (req.method == "GET" && path == "/v1/models")
            return ok({{"object", "list"}, {"data", {{{"id", MODEL}, {"object", "model"}, {"owned_by", "axiom"}}}}});
        if (req.method == "POST" && path == "/v1/embeddings") return embeddings(client, tier, body);
        if (req.method == "POST" && path == "/v1/chat/completions") return chat(client, tier, body, c);
        return error(404, std::format("no route {} {}", req.method, path));
    }

    /// API requests run at their key's tier (`axiom daemon key NAME --tier background` for a bulk client).
    Reply embeddings(const std::string& client, uint8_t tier, const json& body) {
        std::vector<std::string> texts;
        auto& input = jget(body, "input");
        if (input.is_string()) {
            texts.push_back(input.get<std::string>());
        } else {
            try {
                texts = input.get<std::vector<std::string>>();
            } catch (const std::exception&) {
                return error(400, "input must be a string or a list of strings");
            }
        }
        try {
            auto v = embed(client, tier, texts);
            json data = json::array();
            for (size_t i = 0; i < v.size(); i++) data.push_back({{"object", "embedding"}, {"index", i}, {"embedding", v[i]}});
            return ok({{"object", "list"}, {"model", MODEL}, {"data", data}, {"usage", {{"prompt_tokens", 0}, {"total_tokens", 0}}}});
        } catch (const std::exception& e) {
            return error(500, e.what());
        }
    }

    /// nullopt when it streamed the answer itself (`stream: true`).
    std::optional<Reply> chat(const std::string& client, uint8_t tier, const json& body, platform::Conn& c) {
        if (!nrm.backend->has_llm()) return error(503, "no LLM configured (start axion with AXIOM_LLM_MODEL set)");
        auto id = std::format("chatcmpl-{}", static_cast<uint64_t>(platform::now() * 1e6));
        auto created = static_cast<int64_t>(platform::now());
        bool tools = body.is_object() && body.contains("tools");
        if (auto& m = jget(body, "messages"); m.is_array())
            for (auto& msg : m) tools = tools || jget(msg, "role") == "tool";
        if (tools) {
            // the backend sees the whole chat, so tool calls and results pass through
            if (jget(body, "stream") == true) return error(400, "stream with tools is not supported; send stream: false");
            try {
                auto choice = timed(client, [&] { return nrm.chat(tier, body); });
                choice["index"] = 0;
                return ok({{"id", id}, {"object", "chat.completion"}, {"created", created}, {"model", MODEL}, {"choices", {choice}}});
            } catch (const std::exception& e) {
                return error(std::string(e.what()) == NO_TOOLS ? 400 : 500, e.what());
            }
        }
        auto prompt = prompt_of(jget(body, "messages"));
        if (!prompt) return error(400, "messages must be a non-empty list of {role, content}");
        if (jget(body, "stream") != true) {
            try {
                auto text = generate(client, tier, *prompt);
                return ok({{"id", id}, {"object", "chat.completion"}, {"created", created}, {"model", MODEL},
                           {"choices", {{{"index", 0}, {"message", {{"role", "assistant"}, {"content", text}}}, {"finish_reason", "stop"}}}}});
            } catch (const std::exception& e) {
                return error(500, e.what());
            }
        }
        // pieces go out as the model makes them; a client that hangs up cancels the generation
        auto event = [&](const json& delta, const json& finish) {
            return "data: " + dump({{"id", id}, {"object", "chat.completion.chunk"}, {"created", created}, {"model", MODEL},
                                    {"choices", {{{"index", 0}, {"delta", delta}, {"finish_reason", finish}}}}}) + "\n\n";
        };
        try {
            c.http_start(200, "text/event-stream");
            c.http_chunk(event({{"role", "assistant"}, {"content", ""}}, nullptr));
        } catch (const std::exception&) {
            return std::nullopt;
        }
        std::string end;
        try {
            timed(client, [&] {
                return nrm.generate_with(tier, *prompt, [&](const std::string& piece) {
                    try {
                        c.http_chunk(event({{"content", piece}}, nullptr));
                        return true;
                    } catch (const std::exception&) {
                        return false;
                    }
                });
            });
            end = event(json::object(), "stop");
        } catch (const std::exception& e) {
            end = "data: " + dump({{"error", {{"message", e.what()}, {"type", "axiom"}}}}) + "\n\n";
        }
        try {
            c.http_chunk(end + "data: [DONE]\n\n");
            c.http_chunk("");
        } catch (const std::exception&) {
        }
        return std::nullopt;
    }
};

/// ponytail: one thread per connection; a pool if many clients connect at once.
void accept_loop(std::shared_ptr<Daemon> d, std::shared_ptr<platform::Listener> l, void (Daemon::*serve)(platform::Conn)) {
    std::thread([d, l, serve] {
        while (true) {
            try {
                auto c = std::make_shared<platform::Conn>(l->accept());
                std::thread([d, c, serve] { ((*d).*serve)(std::move(*c)); }).detach();
            } catch (const std::exception& e) {
                std::cerr << "axion: accept: " << e.what() << "\n";
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
    }).detach();
}
}  // namespace

std::optional<std::string> start(const Path& home, std::shared_ptr<NpuBackend> backend, const std::optional<std::string>& http) {
    auto local = std::make_shared<platform::Listener>(platform::listen_local(home / SOCK));
    // a busy port must not take the socket (and every Axiom process) down with it
    std::shared_ptr<platform::Listener> hl;
    if (http) try {
            hl = std::make_shared<platform::Listener>(platform::listen(*http));
        } catch (const std::exception& e) {
            std::cerr << std::format("axion: no HTTP API on {}: {}\n", *http, e.what());
        }
    auto d = std::make_shared<Daemon>(home, Nrm(std::move(backend), AGING_S), platform::now(), std::nullopt);
    if (hl) d->http = hl->local_addr();
    accept_loop(d, local, &Daemon::serve_local);
    if (hl) accept_loop(d, hl, &Daemon::serve_http);
    return d->http;
}

// --- client --------------------------------------------------------------------------------------------

static json request(platform::Conn c, const json& req) {
    c.send(dump(req));
    auto reply = parse_json(c.recv(MAX_MSG));
    if (auto e = jstr(jget(reply, "error"))) fail("axion: {}", *e);
    return jget(reply, "ok");
}

json DaemonBackend::call(const json& req) const {
    return request(platform::dial_local(sock), req);
}

Vecs DaemonBackend::embed_at(uint8_t tier, const std::vector<std::string>& texts) {
    return call({{"op", "embed"}, {"tier", tier}, {"texts", texts}}).get<Vecs>();
}

std::string DaemonBackend::generate_at(uint8_t tier, const std::string& prompt) {
    return call({{"op", "generate"}, {"tier", tier}, {"prompt", prompt}}).get<std::string>();
}

std::shared_ptr<DaemonBackend> connect(const Path& home) {
    auto sock = home / SOCK;
    std::optional<platform::Conn> c;
    try {
        c.emplace(platform::dial_local(sock));
    } catch (const std::exception&) {
        return nullptr;
    }
    auto info = request(std::move(*c), {{"op", "info"}});
    auto dim = ju64(jget(info, "dim"));
    if (!dim) fail("axion sent no embedding dim");
    return std::make_shared<DaemonBackend>(sock, *dim, jget(info, "llm") == true);
}

std::optional<json> status(const Path& home) {
    std::optional<platform::Conn> c;
    try {
        c.emplace(platform::dial_local(home / SOCK));
    } catch (const std::exception&) {
        return std::nullopt;
    }
    return request(std::move(*c), {{"op", "status"}});
}

}  // namespace ax::daemon
