// P6 runtime: third-party apps run in an OS sandbox and reach the system only through this broker.
//
// Deny by default: an app declares `requires` in its manifest, the user grants each capability at install, and
// every call is checked against the grant table at call time (so `revoke` bites immediately). Wire protocol: the
// app writes one JSON request per line to stdout (`{"id":1,"call":"search","args":{"q":"..."}}`) and reads one
// JSON reply per line from stdin.
//
// Calls: `search`, `tag`, `generate`, `fetch` (needs `egress:<host>` AND passes the egress firewall), plus `log`
// (no capability). The OS sandbox blocks network, writes and reads of the Axiom home.
//
// Scoped capabilities: `search:tag=<t>` only sees objects tagged `t`; `tag:tag=<t>` only tags them.
// Model-context capabilities (`generate`) expire after `CAP_TTL_S`; the rest last until revoked.
//
// Two runtimes: `cmd` runs a native process under the OS sandbox; `wasm` runs a WebAssembly module in-process
// (wasmtime, fuel-limited) with no imports but `axiom.call` / `axiom.reply`, so it has no ambient authority on
// any host. Both speak the same JSON requests.
//
// Signed bundles: `signature.json` holds an ed25519 signature over every file. A signed bundle must come from a
// trusted publisher; an update must be signed by the publisher of the installed version. Unsigned bundles
// install (development) but can never replace a signed one.
#include <blake3.h>
#include <sodium.h>
#include <wasmtime.h>

#include <cstring>

#include "shell.hpp"

namespace ax::apps {

/// (capability, seconds a grant lives). Decision P0.3: short TTL for model-context caps.
static const std::pair<const char*, double> CAP_TTL_S[] = {{"generate", 3600.0}};

static const char* SCHEMA = R"(
create table if not exists grants(app text, cap text, ts real, primary key(app, cap));
create table if not exists calls(ts real, app text, call text, decision text);
create table if not exists installs(app text primary key, publisher text);
create table if not exists trusted(publisher text primary key);
)";

constexpr const char* SIG_FILE = "signature.json";
/// Instruction budget for one wasm run (~1 s of CPU); a runaway loop traps instead of spinning forever.
/// ponytail: fixed budget, no per-app setting.
constexpr uint64_t WASM_FUEL = 500'000'000;
constexpr int64_t WASM_MEMORY = 256 << 20;

static Db db(const Path& home) {
    Db c(home / "apps.db");
    c.exec(SCHEMA);
    return c;
}

static Path app_dir(const Path& home, const std::string& name) {
    return home / "apps" / name;
}

static bool valid_cap(const std::string& c) {
    auto scoped = [&](std::string_view base) {
        std::string_view r = c;
        if (!r.starts_with(base)) return false;
        r.remove_prefix(base.size());
        if (!r.starts_with(":tag=")) return false;
        r.remove_prefix(5);
        return !r.empty() && norm_tag(r) == r;
    };
    if (c == "search" || c == "tag" || c == "generate" || scoped("search") || scoped("tag")) return true;
    return c.starts_with("egress:") && c.size() > 7 && c.find('/') == std::string::npos;
}

