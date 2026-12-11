// axion gate: one NRM for every process, OpenAI-compatible API behind per-client keys.
#include <sys/socket.h>

#include "check.hpp"

using namespace ax;

/// Offline embeddings; an LLM that echoes its prompt and records it. The prompt "hold" blocks until released.
struct Echo : NpuBackend {
    std::mutex m;
    std::vector<std::string> calls;
    std::shared_ptr<Receiver<int>> hold;
    size_t dim() const override { return LocalBackend::HASH_DIM; }
    Vecs embed(const std::vector<std::string>& texts) override { return LocalBackend::offline()->embed(texts); }
    bool has_llm() const override { return true; }
    std::string generate(const std::string& p) override {
        if (p == "hold") hold->recv();
        std::lock_guard l(m);
        calls.push_back(p);
        return "echo: " + p;
    }
    /// Calls the first tool it is given, and records the tier as "chat@TIER".
    json chat(uint8_t tier, const json& body) override {
        {
            std::lock_guard l(m);
            calls.push_back(std::format("chat@{}", tier));
        }
        auto name = J(body, "tools", 0, "function", "name");
        return {{"message", {{"role", "assistant"}, {"content", ""}, {"tool_calls", {{{"id", "c1"}, {"type", "function"}, {"function", {{"name", name}, {"arguments", "{}"}}}}}}}},
                {"finish_reason", "tool_calls"}};
    }
    std::vector<std::string> got() {
        std::lock_guard l(m);
        return calls;
    }
    void clear() {
        std::lock_guard l(m);
        calls.clear();
    }
};

/// One raw HTTP exchange: (status, body).
static std::pair<int, std::string> raw(const std::string& addr, const std::string& req) {
    auto c = platform::dial(addr);
    c.write_all(req);
    std::string out;
    char buf[4096];
    for (ssize_t n; (n = ::recv(c.raw(), buf, sizeof buf, 0)) > 0;) out.append(buf, n);
    auto split_at = out.find("\r\n\r\n");
    return {std::stoi(out.substr(9, 3)), out.substr(split_at + 4)};
}

static std::pair<int, std::string> http(const std::string& addr, const std::string& method, const std::string& path, const std::optional<std::string>& key,
                                        const std::string& body) {
    std::string auth = key ? "Authorization: Bearer " + *key + "\r\n" : "";
    return raw(addr, std::format("{} {} HTTP/1.1\r\nHost: x\r\n{}Content-Length: {}\r\n\r\n{}", method, path, auth, body.size(), body));
}

/// The body of a chunked response, unchunked.
static std::string unchunk(std::string s) {
    std::string out;
    while (true) {
        auto eol = s.find("\r\n");
        size_t n = std::stoul(s.substr(0, eol), nullptr, 16);
        if (n == 0) return out;
        out += s.substr(eol + 2, n);
        s = s.substr(eol + 2 + n + 2);
    }
}

