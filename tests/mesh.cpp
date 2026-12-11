// Mesh: merges in any order, tombstones, tampered objects, dimension mismatch, relay failover, offload.
#include "check.hpp"
#include "mesh/mesh.hpp"

using namespace ax;
using mesh::Key;
using mesh::Stats;

static Vecs embed(const std::vector<std::string>& texts) {
    Vecs v;
    for (auto& t : texts) v.push_back({static_cast<float>(t.size()), 1, 0, 0});
    return v;
}

static Store store(const fs::path& dir, size_t dim, const std::vector<std::pair<std::string, std::string>>& files) {
    for (auto& [n, t] : files) write(dir / "docs" / n, t);
    fs::create_directories(dir / "docs");
    auto s = Store::open(dir / "axiom.db", dim);
    s.import_dir(dir / "docs", embed, std::nullopt);
    return s;
}

static EdgeRow edge(double ts, double conf) {
    return {"o1", "tagged", "tag:x", conf, "user", ts};
}

/// One sync round: a server thread serves `b`, the client syncs `a`. Returns (client, server) results.
static std::pair<std::optional<Stats>, std::optional<Stats>> round(Store& a, Store& b, const Key& ka, const Key& kb) {
    auto l = platform::listen("127.0.0.1:0");
    auto addr = l.local_addr();
    auto server = std::async(std::launch::async, [&]() -> std::optional<Stats> {
        try {
            return mesh::serve_one(l, b, kb, nullptr);
        } catch (const std::exception&) {
            return std::nullopt;
        }
    });
    std::optional<Stats> client;
    try {
        client = mesh::sync(addr, a, ka);
    } catch (const std::exception&) {
    }
    return {client, server.get()};
}

static bool has_o1(Store& s) {
    auto rows = s.edge_rows();
    return std::any_of(rows.begin(), rows.end(), [](auto& e) { return e.src == "o1"; });
}

