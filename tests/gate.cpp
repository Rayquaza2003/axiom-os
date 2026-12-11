// Prototype gate: import, planner, hybrid search, egress firewall, NRM priority, aging and preemption.
#include "check.hpp"

using namespace ax;

/// Takes 100 ms per embed call and records the first text of each call.
struct Slow : NpuBackend {
    std::mutex m;
    std::vector<std::string> calls;
    size_t dim() const override { return 1; }
    Vecs embed(const std::vector<std::string>& texts) override {
        sleep_ms(100);
        std::lock_guard l(m);
        calls.push_back(texts[0]);
        return Vecs(texts.size(), Vec{1.0f});
    }
    bool has_llm() const override { return false; }
    std::string generate(const std::string&) override { throw Error("unreachable"); }
};

template <class F>
std::string denied(F f) {
    try {
        f();
    } catch (const Denied& e) {
        return e.what();
    }
    CHECK(false, "egress should be denied");
    return "";
}

int main() {
    double now = local(2026, 10, 1, 12);
    TempDir tmp;
    auto docs = tmp / "docs";
    double q3 = local(2026, 8, 15, 12), old = local(2026, 2, 3, 12);
    write_at(docs / "finance/q3-revenue.md", "Q3 revenue grew 12 percent driven by enterprise renewals.", q3);
    write_at(docs / "finance/q3-budget.md", "Budget review: marketing spend cut, hiring paused.", q3);
    write_at(docs / "travel/trip.md", "Flights to Lisbon booked for the offsite.", q3);
    write_at(docs / "finance/q1-plan.md", "Q1 plan: launch pricing experiment.", old);
    write_at(docs / "data/sync.md", "Sync protocol replicates objects between devices.", old);
    write_at(docs / "security/egress.md", "The egress firewall blocks model context from leaving the device.", old);

    auto sent = std::make_shared<std::vector<std::string>>();
    Transport transport = [sent](const std::string& d, const json&) {
        sent->push_back(d);
        return json{{"response", "cloud"}};
    };
    auto ax = Axiom::open(tmp / "home", LocalBackend::offline(), {}, transport);
    auto titles = [&](const std::vector<Hit>& hits) {
        std::vector<std::string> t;
        for (auto& h : hits) t.push_back(ax.store.title(h.obj));
        std::sort(t.begin(), t.end());
        return t;
    };

    // data plane: import, dedupe, incremental, chunked storage round-trips
    CHECK(ax.import(docs, std::nullopt) == 6);
    CHECK(ax.import(docs, std::nullopt) == 0);
    auto oid = ax.store.resolve((docs / "travel/trip.md").string());
    CHECK(ax.store.get(oid) == "Flights to Lisbon booked for the offsite.");

    // large file: content-defined chunks dedupe a shared prefix and reassemble byte-exact
    std::string big(400'000, '\0');
    for (uint32_t i = 0; i < big.size(); i++) big[i] = static_cast<char>(static_cast<uint32_t>(i * 2654435761u) >> 13);
    auto a = ax.store.put(big, now), b = ax.store.put(big.substr(0, 300'000) + "tail", now);
    CHECK(ax.store.get(a) == big);
    auto st = ax.store.db.prep("select count(*), count(distinct blob) from object_chunks where obj in (?,?)");
    CHECK(st.args(a, b).step());
    CHECK(st.i64(1) < st.i64(0), std::format("shared prefix should dedupe chunks ({} of {})", st.i64(1), st.i64(0)));

    // AI core: "Summarize Q3 docs" offline; the time filter excludes Q1
    auto [r, _] = ax.ask("Summarize Q3 docs", now, std::nullopt, false);
    CHECK(r.plan.confidence >= 0.7 && r.mode == Mode::Hybrid);
    CHECK((titles(r.hits) == std::vector<std::string>{"q3-budget.md", "q3-revenue.md", "trip.md"}));
    r = ax.ask("finance docs about revenue", now, std::nullopt, false).first;  // tag + vector
    CHECK(ax.store.title(r.hits[0].obj) == "q3-revenue.md");
    CHECK(r.hits.size() == 6, "tag boosts ranking but never excludes untagged docs");
    // a tag word inside a real question must not hide the right doc (regression: "data" folder tag)
    r = ax.ask("how does the egress firewall protect my data", now, std::nullopt, false).first;
    CHECK(std::find(r.plan.tags.begin(), r.plan.tags.end(), "data") != r.plan.tags.end());
    CHECK(ax.store.title(r.hits[0].obj) == "egress.md");
    r = ax.ask("lisbon", now, std::nullopt, false).first;  // low confidence -> keyword fallback
    CHECK(r.mode == Mode::Keyword);
    CHECK(ax.store.title(r.hits[0].obj) == "trip.md");

    // save writes derived_from edges
    auto [r2, text] = ax.ask("summarize finance", now, std::nullopt, true);
    CHECK(text.find("saved") != std::string::npos);
    CHECK(ax.store.db.i64("select count(*) from edges where type='derived_from'") == static_cast<int64_t>(r2.hits.size()));

    // session state lives in the graph (so it roams): workspaces, active workspace, clipboard
    ax.save_workspace("money", "finance docs");
    ax.save_workspace("money", "finance revenue");
    CHECK((ax.workspaces() == std::vector<std::pair<std::string, std::string>>{{"money", "finance revenue"}}));
    CHECK(error_of([&] { ax.open_workspace(std::nullopt, now); }) == "no active workspace");
    ax.open_workspace("money", now);
    CHECK(ax.active_workspace() == "money");
    CHECK(ax.store.db.i64("select count(*) from tombstones where src='workspace:money'") == 1, "the replaced query leaves a tombstone so the edit syncs");
    CHECK(!ax.clip_current());
    ax.clip_push("first", now);
    ax.clip_push("second copy", now);
    CHECK(ax.clip_current() == "second copy");

    // snapshot + rollback
    auto snap = ax.store.snapshot("before");
    ax.store.tag(oid, "vip", 1.0, "user");
    auto has_vip = [&] {
        auto t = ax.store.known_tags();
        return std::find(t.begin(), t.end(), "vip") != t.end();
    };
    CHECK(has_vip());
    ax.store.rollback(snap);
    CHECK(!has_vip());

    // egress: denied by default and logged; budget beats approval; model-context always needs approval
    std::string url = "https://cloud.example/x";
    CHECK(denied([&] { ax.egress.send(url, {{"a", 1}}, "other"); }) == "blocked other egress to https://cloud.example/x: not approved");
    ax.egress.approve = [](auto&, auto&, size_t, auto&) { return std::string("y"); };
    ax.egress.send(url, {{"a", 1}}, "other");
    CHECK(*sent == std::vector<std::string>{url});
    CHECK(denied([&] { ax.egress.send(url, {{"ctx", "secret"}}, "model-context"); }).find("budget") != std::string::npos);
    ax.egress.set_setting("budget_model_context", "10000");
    ax.egress.approve = nullptr;
    CHECK(denied([&] { ax.egress.send(url, {{"ctx", "secret"}}, "model-context"); }).find("not approved") != std::string::npos);
    std::vector<std::string> log;
    for (auto& row : ax.egress.log()) log.push_back(row.decision);
    CHECK((log == std::vector<std::string>{"deny", "allow", "deny", "deny"}));
    CHECK(*sent == std::vector<std::string>{url}, "denied payloads must never reach the transport");

    // NRM: realtime beats queued background; with aging, an old background job wins
    for (auto [aging, expect] : {std::pair(30.0, std::vector<std::string>{"rt", "bg"}), std::pair(0.01, std::vector<std::string>{"bg", "rt"})}) {
        Nrm nrm(LocalBackend::offline(), aging);
        auto [gate_tx, gate_rx] = channel<int>();
        auto order = std::make_shared<std::pair<std::mutex, std::vector<std::string>>>();
        auto rx = std::make_shared<Receiver<int>>(std::move(gate_rx));
        auto hold = nrm.submit(REALTIME, [rx] { rx->recv(); });
        sleep_ms(50);
        auto push = [order](const char* t) {
            return [order, t] {
                std::lock_guard l(order->first);
                order->second.push_back(t);
            };
        };
        auto bg = nrm.submit(BACKGROUND, push("bg"));
        sleep_ms(200);
        auto rt = nrm.submit(REALTIME, push("rt"));
        gate_tx.send(1);
        hold.get(), bg.get(), rt.get();
        CHECK(order->second == expect, std::format("aging={}", aging));
    }

    // NRM: a realtime embed preempts a running background batch at the next chunk boundary
    auto slow = std::make_shared<Slow>();
    Nrm nrm(slow, 30.0);
    auto bgf = std::async(std::launch::async, [&] { return nrm.embed(BACKGROUND, std::vector<std::string>(64, "bg")).size(); });
    sleep_ms(50);
    nrm.embed(REALTIME, {"rt"});
    CHECK(bgf.get() == 64, "chunked results come back whole and in order");
    std::lock_guard l(slow->m);
    CHECK(slow->calls.size() == 5);
    CHECK(std::find(slow->calls.begin(), slow->calls.begin() + 3, "rt") != slow->calls.begin() + 3, "realtime waited for the whole batch");
    std::cout << "gate: ok\n";
}