Manifest read_manifest(const Path& dir) {
    auto v = try_parse_json(str(platform::read_file(dir / "manifest.json")));
    if (!v) fail("manifest.json is not JSON");
    auto strs = [&](const char* k) {
        auto& a = jget(*v, k);
        if (!a.is_array()) fail("manifest.{} must be a list", k);
        std::vector<std::string> out;
        for (auto& x : a) {
            if (!x.is_string()) fail("manifest.{} must hold strings", k);
            out.push_back(x.get<std::string>());
        }
        return out;
    };
    auto name = jstr(jget(*v, "name"));
    if (!name) fail("manifest.name missing");
    if (name->empty() || !std::all_of(name->begin(), name->end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'; }))
        fail("app name must be lowercase letters, digits, - or _");
    Manifest m{*name, jget(*v, "cmd").is_null() ? std::vector<std::string>{} : strs("cmd"), jstr(jget(*v, "wasm")), strs("requires")};
    if (m.wasm && !m.cmd.empty()) fail("manifest has both cmd and wasm");
    if (!m.wasm && m.cmd.empty()) fail("manifest.cmd is empty");
    if (m.wasm && (m.wasm->empty() || m.wasm->starts_with('.') || m.wasm->find_first_of("/\\") != std::string::npos))
        fail("manifest.wasm must be a file name inside the app directory");
    for (auto& c : m.requires_)
        if (!valid_cap(c)) fail("unknown capability {}", q(c));
    return m;
}

// --- signing ---------------------------------------------------------------------------------------

/// Blake3 over (path, bytes) of every file except the signature, in path order.
static std::array<uint8_t, 32> bundle_digest(const Path& dir) {
    blake3_hasher h;
    blake3_hasher_init(&h);
    for (auto& p : platform::walk_all(dir)) {
        auto rel = p.lexically_relative(dir).string();
        if (rel == SIG_FILE) continue;
        auto data = str(platform::read_file(p));
        for (std::string_view part : {std::string_view(rel), std::string_view(data)}) {
            uint64_t n = part.size();
            uint8_t len[8];
            for (int i = 0; i < 8; i++) len[i] = static_cast<uint8_t>(n >> (8 * i));
            blake3_hasher_update(&h, len, 8);
            blake3_hasher_update(&h, part.data(), part.size());
        }
    }
    std::array<uint8_t, 32> out;
    blake3_hasher_finalize(&h, out.data(), 32);
    return out;
}

/// This device's publisher key, created on first use. Returns (secret key, public hex).
static std::pair<std::array<uint8_t, 64>, std::string> publisher_key(const Path& home) {
    if (sodium_init() < 0) fail("libsodium failed to initialise");
    auto p = home / "publisher.key";
    if (!platform::exists(p)) platform::write_secret(p, platform::random_bytes(32));
    auto seed = platform::read_file(p);
    if (seed.size() != 32) fail("{} is not a 32-byte key", p.string());
    std::array<uint8_t, 32> pk;
    std::array<uint8_t, 64> sk;
    crypto_sign_seed_keypair(pk.data(), sk.data(), seed.data());
    return {sk, hex(pk.data(), pk.size())};
}

std::string sign(const Path& home, const Path& dir) {
    read_manifest(dir);
    auto [sk, pub] = publisher_key(home);
    auto digest = bundle_digest(dir);
    uint8_t sig[64];
    crypto_sign_detached(sig, nullptr, digest.data(), digest.size(), sk.data());
    platform::write_file(dir / SIG_FILE, dump({{"publisher", pub}, {"sig", hex(sig, 64)}}));
    return pub;
}

/// nullopt = unsigned; throws for a signature that does not verify.
static std::optional<std::string> verify(const Path& dir) {
    auto p = dir / SIG_FILE;
    if (!platform::exists(p)) return std::nullopt;
    auto v = try_parse_json(str(platform::read_file(p))).value_or(json());
    auto publisher = jstr_or(jget(v, "publisher"), ""), sig = jstr_or(jget(v, "sig"), "");
    auto key = unhex(publisher, 32);
    auto s = unhex(sig, 64);
    if (sodium_init() < 0 || !crypto_core_ed25519_is_valid_point(key.data())) fail("bad publisher key");
    auto digest = bundle_digest(dir);
    if (crypto_sign_verify_detached(s.data(), digest.data(), digest.size(), key.data()) != 0)
        fail("signature does not match the bundle (modified after signing?)");
    return publisher;
}

void trust(const Path& home, const std::string& publisher) {
    unhex(publisher, 32);
    db(home).run("insert or ignore into trusted values(?)", std::string(trim(publisher)));
}

static std::pair<Manifest, std::optional<std::string>> check_bundle(const Path& home, const Path& dir) {
    auto m = read_manifest(dir);
    auto publisher = verify(dir);
    auto c = db(home);
    if (publisher && !c.exists("select 1 from trusted where publisher=?", *publisher))
        fail("untrusted publisher {} (run `axiom app trust {}` if you trust it)", *publisher, *publisher);
    if (auto prev = c.text("select publisher from installs where app=?", m.name); prev && publisher != prev)
        fail("{} is installed from publisher {}; an update must be signed by the same publisher", m.name, *prev);
    return {m, publisher};
}

std::pair<std::string, std::vector<std::string>> install(Axiom& ax, const Path& src, const Ask& approve) {
    // the bundle is verified after copying, so it cannot change between check and use
    auto staging = ax.home / "apps" / ".staging";
    platform::remove_dir_all(staging);
    platform::copy_tree(src, staging);
    std::pair<Manifest, std::optional<std::string>> checked;
    try {
        checked = check_bundle(ax.home, staging);
    } catch (...) {
        platform::remove_dir_all(staging);
        throw;
    }
    auto& [m, publisher] = checked;
    auto dest = app_dir(ax.home, m.name);
    platform::remove_dir_all(dest);
    platform::rename(staging, dest);
    auto c = db(ax.home);
    c.run("insert or replace into installs values(?,?)", m.name, publisher);
    c.run("delete from grants where app=?", m.name);
    std::vector<std::string> got;
    for (auto& cap : m.requires_) {
        if (!approve(m.name, cap)) continue;
        c.run("insert or replace into grants values(?,?,?)", m.name, cap, platform::now());
        got.push_back(cap);
    }
    return {m.name, got};
}

std::vector<std::string> granted(const Path& home, const std::string& app) {
    return db(home).texts("select cap from grants where app=? order by cap", app);
}

size_t revoke(const Path& home, const std::string& app, const std::optional<std::string>& cap) {
    auto c = db(home);
    return cap ? c.run("delete from grants where app=? and cap=?", app, *cap) : c.run("delete from grants where app=?", app);
}

std::vector<Installed> list(const Path& home) {
    auto c = db(home);
    std::vector<Installed> out;
    for (auto& d : platform::list_dir(home / "apps")) {
        if (d.filename().string().starts_with('.')) continue;
        try {
            auto m = read_manifest(d);
            out.push_back({m.name, granted(home, m.name), m.requires_, c.text("select publisher from installs where app=?", m.name)});
        } catch (const Error&) {
        } catch (const json::exception&) {
        }
    }
    return out;
}

/// One call from `app`. Throws the message the app gets back.
static json call(Axiom& ax, const std::string& app, const std::string& name, const json& args, double now) {
    std::string need;
    if (name == "search" || name == "tag" || name == "generate") need = name;
    else if (name == "fetch") need = "egress:" + host_key(jstr_or(jget(args, "url"), ""));
    else fail("unknown call {}", q(name));
    auto st = db(ax.home).prep("select cap, ts from grants where app=?");
    st.args(app);
    std::vector<std::pair<std::string, double>> grants;
    while (st.step()) grants.emplace_back(st.text(0), st.f64(1));
    // an unscoped grant beats a scoped one
    const std::pair<std::string, double>* g = nullptr;
    for (auto& x : grants)
        if (x.first == need) g = &x;
    if (!g && (name == "search" || name == "tag"))
        for (auto& x : grants)
            if (!g && x.first.starts_with(need) && std::string_view(x.first).substr(need.size()).starts_with(":tag=")) g = &x;
    if (!g) fail("capability denied: {}", need);
    for (auto& [c, ttl] : CAP_TTL_S)
        if (need == c && now - g->second > ttl) fail("capability expired: {} (reinstall to grant again)", need);
    std::optional<std::string> scope;
    if (auto at = g->first.find(":tag="); at != std::string::npos) scope = g->first.substr(at + 5);
    auto s = [&](const char* k) {
        auto v = jstr(jget(args, k));
        if (!v) fail("missing string arg {}", q(k));
        return *v;
    };
    if (name == "search") {
        auto r = execute(ax.store, ax.nrm, s("q"), now, 5, scope);
        json hits = json::array();
        for (auto& h : r.hits) hits.push_back({{"id", h.obj}, {"title", ax.store.title(h.obj)}, {"score", h.score}, {"text", take_chars(h.text, 300)}});
        return hits;
    }
    if (name == "tag") {
        auto id = ax.store.resolve(s("obj"));
        if (scope && !ax.store.db.exists("select 1 from edges where src=? and type='tagged' and dst=?", id, "tag:" + *scope))
            fail("object outside capability scope (tag:{})", *scope);
        ax.store.tag(id, s("tag"), 0.8, "app:" + app);
        return "ok";
    }
    if (name == "generate") {
        if (!ax.nrm.backend->has_llm()) fail("no LLM configured (set AXIOM_LLM_MODEL)");
        return ax.nrm.generate(BACKGROUND, s("prompt"));
    }
    return ax.egress.send(s("url"), jget(args, "payload"), "app");  // fetch
}

// --- runtimes ---------------------------------------------------------------------------------------------

namespace {
/// One request line out, one reply line in: what the broker loop needs from either runtime.
struct AppIo {
    virtual ~AppIo() = default;
    virtual std::optional<std::string> recv_line(std::chrono::milliseconds timeout) = 0;
    virtual void send_line(const std::string& line) = 0;
    virtual std::optional<int> finish() = 0;
};

struct NativeApp : AppIo {
    platform::Proc p;
    explicit NativeApp(platform::Proc p) : p(std::move(p)) {}
    std::optional<std::string> recv_line(std::chrono::milliseconds t) override { return p.recv_line(t); }
    void send_line(const std::string& line) override { p.send_line(line); }
    std::optional<int> finish() override { return p.finish(); }
};

std::string wt_message(wasmtime_error_t* e) {
    wasm_byte_vec_t m;
    wasmtime_error_message(e, &m);
    std::string s(m.data, m.size);
    wasm_byte_vec_delete(&m);
    wasmtime_error_delete(e);
    return s;
}

/// What the two host functions share with the broker.
struct Host {
    Sender<std::string> to_broker;
    Receiver<std::string> from_broker;
    std::string reply;
};

wasm_trap_t* trap(std::string_view msg) {
    return wasmtime_trap_new(msg.data(), msg.size());
}

/// The module's exported memory, as (base, size).
std::optional<std::pair<uint8_t*, size_t>> memory(wasmtime_caller_t* caller) {
    wasmtime_extern_t item;
    if (!wasmtime_caller_export_get(caller, "memory", 6, &item)) return std::nullopt;
    if (item.kind != WASMTIME_EXTERN_MEMORY) return std::nullopt;
    auto* cx = wasmtime_caller_context(caller);
    return std::pair(wasmtime_memory_data(cx, &item.of.memory), wasmtime_memory_data_size(cx, &item.of.memory));
}

/// `axiom.call(ptr, len) -> reply_len`: sends the request JSON at `ptr` and blocks for the reply.
wasm_trap_t* host_call(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t, wasmtime_val_t* results, size_t) {
    auto* h = static_cast<Host*>(env);
    auto mem = memory(caller);
    if (!mem) return trap("module exports no memory");
    auto ptr = static_cast<uint32_t>(args[0].of.i32), len = static_cast<uint32_t>(args[1].of.i32);
    if (uint64_t(ptr) + len > mem->second) return trap("request out of bounds");
    std::string req(reinterpret_cast<const char*>(mem->first + ptr), len);
    if (!is_utf8(req)) return trap("request is not UTF-8");
    if (!h->to_broker.send(replace_all(req, "\n", " "))) return trap("broker gone");
    auto reply = h->from_broker.recv();
    if (!reply) return trap("broker gone");
    h->reply = std::move(*reply);
    results[0].kind = WASMTIME_I32;
    results[0].of.i32 = static_cast<int32_t>(h->reply.size());
    return nullptr;
}

/// `axiom.reply(ptr)`: copies the last reply to `ptr`.
wasm_trap_t* host_reply(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t, wasmtime_val_t*, size_t) {
    auto* h = static_cast<Host*>(env);
    auto mem = memory(caller);
    if (!mem) return trap("module exports no memory");
    auto ptr = static_cast<uint32_t>(args[0].of.i32);
    if (uint64_t(ptr) + h->reply.size() > mem->second) return trap("reply out of bounds");
    std::memcpy(mem->first + ptr, h->reply.data(), h->reply.size());
    h->reply.clear();
    return nullptr;
}

/// A wasm module on its own thread. Its two host functions block on the broker, like a process on a pipe.
struct WasmApp : AppIo {
    std::optional<Sender<std::string>> to_app;
    Receiver<std::string> from_app;
    Receiver<int> exit;

    WasmApp(Sender<std::string> t, Receiver<std::string> f, Receiver<int> e) : to_app(std::move(t)), from_app(std::move(f)), exit(std::move(e)) {}

    /// Module ABI: export `memory` and `run()`; import `axiom.call(ptr, len) -> reply_len` (request JSON in
    /// memory) and `axiom.reply(ptr)` (copies the last reply to `ptr`).
    static std::unique_ptr<WasmApp> spawn(const std::string& bytes) {
        auto* cfg = wasm_config_new();
        wasmtime_config_consume_fuel_set(cfg, true);
        auto engine = std::shared_ptr<wasm_engine_t>(wasm_engine_new_with_config(cfg), wasm_engine_delete);
        // binary or text format, as the Rust build accepted
        wasm_byte_vec_t wasm{0, nullptr};
        if (!bytes.starts_with(std::string_view("\0asm", 4))) {
            if (auto* e = wasmtime_wat2wasm(bytes.data(), bytes.size(), &wasm)) fail("invalid wasm module: {}", wt_message(e));
        } else {
            wasm_byte_vec_new(&wasm, bytes.size(), bytes.data());
        }
        wasmtime_module_t* raw = nullptr;
        auto* e = wasmtime_module_new(engine.get(), reinterpret_cast<const uint8_t*>(wasm.data), wasm.size, &raw);
        wasm_byte_vec_delete(&wasm);
        if (e) fail("invalid wasm module: {}", wt_message(e));
        auto module = std::shared_ptr<wasmtime_module_t>(raw, wasmtime_module_delete);
        auto [to_broker, from_app] = channel<std::string>();
        auto [to_app, from_broker] = channel<std::string>();
        auto [exit_tx, exit] = channel<int>();
        auto host = std::make_shared<Host>(Host{std::move(to_broker), std::move(from_broker), ""});
        // compiled wasm runs on this thread's stack; give it room beyond wasmtime's 512 KiB wasm stack
        platform::spawn_thread(16 << 20, [engine, module, host, exit_tx] { exit_tx.send(run(engine.get(), module.get(), host.get()) ? 0 : 1); });
        return std::make_unique<WasmApp>(std::move(to_app), std::move(from_app), std::move(exit));
    }

    static bool run(wasm_engine_t* engine, wasmtime_module_t* module, Host* host) {
        auto* store = wasmtime_store_new(engine, nullptr, nullptr);
        Defer d1{[&] { wasmtime_store_delete(store); }};
        wasmtime_store_limiter(store, WASM_MEMORY, -1, -1, -1, -1);
        auto* cx = wasmtime_store_context(store);
        if (auto* e = wasmtime_context_set_fuel(cx, WASM_FUEL)) return wt_message(e), false;
        auto* linker = wasmtime_linker_new(engine);
        Defer d2{[&] { wasmtime_linker_delete(linker); }};
        auto* call_ty = wasm_functype_new_2_1(wasm_valtype_new_i32(), wasm_valtype_new_i32(), wasm_valtype_new_i32());
        auto* reply_ty = wasm_functype_new_1_0(wasm_valtype_new_i32());
        auto* e1 = wasmtime_linker_define_func(linker, "axiom", 5, "call", 4, call_ty, host_call, host, nullptr);
        auto* e2 = wasmtime_linker_define_func(linker, "axiom", 5, "reply", 5, reply_ty, host_reply, host, nullptr);
        wasm_functype_delete(call_ty);
        wasm_functype_delete(reply_ty);
        if (e1 || e2) {
            if (e1) wt_message(e1);
            if (e2) wt_message(e2);
            return false;
        }
        wasmtime_instance_t instance;
        wasm_trap_t* t = nullptr;
        if (auto* e = wasmtime_linker_instantiate(linker, cx, module, &instance, &t)) return wt_message(e), false;
        if (t) return wasm_trap_delete(t), false;
        wasmtime_extern_t item;
        if (!wasmtime_instance_export_get(cx, &instance, "run", 3, &item)) return false;
        Defer d3{[&] { wasmtime_extern_delete(&item); }};
        if (item.kind != WASMTIME_EXTERN_FUNC) return false;
        if (auto* e = wasmtime_func_call(cx, &item.of.func, nullptr, 0, nullptr, 0, &t)) return wt_message(e), false;
        if (t) return wasm_trap_delete(t), false;
        return true;
    }

    std::optional<std::string> recv_line(std::chrono::milliseconds t) override { return from_app.recv_for(t); }
    void send_line(const std::string& line) override {
        if (!to_app) fail("app finished");
        if (!to_app->send(line)) fail("app exited");
    }
    /// Dropping the reply channel traps a module blocked in `call`; a busy one stops when its fuel runs out.
    std::optional<int> finish() override {
        to_app.reset();
        return exit.recv_for(std::chrono::seconds(2));
    }
};
}  // namespace

RunResult run(Axiom& ax, const std::string& name, const std::vector<std::string>& args, double now, std::chrono::milliseconds timeout) {
    auto dir = app_dir(ax.home, name);
    Manifest m;
    try {
        m = read_manifest(dir);
    } catch (const std::exception& e) {
        fail("app {} is not installed ({})", q(name), e.what());
    }
    std::unique_ptr<AppIo> p;
    if (m.wasm) {
        p = WasmApp::spawn(str(platform::read_file(dir / *m.wasm)));
    } else {
        auto cmd = m.cmd;
        cmd.insert(cmd.end(), args.begin(), args.end());
        p = std::make_unique<NativeApp>(platform::spawn_sandboxed(cmd, dir, ax.home));
    }
    RunResult res;
    auto deadline = std::chrono::steady_clock::now() + timeout;
    auto audit = db(ax.home);
    while (true) {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) break;
        auto line = p->recv_line(left);
        if (!line) break;
        auto req = try_parse_json(*line);
        if (!req) {
            res.log.push_back("(malformed line ignored: " + take_chars(*line, 80) + ")");
            continue;
        }
        auto id = jget(*req, "id");
        auto call_name = jstr_or(jget(*req, "call"), "");
        json reply;
        if (call_name == "log") {
            res.log.push_back(jstr_or(J(*req, "args", "msg"), ""));
            reply = {{"id", id}, {"ok", "ok"}};
        } else {
            try {
                reply = {{"id", id}, {"ok", call(ax, m.name, call_name, jget(*req, "args"), now)}};
            } catch (const std::exception& e) {
                reply = {{"id", id}, {"error", e.what()}};
            }
            bool allowed = reply.contains("ok");
            audit.run("insert into calls values(?,?,?,?)", platform::now(), m.name, call_name, allowed ? "allow" : "deny");
            res.calls.emplace_back(call_name, allowed);
        }
        p->send_line(dump(reply));
    }
    res.exit = p->finish();
    return res;
}

}  // namespace ax::apps