static void replicates_and_merges() {
    TempDir ta, tb;
    std::string big;
    for (int i = 0; i < 20'000; i++) big += "lorem ipsum ";  // > one 64 KiB Noise message: exercises fragmentation
    auto a = store(ta.path, 4, {{"a1.md", "alpha zebra notes"}, {"shared.md", "shared document"}, {"big.md", big}});
    auto b = store(tb.path, 4, {{"b1.md", "beta quokka notes"}, {"shared.md", "shared document"}});
    a.merge_edge(edge(100.0, 0.5));
    b.merge_edge(edge(200.0, 0.9));  // newer: must win on both sides
    Key key;
    key.fill(7);

    auto [c, s] = round(a, b, key, key);
    CHECK(c && s);
    CHECK(c->objects_in == 1 && c->objects_out == 2, c->debug());
    CHECK(s->objects_in == 2 && s->objects_out == 1, s->debug());
    CHECK(a.object_ids() == b.object_ids());
    CHECK(a.object_ids().size() == 4);

    // bytes and search index crossed the wire
    auto id = b.resolve((tb / "docs/b1.md").string());
    CHECK(a.get(id) == "beta quokka notes");
    CHECK(a.keyword("quokka", {}, 5).size() == 1);
    CHECK(b.keyword("zebra", {}, 5).size() == 1);
    CHECK(a.title(id) == "b1.md", "file names replicate");
    auto big_id = a.resolve((ta / "docs/big.md").string());
    CHECK(b.get(big_id) == big);

    // last-writer-wins on edges, both directions
    for (Store* st : {&a, &b})
        for (auto& e : st->edge_rows())
            if (e.src == "o1") CHECK(e.ts == 200.0 && e.conf == 0.9);

    // idempotent
    std::tie(c, s) = round(a, b, key, key);
    CHECK(c && s && c->objects_in == 0 && c->objects_out == 0 && s->objects_in == 0 && s->objects_out == 0);
    CHECK(a.edge_rows().size() == b.edge_rows().size());

    // a deletion replicates as a tombstone; a later re-link beats the tombstone
    CHECK(a.untag("o1", "x"));
    std::tie(c, s) = round(a, b, key, key);
    CHECK(c && s && !has_o1(a) && !has_o1(b));
    b.tag("o1", "x", 1.0, "user");
    std::tie(c, s) = round(a, b, key, key);
    CHECK(c && s && has_o1(a) && has_o1(b));

    // wrong key: both sides fail, nothing changes
    auto ids = a.object_ids();
    auto edges = b.edge_rows().size();
    Key wrong;
    wrong.fill(9);
    std::tie(c, s) = round(a, b, key, wrong);
    CHECK(!c && !s);
    CHECK(a.object_ids() == ids && b.edge_rows().size() == edges);
}

static void rejects_dimension_mismatch_and_tampered_objects() {
    TempDir ta, tb, tb2;
    auto a = store(ta.path, 4, {{"a.md", "alpha"}});
    auto b = Store::open(tb / "axiom.db", 8);
    Key key;
    key.fill(1);
    auto [c, s] = round(a, b, key, key);
    CHECK(!c && !s);
    CHECK(b.object_ids().empty());

    auto id = a.object_ids()[0];
    auto bundle = a.export_object(id);
    bundle.chunks[0].second[0] ^= 1;  // flip a bit
    CHECK(!error_of([&] { b.import_object(bundle); }).empty());
    bundle = a.export_object(id);
    bundle.id = std::string(64, '0');
    auto b4 = Store::open(tb2 / "axiom.db", 4);
    CHECK(!error_of([&] { b4.import_object(bundle); }).empty(), "id must match content hash");
}

static void edges_and_tombstones_merge_in_any_order() {
    Tombstone tomb{"o1", "tagged", "tag:x", 100.0};
    for (bool edge_first : {true, false}) {
        TempDir t;
        auto s = Store::open(t / "a.db", 4);
        if (edge_first) {
            s.merge_edge(edge(100.0, 1.0));
            s.merge_tombstone(tomb);
        } else {
            s.merge_tombstone(tomb);
            s.merge_edge(edge(100.0, 1.0));
        }
        CHECK(s.edge_rows().empty(), std::format("delete wins a tie (edge_first={})", edge_first));
        s.merge_edge(edge(101.0, 1.0));
        s.merge_tombstone(tomb);  // stale tombstone arrives late
        CHECK(s.edge_rows().size() == 1, "newer edge beats older tombstone");
        CHECK(s.tombstone_rows().empty());
    }
}

static void relay_failover_and_offload() {
    TempDir ta, tb;
    auto a = store(ta.path, 4, {{"a1.md", "alpha via relay"}});
    Key key;
    key.fill(3);
    auto rl = std::make_shared<platform::Listener>(platform::listen("127.0.0.1:0"));
    auto relay = "relay://" + rl->local_addr();
    std::thread([rl] { mesh::relay(*rl); }).detach();

    // nobody parked yet: the dialer is told at once instead of hanging
    auto err = error_of([&] { mesh::sync(relay, a, key); });
    CHECK(err.find("no peer waiting") != std::string::npos, err);
    auto idle = Store::open(tb / "idle.db", 4);
    CHECK(!mesh::serve_relay(relay, idle, key, nullptr, std::chrono::milliseconds(200)));

    // B parks at the relay; A fails over from a dead address to the relay
    auto parked = std::async(std::launch::async, [&] {
        auto b = Store::open(tb / "axiom.db", 4);
        auto st = mesh::serve_relay(relay, b, key, nullptr, std::chrono::seconds(10));
        return std::pair(st, b.object_ids().size());
    });
    sleep_ms(200);
    auto st = mesh::sync("127.0.0.1:1," + relay, a, key);
    CHECK(st.objects_out == 1);
    auto [served, n] = parked.get();
    CHECK(served && served->objects_in == 1 && n == 1);

    // offload: B embeds for A through its own NRM, logged as one job
    Nrm nrm(LocalBackend::offline(), 30.0);
    auto l = platform::listen("127.0.0.1:0");
    auto addr = l.local_addr();
    TempDir tc;
    auto jobs = std::async(std::launch::async, [&] {
        auto b = Store::open(tc / "b.db", 4);
        size_t j = 0;
        for (int i = 0; i < 2; i++) j += mesh::serve_one(l, b, key, &nrm).jobs;
        return j;
    });
    size_t audited = 0;
    auto remote = mesh::RemoteBackend::connect(addr, key, [&](size_t n) { audited += n; });
    auto local_b = LocalBackend::offline();
    CHECK(remote->dim() == local_b->dim());
    std::vector<std::string> texts{"quarterly revenue"};
    CHECK(remote->embed(texts) == local_b->embed(texts));
    CHECK(jobs.get() == 2 && audited == 17);

    // a device without a broker refuses jobs
    auto l2 = platform::listen("127.0.0.1:0");
    auto addr2 = l2.local_addr();
    TempDir td;
    auto refused = std::async(std::launch::async, [&] {
        auto c = Store::open(td / "c.db", 4);
        return !error_of([&] { mesh::serve_one(l2, c, key, nullptr); }).empty();
    });
    CHECK(!error_of([&] { mesh::RemoteBackend::connect(addr2, key, [](size_t) {}); }).empty());
    CHECK(refused.get());
}

int main() {
    replicates_and_merges();
    rejects_dimension_mismatch_and_tampered_objects();
    edges_and_tombstones_merge_in_any_order();
    relay_failover_and_offload();
    std::cout << "mesh: ok\n";
}
