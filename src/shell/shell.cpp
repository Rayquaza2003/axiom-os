#include "shell.hpp"

#include <ctime>

#include "../mesh/mesh.hpp"
#ifdef AXIOM_ENGINE
#include "../engine/engine.hpp"
#endif

namespace ax {

static std::optional<std::string> env(const char* k) {
    const char* v = std::getenv(k);
    return v && *v ? std::optional<std::string>(v) : std::nullopt;
}

std::shared_ptr<NpuBackend> default_backend(const Path& home) {
    auto addr = env("AXIOM_OFFLOAD");
    if (!addr) {
#ifdef AXIOM_ENGINE
        if (auto e = engine::Engine::from_env()) return e;
#endif
        return LocalBackend::from_env();
    }
    auto key = mesh::load_or_create_key(home);
    auto audit = [log = home / "egress.db", dest = *addr](size_t n) {
        try {
            Egress(log).record(dest, "mesh-offload", n, "allow", "");
        } catch (const std::exception&) {
        }
    };
    return mesh::RemoteBackend::connect(*addr, key, audit);
}

Axiom Axiom::open(const Path& home, std::shared_ptr<NpuBackend> backend, Approve approve, Transport transport) {
    platform::makedirs(home);
    auto dim = backend->dim();
    Axiom ax(home, Store::open(home / "axiom.db", dim), std::move(backend), Egress(home / "egress.db", std::move(approve), std::move(transport)));
    // workspaces used to live in a local table that did not sync
    auto st = ax.store.db.prep("select name, query from workspaces");
    std::vector<std::pair<std::string, std::string>> old;
    while (st.step()) old.emplace_back(st.text(0), st.text(1));
    for (auto& [n, q] : old) ax.save_workspace(n, q);
    ax.store.db.run("delete from workspaces");
    return ax;
}

Axiom Axiom::open_default(Approve approve) {
    auto home = platform::home();
    std::shared_ptr<NpuBackend> backend = daemon::connect(home);
    if (!backend) backend = default_backend(home);
    return open(home, backend, std::move(approve));
}

void Axiom::speak(const std::string& text) {
    auto sink = env("AXIOM_AUDIO_SINK");
    if (!sink) return platform::speak(text);
    egress.record(*sink, "mesh", text.size(), "allow", "speak");
    mesh::remote_speak(*sink, mesh::load_or_create_key(home), text);
}

Embed Axiom::embedder() {
    return [this](const std::vector<std::string>& texts) { return nrm.embed(BACKGROUND, texts); };
}

size_t Axiom::import(const Path& dir, const std::optional<std::string>& project) {
    return store.import_dir(dir, embedder(), project);
}

std::pair<QueryResult, std::string> Axiom::ask(const std::string& q, double now, const std::optional<std::string>& cloud_url, bool save) {
    auto r = execute(store, nrm, q, now, 8);
    std::string text;
    if (cloud_url && !r.hits.empty()) {
        std::string ctx;
        for (auto& h : r.hits) ctx += std::format("[{}]\n{}\n\n", store.title(h.obj), store.text(h.obj, 1500));
        auto reply = egress.send(*cloud_url, {{"prompt", "Summarize:\n" + ctx}}, "model-context");
        text = jstr_or(jget(reply, "response"), "");
    } else if (r.plan.summarize) {
        text = summarize(store, nrm, r.hits);
    } else if (r.hits.empty()) {
        text = "No matching documents.";
    } else {
        std::vector<std::string> lines;
        for (auto& h : r.hits) lines.push_back(std::format("- {}  ({:.2f})", store.title(h.obj), h.score));
        text = join(lines, "\n");
    }
    if (save && !r.hits.empty()) {
        auto oid = store.put(text, now);
        store.index(oid, text, embedder());
        store.tag(oid, "summary", 0.9, "ai");
        for (auto& h : r.hits) store.link(oid, "derived_from", h.obj, 1.0, "user");
        text += std::format("\n[saved {}, derived_from {} objects]", oid.substr(0, 12), r.hits.size());
    }
    return {r, text};
}

void Axiom::save_workspace(const std::string& name, const std::string& query) {
    store.relink("workspace:" + name, "query", query);
}

std::vector<std::pair<std::string, std::string>> Axiom::workspaces() {
    auto st = store.db.prep(
        "select substr(src,11), dst from edges e where type='query' and src like 'workspace:%' "
        "and ts=(select max(ts) from edges where src=e.src and type='query') group by src order by src");
    std::vector<std::pair<std::string, std::string>> v;
    while (st.step()) v.emplace_back(st.text(0), st.text(1));
    return v;
}

std::optional<std::string> Axiom::active_workspace() {
    auto w = store.target("session:current", "active");
    if (!w || !w->starts_with("workspace:")) return std::nullopt;
    return w->substr(10);
}

std::pair<std::string, std::string> Axiom::open_workspace(const std::optional<std::string>& name, double now) {
    std::string n;
    if (name) {
        n = *name;
    } else {
        auto a = active_workspace();
        if (!a) fail("no active workspace");
        n = *a;
    }
    for (auto& [w, q] : workspaces()) {
        if (w != n) continue;
        store.relink("session:current", "active", "workspace:" + n);
        return {n, ask(q, now, std::nullopt, false).second};
    }
    fail("no such workspace {}", q(n));
}

std::string Axiom::clip_push(const std::string& text, double now) {
    if (text.empty()) fail("clipboard is empty");
    auto oid = store.put(text, now);
    store.index(oid, text, embedder());
    store.tag(oid, "clipboard", 1.0, "user");
    store.relink("clipboard:current", "holds", oid);
    return oid;
}

std::optional<std::string> Axiom::clip_current() {
    auto oid = store.target("clipboard:current", "holds");
    if (!oid) return std::nullopt;
    return lossy(store.get(*oid));
}

std::string Axiom::brief(double now) {
    time_t t = static_cast<time_t>(now);
    tm lt{};
    localtime_r(&t, &lt);
    char date[64];
    strftime(date, sizeof date, "%A %d %b", &lt);
    auto tags = store.top_tags(5);
    std::vector<std::string> tl;
    for (auto& [tag, c] : tags) tl.push_back(std::format("{}({})", tag, c));
    std::vector<std::string> lines = {
        std::format("{}: {} new objects this week", date, store.count_since(now - 7.0 * 86400.0)),
        "top tags: " + (tl.empty() ? std::string("none") : join(tl, ", ")),
    };
    for (auto& [name, query] : workspaces()) {
        lines.push_back("[" + name + "]");
        for (auto& h : execute(store, nrm, query, now, 3).hits) lines.push_back("  - " + store.title(h.obj));
    }
    return join(lines, "\n");
}

}  // namespace ax