int main() {
    TempDir tmp;
    auto home = tmp / "home";
    fs::create_directories(home);
    auto [release, held] = channel<int>();
    auto echo = std::make_shared<Echo>();
    echo->hold = std::make_shared<Receiver<int>>(std::move(held));
    CHECK(!daemon::connect(home), "no daemon yet: processes run inference themselves");
    auto addr = *daemon::start(home, echo, "127.0.0.1:0");
    CHECK(!error_of([&] { daemon::start(home, echo, std::nullopt); }).empty(), "one daemon per home");

    // an Axiom process sends its inference to the daemon
    write(tmp / "docs/q3-revenue.md", "Q3 revenue grew 12 percent.");
    auto client = daemon::connect(home);
    CHECK(client && client->dim() == echo->dim() && client->has_llm());
    auto ax = Axiom::open(home, client);
    ax.import(tmp / "docs", std::nullopt);
    auto [r, text] = ax.ask("summarize revenue", platform::now(), std::nullopt, false);
    CHECK(!r.hits.empty() && text.starts_with("echo: Summarize these documents"), text);

    // tiers cross processes: with the worker busy, a later INTERACTIVE job beats an earlier BACKGROUND one
    echo->clear();
    auto job = [&](uint8_t tier, const char* p) {
        auto c = daemon::connect(home);
        auto f = std::async(std::launch::async, [c, tier, p] { return c->generate_at(tier, p); });
        sleep_ms(100);
        return f;
    };
    std::future<std::string> jobs[] = {job(REALTIME, "hold"), job(BACKGROUND, "bg"), job(INTERACTIVE, "ia")};
    auto s = *daemon::status(home);
    CHECK(s["queued"]["background"] == 1 && s["queued"]["interactive"] == 1, s.dump());
    release.send(1);
    for (auto& f : jobs) (void)f.get();
    CHECK((echo->got() == std::vector<std::string>{"hold", "ia", "bg"}));
    s = *daemon::status(home);
    CHECK(s["recent"]["background"]["wait_p95"].get<double>() > s["recent"]["interactive"]["wait_p95"].get<double>(),
          "the earlier background job waited longer: " + s.dump());
    auto bg_jobs = s["recent"]["background"]["jobs"].get<uint64_t>();

    // HTTP API: no key, no service
    CHECK(http(addr, "GET", "/v1/models", std::nullopt, "").first == 401);
    CHECK(http(addr, "GET", "/v1/models", "ax-guess", "").first == 401);
    CHECK(!error_of([&] { daemon::issue_key(home, "local", INTERACTIVE); }).empty(), "\"local\" names Axiom processes");
    auto key = daemon::issue_key(home, "editor", INTERACTIVE);
    auto [st, body] = http(addr, "GET", "/v1/models", key, "");
    CHECK(st == 200 && parse_json(body)["data"][0]["id"] == "axiom");

    std::tie(st, body) = http(addr, "POST", "/v1/embeddings", key, R"({"model":"x","input":["q3 revenue","lisbon"]})");
    auto v = parse_json(body);
    CHECK(st == 200 && v["data"].size() == 2, body);
    CHECK(v["data"][1]["embedding"].size() == echo->dim());

    std::tie(st, body) = http(addr, "POST", "/v1/chat/completions", key, R"({"model":"x","messages":[{"role":"user","content":"hi"}]})");
    CHECK(st == 200 && parse_json(body)["choices"][0]["message"]["content"] == "echo: hi", body);
    auto chat = R"({"messages":[{"role":"system","content":"be brief"},{"role":"user","content":[{"type":"text","text":"hi"}]}],"stream":true})";
    std::tie(st, body) = http(addr, "POST", "/v1/chat/completions", key, chat);
    body = unchunk(body);
    CHECK(st == 200 && body.find("data: [DONE]") != std::string::npos, body);
    std::string streamed;
    json last;
    for (auto l : split(body, "\n")) {
        if (!l.starts_with("data: {")) continue;
        last = parse_json(l.substr(6));
        if (auto c = jstr(J(last, "choices", 0, "delta", "content"))) streamed += *c;
    }
    CHECK(streamed == "echo: system: be brief\n\nuser: hi\n\nassistant:", streamed);
    CHECK(last["choices"][0]["finish_reason"] == "stop");

    CHECK(http(addr, "POST", "/v1/chat/completions", key, R"({"messages":[]})").first == 400);
    CHECK(http(addr, "POST", "/v1/embeddings", key, "not json").first == 400);
    CHECK(http(addr, "GET", "/v1/nothing", key, "").first == 404);
    CHECK(raw(addr, "garbage\r\n\r\n").first == 400);
    CHECK(raw(addr, "POST /v1/embeddings HTTP/1.1\r\nContent-Length: 999999999999\r\n\r\n").first == 400);

    s = *daemon::status(home);
    CHECK(s["clients"]["editor"]["requests"] == 3, s.dump());
    CHECK(s["clients"]["local"]["requests"].get<uint64_t>() >= 5 && s["clients"]["local"]["seconds"].get<double>() > 0, s.dump());

    // tool calls pass through whole, at the key's tier
    echo->clear();
    auto bot = daemon::issue_key(home, "bot", BACKGROUND);
    std::string tools = R"({"messages":[{"role":"user","content":"price of AAPL?"}],"tools":[{"type":"function","function":{"name":"get_price","parameters":{}}}]})";
    std::tie(st, body) = http(addr, "POST", "/v1/chat/completions", bot, tools);
    v = parse_json(body);
    CHECK(st == 200 && v["choices"][0]["message"]["tool_calls"][0]["function"]["name"] == "get_price", body);
    CHECK(v["choices"][0]["finish_reason"] == "tool_calls");
    http(addr, "POST", "/v1/embeddings", bot, R"({"input":"x"})");
    CHECK(echo->got() == std::vector<std::string>{"chat@2"});
    s = *daemon::status(home);
    CHECK(s["recent"]["background"]["jobs"].get<uint64_t>() - bg_jobs == 2, "chat and embed ran at BACKGROUND: " + s.dump());
    auto streamed_tools = replace_all(tools, "\"tools\"", "\"stream\":true,\"tools\"");
    CHECK(http(addr, "POST", "/v1/chat/completions", bot, streamed_tools).first == 400);

    // revoking a key bites on the next request
    CHECK(daemon::revoke_key(home, "editor"));
    CHECK(http(addr, "GET", "/v1/models", key, "").first == 401);
    std::cout << "daemon: ok\n";
}
