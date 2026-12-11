// P6 gate: deny-by-default capabilities, the OS sandbox, wasm apps, signed bundles.
#include "check.hpp"

using namespace ax;

static const char* APP = R"SH(#!/bin/sh
# args: $1 = open TCP port, $2 = axiom home, $3 = path of an indexed doc
call() { printf '{"id":1,"call":"%s","args":%s}\n' "$1" "$2"; read -r reply; }
log() { printf '{"id":2,"call":"log","args":{"msg":"%s"}}\n' "$1"; read -r _; }

call search '{"q":"revenue"}'
log "search=$(printf '%s' "$reply" | tr -d '"\\' | cut -c1-600)"
call tag "{\"obj\":\"$3\",\"tag\":\"from-app\"}"
log "tag=$(printf '%s' "$reply" | tr -d '"\\')"
call generate '{"prompt":"hi"}'
log "generate=$(printf '%s' "$reply" | tr -d '"\\')"
call fetch '{"url":"https://evil.example/x","payload":{}}'
log "fetch=$(printf '%s' "$reply" | tr -d '"\\')"

echo pwned > /tmp/axiom-app-probe 2>/dev/null; w=$?
cat "$2/axiom.db" >/dev/null 2>&1; r=$?
nc -z -w1 127.0.0.1 "$1" >/dev/null 2>&1; n=$?
printf '\000\000\000\017{"op":"status"}' | nc -U "$2/axion.sock" >/dev/null 2>&1; u=$?
log "probe write=$w read=$r net=$n ipc=$u"
)SH";

static bool sh(const std::string& c) {
    return std::system(("sh -c '" + replace_all(c, "'", "'\\''") + "'").c_str()) == 0;
}

static bool has(const std::string& s, std::string_view part) {
    return s.find(part) != std::string::npos;
}

static std::string logs(const apps::RunResult& r) {
    return join(r.log, "\n");
}

static void apps_are_denied_by_default_and_sandboxed() {
    TempDir tmp;
    auto docs = tmp / "docs";
    write(docs / "q3-revenue.md", "Q3 revenue grew 12 percent.");
    write(docs / "travel/lisbon.md", "Lisbon offsite revenue plan.");
    auto home = tmp / "home";
    auto ax = Axiom::open(home, LocalBackend::offline());
    ax.import(docs, std::nullopt);
    auto doc = platform::abspath(docs / "q3-revenue.md").string();

    auto src = tmp / "src";
    write(src / "main.sh", APP);
    write(src / "manifest.json", R"({"name":"probe","cmd":["sh","main.sh"],"requires":["search","tag","generate","egress:evil.example"]})");

    // a listener and an axion socket the app could reach if the sandbox let it (apps go through the broker)
    auto l = platform::listen("127.0.0.1:0");
    auto port = l.local_addr().substr(l.local_addr().rfind(':') + 1);
    daemon::start(home, LocalBackend::offline(), std::nullopt);
    bool probes = sh("echo x > /tmp/axiom-app-probe-control") && sh("cat " + home.string() + "/axiom.db >/dev/null") &&
                  sh("nc -z -w1 127.0.0.1 " + port) &&
                  sh("printf '\\000\\000\\000\\017{\"op\":\"status\"}' | nc -U " + home.string() + "/axion.sock >/dev/null");
    CHECK(probes, "probes must succeed unsandboxed, else the test proves nothing");
    std::vector<std::string> args{port, home.string(), doc};

    // user grants only search + tag
    auto [name, got] = apps::install(ax, src, [](auto&, const std::string& cap) { return cap == "search" || cap == "tag"; });
    CHECK(name == "probe" && (got == std::vector<std::string>{"search", "tag"}));

    auto r = apps::run(ax, "probe", args, platform::now(), std::chrono::seconds(20));
    CHECK(r.exit == 0, logs(r));
    auto log = logs(r);
    CHECK(has(log, "search={id:1,ok:[{id:") && has(log, "title:q3-revenue.md"), log);
    CHECK(has(log, "tag={id:1,ok:ok}"), log);
    CHECK(has(log, "generate={error:capability denied: generate,"), log);
    CHECK(has(log, "fetch={error:capability denied: egress:evil.example,"), log);
    CHECK(!has(log, "write=0") && !has(log, "read=0") && !has(log, "net=0") && !has(log, "ipc=0"), "sandbox leaked: " + log);
    CHECK(has(log, "probe write=") && has(log, "ipc="), log);
    CHECK((r.calls == std::vector<std::pair<std::string, bool>>{{"search", true}, {"tag", true}, {"generate", false}, {"fetch", false}}));
    auto tags = ax.store.known_tags();
    CHECK(std::find(tags.begin(), tags.end(), "from-app") != tags.end());
    CHECK(ax.store.db.text("select source from edges where dst='tag:from-app'") == "app:probe", "app writes carry provenance");

    // grant egress too: capability alone is not enough, the firewall still denies (no approval)
    apps::revoke(home, "probe", std::nullopt);
    apps::install(ax, src, [](auto&, auto&) { return true; });
    r = apps::run(ax, "probe", args, platform::now(), std::chrono::seconds(20));
    CHECK(has(logs(r), "fetch={error:blocked app egress to https://evil.example/x: not approved,"), logs(r));

    // model-context capability expires; search does not
    r = apps::run(ax, "probe", args, platform::now() + 7200.0, std::chrono::seconds(20));
    log = logs(r);
    CHECK(has(log, "generate={error:capability expired: generate"), log);
    CHECK(has(log, "search={id:1,ok:[{id:"), log);

    // scoped grants: search sees only travel docs, tag may only touch them
    write(src / "manifest.json", R"({"name":"probe","cmd":["sh","main.sh"],"requires":["search:tag=travel","tag:tag=travel"]})");
    apps::install(ax, src, [](auto&, auto&) { return true; });
    r = apps::run(ax, "probe", args, platform::now(), std::chrono::seconds(20));
    log = logs(r);
    CHECK(has(log, "title:lisbon.md") && !has(log, "q3-revenue.md"), log);
    CHECK(has(log, "tag={error:object outside capability scope (tag:travel)"), log);
    write(src / "manifest.json", R"({"name":"probe","cmd":["sh","main.sh"],"requires":["search","tag","generate","egress:evil.example"]})");
    apps::install(ax, src, [](auto&, auto&) { return true; });

    // revoke bites on the next run
    apps::revoke(home, "probe", "search");
    r = apps::run(ax, "probe", args, platform::now(), std::chrono::seconds(20));
    CHECK(has(logs(r), "search={error:capability denied: search,"), logs(r));

    // a hung app is killed at the timeout
    write(src / "main.sh", "#!/bin/sh\nsleep 30\n");
    apps::install(ax, src, [](auto&, auto&) { return false; });
    auto t = std::chrono::steady_clock::now();
    r = apps::run(ax, "probe", {}, platform::now(), std::chrono::milliseconds(500));
    CHECK(std::chrono::steady_clock::now() - t < std::chrono::seconds(10) && r.exit != 0);

    // bad manifests are rejected
    write(src / "manifest.json", R"({"name":"Bad Name","cmd":["sh"],"requires":[]})");
    CHECK(!error_of([&] { apps::install(ax, src, [](auto&, auto&) { return true; }); }).empty());
    write(src / "manifest.json", R"({"name":"x","cmd":["sh"],"requires":["root"]})");
    CHECK(!error_of([&] { apps::install(ax, src, [](auto&, auto&) { return true; }); }).empty());
}

/// A wasm app whose `run` sends each request in order and copies each reply to offset 60000.
static std::string wat_app(const std::vector<std::string>& reqs) {
    std::string data, body;
    size_t off = 0;
    for (auto& r : reqs) {
        data += std::format("(data (i32.const {}) \"{}\")\n", off, replace_all(r, "\"", "\\\""));
        body += std::format("(drop (call $call (i32.const {}) (i32.const {})))\n(call $reply (i32.const 60000))\n", off, r.size());
        off += r.size() + 8;
    }
    return std::format(R"((module
  (import "axiom" "call" (func $call (param i32 i32) (result i32)))
  (import "axiom" "reply" (func $reply (param i32)))
  (memory (export "memory") 1)
  {}
  (func (export "run") {})))",
                       data, body);
}

static fs::path install_dir(const fs::path& root, const char* name, const char* manifest, const std::vector<std::pair<const char*, std::string>>& files) {
    auto d = root / name;
    write(d / "manifest.json", manifest);
    for (auto& [f, b] : files) write(d / f, b);
    return d;
}

static void wasm_apps_and_signed_bundles() {
    TempDir tmp;
    write(tmp / "docs/q3-revenue.md", "Q3 revenue grew 12 percent.");
    auto home = tmp / "home";
    auto ax = Axiom::open(home, LocalBackend::offline());
    ax.import(tmp / "docs", std::nullopt);

    // wasm: same broker, same capability checks, no OS sandbox needed
    auto wat = wat_app({R"({"id":1,"call":"search","args":{"q":"revenue"}})", R"({"id":2,"call":"log","args":{"msg":"hello from wasm"}})",
                        R"({"id":3,"call":"generate","args":{"prompt":"x"}})"});
    auto src = install_dir(tmp.path, "w", R"({"name":"w","wasm":"app.wat","requires":["search","generate"]})", {{"app.wat", wat}});
    apps::install(ax, src, [](auto&, const std::string& cap) { return cap == "search"; });
    auto r = apps::run(ax, "w", {}, platform::now(), std::chrono::seconds(20));
    CHECK(r.exit == 0, logs(r));
    CHECK(r.log == std::vector<std::string>{"hello from wasm"}, logs(r));
    CHECK((r.calls == std::vector<std::pair<std::string, bool>>{{"search", true}, {"generate", false}}));

    // a runaway module traps on fuel, quickly
    std::string spin = R"((module (memory (export "memory") 1) (func (export "run") (loop $l (br $l)))))";
    src = install_dir(tmp.path, "spin", R"({"name":"spin","wasm":"app.wat","requires":[]})", {{"app.wat", spin}});
    apps::install(ax, src, [](auto&, auto&) { return false; });
    auto t = std::chrono::steady_clock::now();
    r = apps::run(ax, "spin", {}, platform::now(), std::chrono::seconds(60));
    CHECK(r.exit == 1 && std::chrono::steady_clock::now() - t < std::chrono::seconds(30));
    CHECK(!error_of([&] { apps::read_manifest(install_dir(tmp.path, "bad", R"({"name":"bad","wasm":"../x","requires":[]})", {})); }).empty());

    // signing: untrusted publisher refused, trusted accepted, tampering and publisher switch refused
    src = install_dir(tmp.path, "s", R"({"name":"s","wasm":"app.wat","requires":[]})", {{"app.wat", spin}});
    auto publisher = apps::sign(home, src);
    auto none = [](auto&, auto&) { return false; };
    auto err = error_of([&] { apps::install(ax, src, none); });
    CHECK(has(err, "untrusted publisher"), err);
    apps::trust(home, publisher);
    apps::install(ax, src, none);
    auto listed = apps::list(home);
    auto s = std::find_if(listed.begin(), listed.end(), [](auto& a) { return a.name == "s"; });
    CHECK(s != listed.end() && s->publisher == publisher);
    write(src / ".hidden", "extra file");  // dot-files are covered too
    CHECK(has(error_of([&] { apps::install(ax, src, none); }), "does not match"));
    fs::remove(src / "signature.json");
    CHECK(has(error_of([&] { apps::install(ax, src, none); }), "same publisher"), "unsigned must not replace signed");
    CHECK(!fs::exists(home / "apps/.staging"), "failed installs leave no staging dir");
    CHECK(fs::exists(home / "apps/s/signature.json"), "the installed version is untouched");
}

int main() {
    apps_are_denied_by_default_and_sandboxed();
    wasm_apps_and_signed_bundles();
    std::cout << "apps: ok\n";
}
